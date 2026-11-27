#include "startorch/lexical/index_reader.h"
#include "startorch/lexical/file_names.h"
#include "startorch/utils/logger.h"

#include <algorithm>
#include <cstring>
#include <format>
#include <limits>
#include <stdexcept>

namespace fs = std::filesystem;
using index_format::FileHeader;
using index_format::TermRecord;

namespace {
    // Maps one data file and checks its header: magic, version, element size,
    // and a body of whole elements. Counts are checked by the caller, which
    // knows them from metadata.bin.
    SafeFileMmap open_data_file(const fs::path& path, const char (&magic)[4], const std::uint32_t element_size) {
        if (!fs::exists(path)) {
            throw std::runtime_error(std::format(
                "Index file {} is missing. The index is incomplete or older than format {}: rebuild it.",
                path.string(), index_format::VERSION
            ));
        }
        if (fs::file_size(path) < sizeof(FileHeader)) {
            throw std::runtime_error(std::format("Index file {} is too short to hold its header.", path.string()));
        }

        SafeFileMmap file(path);
        FileHeader header;
        std::memcpy(&header, file.data(), sizeof(header));

        if (std::memcmp(header.magic, magic, sizeof(header.magic)) != 0) {
            throw std::runtime_error(std::format(
                "Index file {} does not start with the magic number {}: it is not the file its name says.",
                path.string(), std::string_view(magic, 4)
            ));
        }
        if (header.version != index_format::VERSION) {
            throw std::runtime_error(std::format(
                "Index file {} has format {}, but this build reads format {}. Rebuild the index.",
                path.string(), header.version, index_format::VERSION
            ));
        }
        if (header.element_size != element_size) {
            throw std::runtime_error(std::format(
                "Index file {} stores {}-byte elements, but this build reads {}-byte ones. "
                "A type in index_types.h changed: rebuild the index.",
                path.string(), header.element_size, element_size
            ));
        }
        if ((file.size() - sizeof(FileHeader)) % element_size != 0) {
            throw std::runtime_error(std::format(
                "Index file {} does not hold a whole number of {}-byte elements: it is truncated or corrupt.",
                path.string(), element_size
            ));
        }
        return file;
    }

    // The elements after a data file's header. The mapping is page-aligned
    // and the header is 16 bytes, so every element type is properly aligned.
    template <typename T>
    std::span<const T> body_of(const SafeFileMmap& file) {
        return {
            reinterpret_cast<const T*>(file.data() + sizeof(FileHeader)),
            (file.size() - sizeof(FileHeader)) / sizeof(T)
        };
    }

    void expect_count(const fs::path& path, const size_t actual, const count_t expected, const char* what) {
        if (actual != expected) {
            throw std::runtime_error(std::format(
                "Index file {} holds {} {}, but metadata.bin says {}. "
                "The files do not belong together, or one is truncated: rebuild the index.",
                path.string(), actual, what, expected
            ));
        }
    }
}

IndexReader::IndexReader(const fs::path& meta_path) :
    dir(meta_path.parent_path()),
    meta(read_metadata(meta_path)),
    strings_file(open_data_file(dir / file_names::TERM_STRINGS, index_format::TERM_STRINGS_MAGIC, sizeof(char))),
    records_file(open_data_file(dir / file_names::TERM_INDEX, index_format::TERM_INDEX_MAGIC, sizeof(TermRecord))),
    block_doc_ids_file(open_data_file(dir / file_names::BLOCK_DOC_IDS, index_format::BLOCK_DOC_IDS_MAGIC, sizeof(doc_id_t))),
    block_addrs_file(open_data_file(dir / file_names::BLOCK_ADDRS, index_format::BLOCK_ADDRS_MAGIC, sizeof(addr_t))),
    block_ubs_file(open_data_file(dir / file_names::BLOCK_UBS, index_format::BLOCK_UBS_MAGIC, sizeof(score_t))),
    doc_len_file(open_data_file(dir / file_names::DOC_LEN, index_format::DOC_LEN_MAGIC, sizeof(doc_len_t)))
{
    strings = body_of<char>(strings_file);
    records = body_of<TermRecord>(records_file);
    all_block_doc_ids = body_of<doc_id_t>(block_doc_ids_file);
    all_block_addrs = body_of<addr_t>(block_addrs_file);
    all_block_ubs = body_of<score_t>(block_ubs_file);
    lengths = body_of<doc_len_t>(doc_len_file);

    expect_count(dir / file_names::TERM_INDEX, records.size(), meta.term_count + 1, "term records (with the sentinel)");
    expect_count(dir / file_names::BLOCK_DOC_IDS, all_block_doc_ids.size(), meta.block_count, "blocks");
    expect_count(dir / file_names::BLOCK_ADDRS, all_block_addrs.size(), meta.block_count, "blocks");
    expect_count(dir / file_names::BLOCK_UBS, all_block_ubs.size(), meta.block_count, "blocks");
    expect_count(dir / file_names::DOC_LEN, lengths.size(), meta.n_docs, "document lengths");

    const TermRecord& sentinel = records.back();
    expect_count(dir / file_names::TERM_STRINGS, strings.size(), sentinel.string_offset, "bytes (per the sentinel record)");
    if (sentinel.first_block != meta.block_count) {
        throw std::runtime_error(std::format(
            "The sentinel record in {} ends the blocks at {}, but metadata.bin counts {}. Rebuild the index.",
            (dir / file_names::TERM_INDEX).string(), sentinel.first_block, meta.block_count
        ));
    }

    if (meta.posting_file_count > count_t(std::numeric_limits<file_index_t>::max()) + 1) {
        throw std::runtime_error(std::format(
            "metadata.bin counts {} posting files, more than file_index_t can name.", meta.posting_file_count
        ));
    }
    posting_files.reserve(meta.posting_file_count);
    for (count_t i = 0; i < meta.posting_file_count; i++) {
        const fs::path path = dir / file_names::posting_file_name(static_cast<unsigned int>(i));
        if (!fs::exists(path)) {
            throw std::runtime_error(std::format(
                "Posting file {} is missing; metadata.bin counts {}. Rebuild the index.",
                path.string(), meta.posting_file_count
            ));
        }
        // The merge can leave its last posting file empty, and an empty file
        // cannot be mapped. No term points into it; check_record rejects any
        // that does.
        if (fs::file_size(path) == 0) {
            posting_files.emplace_back(std::nullopt);
        } else {
            posting_files.emplace_back(SafeFileMmap(path));
        }
    }
}

