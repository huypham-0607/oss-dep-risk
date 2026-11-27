#include "startorch/lexical/index_verifier.h"
#include "startorch/lexical/index_reader.h"
#include "startorch/utils/logger.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <exception>
#include <format>
#include <memory>
#include <string_view>

namespace fs = std::filesystem;
using index_format::TermRecord;

namespace {
    void fail(VerifyCheck& check, std::string message) {
        if (check.examples.size() < VERIFY_MAX_EXAMPLES) check.examples.push_back(std::move(message));
        ++check.failures;
    }

    // Printable ASCII as is, every other byte as \xNN: a message must be valid
    // UTF-8 for Python, and a corrupt or cut-off term may not be.
    std::string escape(const std::string_view bytes) {
        constexpr size_t MAX_SHOWN = 80;
        std::string out;
        for (const char c : bytes.substr(0, MAX_SHOWN)) {
            const auto byte = static_cast<unsigned char>(c);
            if (byte >= 0x20 && byte < 0x7f && byte != '\\') out += c;
            else out += std::format("\\x{:02x}", byte);
        }
        if (bytes.size() > MAX_SHOWN) out += "...";
        return out;
    }

    bool string_in_bounds(const TermRecord& r, const std::span<const char> bytes) {
        return r.string_offset <= bytes.size() && r.string_length <= bytes.size() - r.string_offset;
    }

    // A term for messages: its position, and its bytes if its record points at
    // valid ones.
    std::string describe(const count_t i, const TermRecord& r, const std::span<const char> bytes) {
        if (!string_in_bounds(r, bytes) || r.string_length == 0) return std::format("term #{}", i);
        return std::format("term #{} \"{}\"", i, escape({bytes.data() + r.string_offset, r.string_length}));
    }
}

bool VerifyReport::ok() const {
    return loaded && std::all_of(checks.begin(), checks.end(), [](const VerifyCheck& check) { return check.ok(); });
}

