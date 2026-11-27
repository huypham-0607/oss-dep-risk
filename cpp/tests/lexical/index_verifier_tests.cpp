#include "startorch/lexical/index_verifier.h"
#include "startorch/lexical/build_index.h"
#include "startorch/lexical/build_params.h"
#include "startorch/lexical/file_names.h"
#include "startorch/lexical/index_format.h"
#include "startorch/lexical/index_reader.h"
#include "startorch/utils/file_io.h"

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <gtest/gtest.h>
#include <limits>
#include <stdexcept>
#include <string>
#include <unistd.h>
#include <vector>

namespace fs = std::filesystem;
using index_format::FileHeader;
using index_format::TermRecord;

fs::path makeUniqueTempDir() {
    fs::path base = fs::temp_directory_path();
    for (int i = 0; i < 100; ++i) {
        auto candidate = base / (
            "gtest_" + std::to_string(::getpid())
            + "_" + std::to_string(i)
            + "_" + std::to_string(std::rand())
        );
        if (fs::exists(candidate)) continue;
        std::error_code ec;
        if (fs::create_directory(candidate, ec)) return candidate;
    }
    throw std::runtime_error("could not create temp dir");
}

namespace IndexVerifierTest {
    // A valid index built by the real pipeline (build_index), then broken on
    // disk one way per test. 40 documents: five common terms t0-t4 with
    // several blocks each, and one rare term u<doc> per document; doc 13 has no
    // tokens. A small split size gives several posting files with several
    // terms in each.
    class IndexVerifierTest : public testing::Test {
    protected:
        void SetUp() override {
            tmp_path = makeUniqueTempDir();
        }

        void TearDown() override {
            fs::remove_all(tmp_path);
        }

        fs::path tmp_path, index_dir;

        fs::path build(const size_t split_size = 64) {
            const fs::path token_dir = tmp_path / "tokens";
            fs::create_directories(token_dir);
            {
                SafeFile fp(token_dir / "token_0000.bin", "wb");
                for (unsigned long long doc = 0; doc < 40; doc++) {
                    if (doc == 13) continue;
                    std::vector<std::string> tokens = {std::format("u{}", doc)};
                    for (unsigned long long j = 0; j < 1 + doc % 3; j++) tokens.push_back(std::format("t{}", (doc + j) % 5));
                    for (const std::string& term : tokens) {
                        unsigned short term_size = term.size();
                        fwrite(&doc, sizeof(doc), 1, fp.get());
                        fwrite(&term_size, sizeof(term_size), 1, fp.get());
                        fwrite(term.c_str(), sizeof(char), term_size, fp.get());
                    }
                }
            }
            BuildParams params;
            params.block_size = 2;
            params.split_size = split_size;
            index_dir = tmp_path / "posting";
            build_index(token_dir, tmp_path / "partial", index_dir, params);
            return meta_path();
        }

        fs::path meta_path() const { return index_dir / file_names::METADATA_BIN; }

        // What a test needs to know to break the index on purpose, read before
        // any file is changed.
        struct Layout {
            std::vector<TermRecord> records;    // without the sentinel
            std::vector<std::string> terms;
            std::vector<doc_id_t> doc_ids;
            std::vector<addr_t> addrs;
            IndexMetadata meta;

            count_t blocks(count_t i) const {
                const count_t end = i + 1 < records.size() ? records[i + 1].first_block : meta.block_count;
                return end - records[i].first_block;
            }
            count_t find(const std::string& term) const {
                for (count_t i = 0; i < terms.size(); i++) if (terms[i] == term) return i;
                throw std::runtime_error("no term " + term);
            }
            count_t most_blocks() const {
                count_t best = 0;
                for (count_t i = 1; i < records.size(); i++) if (blocks(i) > blocks(best)) best = i;
                return best;
            }
        };

        Layout layout() const {
            const IndexReader reader(meta_path());
            Layout l;
            l.meta = reader.metadata();
            for (const TermRecord& r : reader.terms()) {
                l.records.push_back(r);
                l.terms.emplace_back(reader.term_string(r));
            }
            l.doc_ids.assign(reader.every_block_doc_id().begin(), reader.every_block_doc_id().end());
            l.addrs.assign(reader.every_block_addr().begin(), reader.every_block_addr().end());
            return l;
        }