std::string_view IndexReader::term_string(const TermRecord& record) const {
    if (record.string_offset > strings.size() || record.string_length > strings.size() - record.string_offset) {
        throw std::runtime_error(std::format(
            "A term record points at bytes [{}, {}) of {}, which holds {}. Rebuild the index.",
            record.string_offset, record.string_offset + record.string_length,
            (dir / file_names::TERM_STRINGS).string(), strings.size()
        ));
    }
    return {strings.data() + record.string_offset, record.string_length};
}

const TermRecord* IndexReader::find_term(const std::string_view term) const {
    const auto all = terms();
    // std::string_view compares bytes as unsigned values: the merge's order.
    auto it = std::lower_bound(all.begin(), all.end(), term, [this](const TermRecord& record, std::string_view target) {
        return term_string(record) < target;
    });
    if (it == all.end() || term_string(*it) != term) return nullptr;
    check_record(*it);
    return &*it;
}

std::pair<count_t, count_t> IndexReader::block_range(const TermRecord& record) const {
    const TermRecord& next = *(&record + 1);
    if (record.first_block >= next.first_block || next.first_block > meta.block_count) {
        throw std::runtime_error(std::format(
            "Term {} has blocks [{}, {}), which is empty or past the {} blocks in the index. Rebuild the index.",
            term_string(record), record.first_block, next.first_block, meta.block_count
        ));
    }
    return {record.first_block, next.first_block};
}

std::span<const doc_id_t> IndexReader::block_doc_ids(const TermRecord& record) const {
    const auto [first, end] = block_range(record);
    return all_block_doc_ids.subspan(first, end - first);
}

std::span<const addr_t> IndexReader::block_addrs(const TermRecord& record) const {
    const auto [first, end] = block_range(record);
    return all_block_addrs.subspan(first, end - first);
}

std::span<const score_t> IndexReader::block_ubs(const TermRecord& record) const {
    const auto [first, end] = block_range(record);
    return all_block_ubs.subspan(first, end - first);
}

const SafeFileMmap& IndexReader::posting_file(const file_index_t index) const {
    if (index >= posting_files.size() || !posting_files[index].has_value()) {
        throw std::runtime_error(std::format(
            "Posting file {} is not a non-empty posting file of the index in {} ({} files).",
            index, dir.string(), posting_files.size()
        ));
    }
    return *posting_files[index];
}

addr_t IndexReader::posting_file_size(const file_index_t index) const {
    if (index >= posting_files.size()) {
        throw std::runtime_error(std::format(
            "Posting file {} is not a posting file of the index in {} ({} files).",
            index, dir.string(), posting_files.size()
        ));
    }
    return posting_files[index].has_value() ? posting_files[index]->size() : 0;
}

void IndexReader::check_record(const TermRecord& record) const {
    const std::string_view term = term_string(record);
    const auto [first, end] = block_range(record);

    if (record.doc_count == 0) {
        throw std::runtime_error(std::format("Term {} has a document count of 0. Rebuild the index.", term));
    }
    const SafeFileMmap& file = posting_file(record.file_index);
    if (record.end_addr > file.size() || all_block_addrs[first] >= record.end_addr) {
        throw std::runtime_error(std::format(
            "Term {}'s postings [{}, {}) do not fit posting file {} ({} bytes). Rebuild the index.",
            term, all_block_addrs[first], record.end_addr, record.file_index, file.size()
        ));
    }
}

std::vector<std::pair<std::string, count_t>> read_term_df_mapping(const fs::path& meta_path) {
    Logger logger(__FILE_NAME__, Logger::INFO);
    logger.log(std::format("Reading every term's document frequency from {}.", meta_path.string()));

    const IndexReader index(meta_path);
    std::vector<std::pair<std::string, count_t>> results;
    results.reserve(index.terms().size());
    for (const TermRecord& record : index.terms()) {
        results.emplace_back(std::string(index.term_string(record)), record.doc_count);
    }

    // Stable: terms with equal df stay in byte order, so the output is the same
    // on every build of the same corpus (query generation depends on it).
    std::stable_sort(results.begin(), results.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
    logger.log(std::format("Read {} terms.", results.size()));
    return results;
}