VerifyReport verify_index(const fs::path& meta_path) {
    const auto start = std::chrono::steady_clock::now();
    Logger logger(__FILE_NAME__, Logger::INFO);
    logger.log(std::format("Verifying the index at {}.", meta_path.string()));

    VerifyReport report;
    report.meta_path = meta_path;
    auto finish = [&]() {
        report.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        count_t failures = 0;
        for (const VerifyCheck& check : report.checks) failures += check.failures;
        logger.log(std::format("Verified in {:.1f} s: {} failures.", report.seconds, failures));
        return report;
    };

    VerifyCheck files{"files", "Every file matches its header and metadata.bin's counts, the sentinel, and N"};
    std::unique_ptr<IndexReader> reader;
    try {
        reader = std::make_unique<IndexReader>(meta_path);
    } catch (const std::exception& e) {
        fail(files, e.what());
    }
    report.checks.push_back(std::move(files));
    if (!reader) return finish();

    const IndexReader& index = *reader;
    report.loaded = true;
    report.metadata = index.metadata();

    report.checks.push_back({"term strings", "Each term's bytes follow the previous term's, and are not empty"});
    report.checks.push_back({"term order", "Terms are strictly increasing in byte order"});
    report.checks.push_back({"block ranges", "Terms' blocks start at 0 and follow each other, and fit each term's document count"});
    report.checks.push_back({"block doc ids", "Within each term, block doc ids increase, are below N, and have a nonzero length"});
    report.checks.push_back({"postings", "Terms' byte ranges tile each posting file in order; block addresses increase"});
    report.checks.push_back({"upper bounds", "Bounds are finite and not negative; each term's bound covers its blocks"});
    VerifyCheck& strings = report.checks[1];
    VerifyCheck& order = report.checks[2];
    VerifyCheck& ranges = report.checks[3];
    VerifyCheck& doc_id_check = report.checks[4];
    VerifyCheck& postings = report.checks[5];
    VerifyCheck& bounds = report.checks[6];

    const IndexMetadata& meta = index.metadata();
    const auto records = index.terms();
    const TermRecord& sentinel = index.sentinel();
    const auto bytes = index.term_bytes();
    const auto doc_ids = index.every_block_doc_id();
    const auto addrs = index.every_block_addr();
    const auto ubs = index.every_block_ub();
    const auto lengths = index.doc_lens();
    const count_t N = meta.n_docs;
    const count_t block_size = meta.block_size > 0 ? static_cast<count_t>(meta.block_size) : 0;

    // Postings are checked as a tiling: the merge writes terms back to back,
    // each posting file from byte 0, so every term starts where the previous
    // one in its file ended, and every byte belongs to exactly one term.
    count_t file = 0;       // the posting file being tiled
    addr_t covered = 0;     // bytes [0, covered) of it belong to terms seen so far
    auto close_file = [&](const count_t f, const addr_t covered_bytes) {
        const addr_t size = index.posting_file_size(static_cast<file_index_t>(f));
        if (covered_bytes != size) {
            fail(postings, std::format(
                "posting file {} has {} bytes, but its terms cover [0, {})", f, size, covered_bytes
            ));
        }
    };

    std::string_view previous_term;
    bool have_previous_term = false;
    addr_t expected_offset = 0;

    for (count_t i = 0; i < records.size(); i++) {
        const TermRecord& r = records[i];
        const TermRecord& next = i + 1 < records.size() ? records[i + 1] : sentinel;

        // Term strings, and their order.
        const bool string_valid = string_in_bounds(r, bytes) && r.string_length > 0;
        if (!string_valid || r.string_offset != expected_offset) {
            fail(strings, std::format(
                "{} has bytes [{}, {}) of {}; expected a non-empty range starting at {}",
                describe(i, r, bytes), r.string_offset, r.string_offset + r.string_length, bytes.size(), expected_offset
            ));
        }
        expected_offset = r.string_offset + r.string_length;

        if (string_valid) {
            const std::string_view term(bytes.data() + r.string_offset, r.string_length);
            // std::string_view compares bytes as unsigned values: the merge's order.
            if (have_previous_term && !(previous_term < term)) {
                fail(order, std::format("{} does not come after \"{}\"", describe(i, r, bytes), escape(previous_term)));
            }
            previous_term = term;
            have_previous_term = true;
        }

        // Block range.
        const count_t first = r.first_block, end = next.first_block;
        if (i == 0 && first != 0) {
            fail(ranges, std::format("{} starts at block {}: blocks before it belong to no term", describe(i, r, bytes), first));
        }
        const bool blocks_valid = first < end && end <= meta.block_count;
        if (!blocks_valid) {
            fail(ranges, std::format(
                "{} has blocks [{}, {}), which is empty or past the {} blocks", describe(i, r, bytes), first, end, meta.block_count
            ));
        } else {
            const count_t blocks = end - first;
            if (r.doc_count == 0 || r.doc_count <= (blocks - 1) * block_size || r.doc_count > blocks * block_size) {
                fail(ranges, std::format(
                    "{} has {} documents in {} blocks of up to {}", describe(i, r, bytes), r.doc_count, blocks, block_size
                ));
            }
        }

        // Block doc ids.
        if (blocks_valid) {
            for (count_t j = first; j < end; j++) {
                const doc_id_t doc_id = doc_ids[j];
                std::string why;
                if (doc_id >= N) why = std::format("starts at doc {}, but N is {}", doc_id, N);
                else if (lengths[doc_id] == 0) why = std::format("starts at doc {}, whose length is 0", doc_id);
                else if (j > first && doc_id <= doc_ids[j - 1]) why = std::format("starts at doc {}, not after block {}'s {}", doc_id, j - 1 - first, doc_ids[j - 1]);
                if (!why.empty()) {
                    fail(doc_id_check, std::format("{}: block {} {}", describe(i, r, bytes), j - first, why));
                    break;
                }
            }
        }

        // Postings.
        const count_t file_index = r.file_index;
        if (file_index >= meta.posting_file_count) {
            fail(postings, std::format(
                "{} is in posting file {}, but the index has {}", describe(i, r, bytes), file_index, meta.posting_file_count
            ));
        } else if (file_index < file) {
            fail(postings, std::format(
                "{} is in posting file {}, after a term in file {}", describe(i, r, bytes), file_index, file
            ));
        } else {
            if (file_index > file) {
                close_file(file, covered);
                for (count_t skipped = file + 1; skipped < file_index; skipped++) close_file(skipped, 0);
                file = file_index;
                covered = 0;
            }
            if (blocks_valid) {
                const addr_t size = index.posting_file_size(static_cast<file_index_t>(file_index));
                std::string why;
                if (addrs[first] != covered) {
                    why = std::format("starts at byte {}, but the bytes before {} belong to other terms", addrs[first], covered);
                }
                for (count_t j = first + 1; why.empty() && j < end; j++) {
                    if (addrs[j] <= addrs[j - 1]) {
                        why = std::format("has block {} at byte {}, not after block {}'s {}", j - first, addrs[j], j - 1 - first, addrs[j - 1]);
                    }
                }
                if (why.empty() && addrs[end - 1] >= r.end_addr) {
                    why = std::format("has its last block at byte {}, not before its end {}", addrs[end - 1], r.end_addr);
                }
                if (why.empty() && r.end_addr > size) {
                    why = std::format("ends at byte {}, past the end of posting file {} ({} bytes)", r.end_addr, file_index, size);
                }
                if (!why.empty()) fail(postings, std::format("{} {}", describe(i, r, bytes), why));
            }
            covered = r.end_addr;
        }

        // Upper bounds.
        if (!std::isfinite(r.term_ub) || r.term_ub < 0.0f) {
            fail(bounds, std::format("{} has bound {}", describe(i, r, bytes), r.term_ub));
        } else if (blocks_valid) {
            for (count_t j = first; j < end; j++) {
                const score_t ub = ubs[j];
                if (!std::isfinite(ub) || ub < 0.0f || ub > r.term_ub) {
                    fail(bounds, std::format(
                        "{}: block {} has bound {}, against the term's {}", describe(i, r, bytes), j - first, ub, r.term_ub
                    ));
                    break;
                }
            }
        }
    }

    // Whatever the terms did not reach: the rest of the last file they used,
    // and every later file, which must then be empty.
    if (meta.posting_file_count > 0) {
        close_file(file, covered);
        for (count_t f = file + 1; f < meta.posting_file_count; f++) close_file(f, 0);
    }

    return finish();
}