        // Overwrites element `index` of a data file, after its header.
        template <typename T>
        void patch(const char* file_name, const count_t index, const T& value) const {
            std::fstream f(index_dir / file_name, std::ios::in | std::ios::out | std::ios::binary);
            ASSERT_TRUE(f.is_open()) << file_name;
            f.seekp(static_cast<std::streamoff>(sizeof(FileHeader) + index * sizeof(T)));
            f.write(reinterpret_cast<const char*>(&value), sizeof(T));
        }

        void patch_record(const count_t index, const TermRecord& record) const {
            patch(file_names::TERM_INDEX, index, record);
        }
    };

    const VerifyCheck& check_named(const VerifyReport& report, const std::string& name) {
        for (const VerifyCheck& check : report.checks) if (check.name == name) return check;
        throw std::runtime_error("no check " + name);
    }

    std::string all_examples(const VerifyReport& report) {
        std::string out;
        for (const VerifyCheck& check : report.checks) {
            for (const std::string& example : check.examples) out += "\n  " + check.name + ": " + example;
        }
        return out;
    }

    // The named check fails exactly `failures` times (or at least once, if
    // failures is 0), and every other check passes.
    void expect_only(const VerifyReport& report, const std::string& name, const count_t failures = 0) {
        ASSERT_TRUE(report.loaded) << all_examples(report);
        EXPECT_FALSE(report.ok());
        for (const VerifyCheck& check : report.checks) {
            if (check.name != name) {
                EXPECT_EQ(check.failures, 0u) << check.name << all_examples(report);
            } else if (failures == 0) {
                EXPECT_GT(check.failures, 0u) << name;
            } else {
                EXPECT_EQ(check.failures, failures) << name << all_examples(report);
            }
        }
    }

    bool any_example_contains(const VerifyCheck& check, const std::string& text) {
        for (const std::string& example : check.examples) if (example.find(text) != std::string::npos) return true;
        return false;
    }

    // --- Valid indexes ---

    TEST_F(IndexVerifierTest, ValidIndexPasses) {
        const VerifyReport report = verify_index(build());

        ASSERT_TRUE(report.loaded);
        EXPECT_TRUE(report.ok()) << all_examples(report);
        EXPECT_EQ(report.checks.size(), 7u);
        EXPECT_GE(report.seconds, 0.0);

        // The fixture covers what the checks walk over.
        const Layout l = layout();
        EXPECT_EQ(report.metadata.term_count, l.records.size());
        EXPECT_GT(l.meta.posting_file_count, 2u) << "several posting files";
        EXPECT_GT(l.blocks(l.most_blocks()), 2u) << "a term with several blocks";
        bool shared_file = false;
        for (count_t i = 1; i < l.records.size(); i++) shared_file |= l.records[i].file_index == l.records[i - 1].file_index;
        EXPECT_TRUE(shared_file) << "a posting file holding several terms";
    }

    TEST_F(IndexVerifierTest, IndexWhoseLastPostingFileIsEmptyPasses) {
        // The merge can leave its last posting file empty (see query_engine_tests).
        const VerifyReport report = verify_index(build(/*split_size=*/1));
        const IndexMetadata meta = read_metadata(meta_path());
        ASSERT_EQ(fs::file_size(index_dir / file_names::posting_file_name(meta.posting_file_count - 1)), 0u);
        EXPECT_TRUE(report.ok()) << all_examples(report);
    }

    // --- files: the load checks ---

    TEST_F(IndexVerifierTest, TruncatedFileFailsTheLoadAndStopsThere) {
        build();
        fs::resize_file(index_dir / file_names::BLOCK_UBS, fs::file_size(index_dir / file_names::BLOCK_UBS) - sizeof(score_t));

        const VerifyReport report = verify_index(meta_path());
        EXPECT_FALSE(report.loaded);
        EXPECT_FALSE(report.ok());
        ASSERT_EQ(report.checks.size(), 1u) << "nothing else can be checked";
        EXPECT_EQ(report.checks[0].name, "files");
        EXPECT_EQ(report.checks[0].failures, 1u);
        EXPECT_TRUE(any_example_contains(report.checks[0], file_names::BLOCK_UBS)) << all_examples(report);
    }

    TEST_F(IndexVerifierTest, MissingMetadataFailsTheLoad) {
        build();
        fs::remove(meta_path());

        VerifyReport report;
        ASSERT_NO_THROW(report = verify_index(meta_path()));
        EXPECT_FALSE(report.loaded);
        EXPECT_EQ(check_named(report, "files").failures, 1u);
    }

    // --- term strings and term order ---

    TEST_F(IndexVerifierTest, TermOutOfOrderFails) {
        build();
        const Layout l = layout();
        const count_t i = l.find("u20");
        // "u20" becomes "\x01\x01\x01", which sorts before the term ahead of it.
        for (count_t k = 0; k < l.records[i].string_length; k++) {
            patch(file_names::TERM_STRINGS, l.records[i].string_offset + k, char('\x01'));
        }

        const VerifyReport report = verify_index(meta_path());
        expect_only(report, "term order", 1);
        EXPECT_TRUE(any_example_contains(check_named(report, "term order"), "\\x01")) << "bytes are escaped";
    }

    TEST_F(IndexVerifierTest, DuplicateTermFails) {
        build();
        const Layout l = layout();
        const count_t i = l.find("t3");
        ASSERT_EQ(l.terms[i - 1], "t2");
        patch(file_names::TERM_STRINGS, l.records[i].string_offset + 1, '2');  // "t3" becomes "t2"

        expect_only(verify_index(meta_path()), "term order", 1);
    }

    TEST_F(IndexVerifierTest, GapBetweenTermStringsFails) {
        build();
        const Layout l = layout();
        ASSERT_EQ(l.terms[0], "t0");
        TermRecord first = l.records[0];
        first.string_length = 1;  // "t0" becomes "t": still in order, but byte 1 belongs to no term
        patch_record(0, first);

        const VerifyReport report = verify_index(meta_path());
        expect_only(report, "term strings", 1);
        EXPECT_TRUE(any_example_contains(check_named(report, "term strings"), "term #1")) << all_examples(report);
    }

    // --- block ranges ---

    TEST_F(IndexVerifierTest, DocCountThatDoesNotFitTheBlocksFails) {
        build();
        const Layout l = layout();
        const count_t many = l.most_blocks(), one = l.find("u7");

        TermRecord too_many = l.records[many];
        too_many.doc_count = l.blocks(many) * l.meta.block_size + 1;
        patch_record(many, too_many);
        TermRecord none = l.records[one];
        none.doc_count = 0;
        patch_record(one, none);

        expect_only(verify_index(meta_path()), "block ranges", 2);
    }

    // --- block doc ids ---

    TEST_F(IndexVerifierTest, BlockDocIdsThatDoNotIncreaseFail) {
        build();
        const Layout l = layout();
        const count_t i = l.most_blocks();
        const count_t first = l.records[i].first_block;
        patch(file_names::BLOCK_DOC_IDS, first + 1, l.doc_ids[first]);

        expect_only(verify_index(meta_path()), "block doc ids", 1);
    }

    TEST_F(IndexVerifierTest, BlockDocIdAtOrPastNFails) {
        build();
        const Layout l = layout();
        const count_t i = l.find("u5");
        patch(file_names::BLOCK_DOC_IDS, l.records[i].first_block, doc_id_t(l.meta.n_docs));

        expect_only(verify_index(meta_path()), "block doc ids", 1);
    }

    TEST_F(IndexVerifierTest, BlockDocIdWithNoLengthFails) {
        build();
        const Layout l = layout();
        const count_t i = l.find("u5");
        patch(file_names::BLOCK_DOC_IDS, l.records[i].first_block, doc_id_t(13));  // doc 13 has no tokens

        const VerifyReport report = verify_index(meta_path());
        expect_only(report, "block doc ids", 1);
        EXPECT_TRUE(any_example_contains(check_named(report, "block doc ids"), "length is 0")) << all_examples(report);
    }

    // --- postings ---

    TEST_F(IndexVerifierTest, TermStartingAfterAGapFails) {
        build();
        const Layout l = layout();
        // A one-block term that is not the first in its posting file.
        count_t i = 1;
        while (l.records[i].file_index != l.records[i - 1].file_index || l.blocks(i) != 1) i++;
        patch(file_names::BLOCK_ADDRS, l.records[i].first_block, l.addrs[l.records[i].first_block] + 1);

        expect_only(verify_index(meta_path()), "postings", 1);
    }

    TEST_F(IndexVerifierTest, BlockAddressesThatDoNotIncreaseFail) {
        build();
        const Layout l = layout();
        const count_t first = l.records[l.most_blocks()].first_block;
        patch(file_names::BLOCK_ADDRS, first + 1, l.addrs[first]);

        expect_only(verify_index(meta_path()), "postings", 1);
    }

    TEST_F(IndexVerifierTest, TermEndingPastItsPostingFileFails) {
        build();
        const Layout l = layout();
        const count_t last = l.records.size() - 1;
        TermRecord r = l.records[last];
        r.end_addr += 5;
        patch_record(last, r);

        const VerifyReport report = verify_index(meta_path());
        expect_only(report, "postings");
        EXPECT_TRUE(any_example_contains(check_named(report, "postings"), "past the end")) << all_examples(report);
    }

    TEST_F(IndexVerifierTest, TermInAPostingFileTheIndexDoesNotHaveFails) {
        build();
        const Layout l = layout();
        TermRecord r = l.records[2];
        r.file_index = static_cast<file_index_t>(l.meta.posting_file_count);
        patch_record(2, r);

        const VerifyReport report = verify_index(meta_path());
        expect_only(report, "postings");
        EXPECT_TRUE(any_example_contains(check_named(report, "postings"), "but the index has")) << all_examples(report);
    }

    TEST_F(IndexVerifierTest, PostingBytesNoTermCoversFail) {
        build();
        {
            std::ofstream out(index_dir / file_names::posting_file_name(0), std::ios::binary | std::ios::app);
            out.write("junk", 4);
        }

        const VerifyReport report = verify_index(meta_path());
        expect_only(report, "postings", 1);
        EXPECT_TRUE(any_example_contains(check_named(report, "postings"), "posting file 0")) << all_examples(report);
    }

    // --- upper bounds ---

    TEST_F(IndexVerifierTest, TermBoundBelowABlockBoundFails) {
        build();
        const Layout l = layout();
        const count_t i = l.most_blocks();
        TermRecord r = l.records[i];
        r.term_ub *= 0.5f;
        patch_record(i, r);

        expect_only(verify_index(meta_path()), "upper bounds", 1);
    }

    TEST_F(IndexVerifierTest, NonFiniteBoundsFail) {
        build();
        const Layout l = layout();
        patch(file_names::BLOCK_UBS, l.records[l.find("u3")].first_block, std::numeric_limits<score_t>::quiet_NaN());
        TermRecord r = l.records[l.find("u4")];
        r.term_ub = std::numeric_limits<score_t>::infinity();
        patch_record(l.find("u4"), r);

        expect_only(verify_index(meta_path()), "upper bounds", 2);
    }

    // --- The report ---

    TEST_F(IndexVerifierTest, CountsEveryFailureButKeepsTheFirstFewExamples) {
        build();
        const Layout l = layout();
        for (count_t i = 0; i < l.records.size(); i++) {
            TermRecord r = l.records[i];
            r.term_ub = -1.0f;
            patch_record(i, r);
        }
        ASSERT_GT(l.records.size(), VERIFY_MAX_EXAMPLES);

        const VerifyReport report = verify_index(meta_path());
        expect_only(report, "upper bounds", l.records.size());
        EXPECT_EQ(check_named(report, "upper bounds").examples.size(), VERIFY_MAX_EXAMPLES);
    }

    TEST_F(IndexVerifierTest, GarbageRecordsAreReportedWithoutCrashing) {
        // Every record but the sentinel overwritten with 0xFF bytes: offsets,
        // block indexes and file numbers far out of range, NaN bounds. The
        // verifier must not read out of bounds or throw.
        build();
        const Layout l = layout();
        TermRecord garbage;
        std::memset(&garbage, 0xFF, sizeof(garbage));
        for (count_t i = 0; i < l.records.size(); i++) patch_record(i, garbage);

        VerifyReport report;
        ASSERT_NO_THROW(report = verify_index(meta_path()));
        ASSERT_TRUE(report.loaded) << "the headers and counts are intact";
        EXPECT_FALSE(report.ok());
        for (const char* name : {"term strings", "block ranges", "postings", "upper bounds"}) {
            EXPECT_GT(check_named(report, name).failures, 0u) << name;
        }
    }
}
