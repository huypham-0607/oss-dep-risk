#include "startorch/lexical/doc_len_counter.h"
#include "startorch/lexical/construct_inverted_blocks.h"
#include "startorch/lexical/file_names.h"
#include "startorch/utils/file_io.h"

#include <cstdio>
#include <filesystem>
#include <gtest/gtest.h>
#include <stdexcept>
#include <string>
#include <unistd.h>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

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

namespace DocLenCounterTest {
    TEST(DocLenCounterTest, CountsTokensPerDocumentInAnyOrder) {
        DocLenCounter counter;
        for (unsigned long long doc_id : {5ull, 2ull, 5ull, 0ull, 5ull}) counter.add(doc_id);

        EXPECT_EQ(counter.lengths, (std::vector<unsigned int>{1, 0, 1, 0, 0, 3}));
        EXPECT_EQ(counter.total_docs(), 3u) << "ids 1, 3 and 4 have no tokens";
        EXPECT_EQ(counter.total_frequency, 5u);
    }

    TEST(DocLenCounterTest, EmptyCounterHasNoDocuments) {
        DocLenCounter counter;
        EXPECT_TRUE(counter.lengths.empty());
        EXPECT_EQ(counter.total_docs(), 0u);
        EXPECT_EQ(counter.total_frequency, 0u);
    }

    // The build counts lengths during the SPIMI pass (build_index), so these
    // run construct_inverted_blocks with a counter over a real token stream.
    class CountDuringSpimiTest : public testing::Test {
    protected:
        void SetUp() override {
            tmp_path = makeUniqueTempDir();
            in_dir = tmp_path / "in";
            out_dir = tmp_path / "out";
            fs::create_directory(in_dir);
            fs::create_directory(out_dir);
        }

        void TearDown() override {
            fs::remove_all(tmp_path);
        }

        fs::path tmp_path;
        fs::path in_dir;
        fs::path out_dir;

        void write_stream(
            const std::string& file_name,
            const std::vector<std::pair<unsigned long long, std::string>>& v
        ) {
            SafeFile fp(in_dir / file_name, "wb");
            for (const auto& [doc_id, term] : v) {
                fwrite(&doc_id, sizeof(doc_id), 1, fp.get());
                unsigned short term_length = term.size();
                fwrite(&term_length, sizeof(term_length), 1, fp.get());
                fwrite(term.c_str(), sizeof(char), term_length, fp.get());
            }
        }

        DocLenCounter count(const size_t mem_limit = size_t(1) << 20) {
            DocLenCounter counter;
            construct_inverted_blocks(in_dir, out_dir, mem_limit, &counter);
            return counter;
        }
    };

    TEST_F(CountDuringSpimiTest, SingleFileMultipleDocs) {
        write_stream("token_0000.bin", {
            {3, "a"}, {3, "b"}, {5, "c"}, {5, "d"}, {5, "e"}, {8, "f"}
        });

        const DocLenCounter counter = count();
        EXPECT_EQ(counter.lengths, (std::vector<unsigned int>{0, 0, 0, 2, 0, 3, 0, 0, 1}));
        EXPECT_EQ(counter.total_docs(), 3u);
        EXPECT_EQ(counter.total_frequency, 6u);
    }

    TEST_F(CountDuringSpimiTest, FirstDocIdIsZero) {
        // Regression test: the very first document processed must not be
        // silently dropped when its doc_id happens to equal the loop's
        // zero-initialized sentinel.
        write_stream("token_0000.bin", {
            {0, "a"}, {0, "b"}, {3, "c"}, {5, "d"}
        });

        EXPECT_EQ(count().lengths, (std::vector<unsigned int>{2, 0, 0, 1, 0, 1}));
    }

    TEST_F(CountDuringSpimiTest, LastDocumentIsNotDropped) {
        // Regression test: entries only used to get flushed on a doc_id
        // transition, silently dropping whichever document was last.
        write_stream("token_0000.bin", { {1, "a"}, {2, "b"}, {2, "c"} });

        EXPECT_EQ(count().lengths, (std::vector<unsigned int>{0, 1, 2}));
    }

    TEST_F(CountDuringSpimiTest, MultipleInputFilesContinueAcrossBoundary) {
        write_stream("token_0000.bin", { {1, "a"}, {1, "b"} });
        write_stream("token_0001.bin", { {4, "c"}, {4, "d"}, {4, "e"} });

        EXPECT_EQ(count().lengths, (std::vector<unsigned int>{0, 2, 0, 0, 3}));
    }

    TEST_F(CountDuringSpimiTest, UnsortedDocIdsCountTheSameAsSorted) {
        // Documents arrive out of doc_id order, including across files.
        write_stream("token_0000.bin", { {8, "f"}, {3, "a"}, {3, "b"} });
        write_stream("token_0001.bin", { {5, "c"}, {5, "d"}, {5, "e"}, {0, "g"} });

        const DocLenCounter counter = count();
        EXPECT_EQ(counter.lengths, (std::vector<unsigned int>{1, 0, 0, 2, 0, 3, 0, 0, 1}));
        EXPECT_EQ(counter.total_docs(), 4u);
        EXPECT_EQ(counter.total_frequency, 7u);
    }

    TEST_F(CountDuringSpimiTest, CountsEveryTokenWhenTheMemoryLimitSplitsTheStream) {
        // A tiny memory limit ends a partial block in the middle of a file,
        // and in the middle of a document. The token at each cut must be
        // counted exactly once.
        std::vector<std::pair<unsigned long long, std::string>> v;
        std::vector<unsigned int> expected(30, 0);
        for (unsigned long long doc = 0; doc < 30; doc++) {
            for (unsigned long long j = 0; j < 1 + doc % 5; j++) {
                v.push_back({doc, "term" + std::to_string((doc + j) % 7)});
                ++expected[doc];
            }
        }
        write_stream("token_0000.bin", v);

        const DocLenCounter counter = count(/*mem_limit=*/600);
        EXPECT_GT(glob_files(out_dir, "", file_names::PARTIAL_BLOCK_EXT).size(), 2u)
            << "mem_limit should force several partial blocks";
        EXPECT_EQ(counter.lengths, expected);
        EXPECT_EQ(counter.total_frequency, v.size());
    }

    TEST_F(CountDuringSpimiTest, EmptyInputCountsNothing) {
        const DocLenCounter counter = count();
        EXPECT_TRUE(counter.lengths.empty());
        EXPECT_EQ(counter.total_docs(), 0u);
    }

    TEST_F(CountDuringSpimiTest, DocumentLengthExceedsUnsignedCharBound) {
        // Regression test: document length used to be unsigned char (max
        // 255). 300 tokens must not wrap (300 mod 256 = 44). doc_len.bin's
        // own limit, 65,535, is tested in index_writer_tests.
        std::vector<std::pair<unsigned long long, std::string>> v;
        for (int i = 0; i < 300; i++) v.push_back({0, "x"});
        v.push_back({1, "y"});
        write_stream("token_0000.bin", v);

        EXPECT_EQ(count().lengths, (std::vector<unsigned int>{300, 1}));
    }

    TEST_F(CountDuringSpimiTest, DocumentLengthAtOldUnsignedCharWraparoundPoint) {
        // Exactly 256 tokens: the first value that would have become 0 under
        // the old unsigned char type.
        std::vector<std::pair<unsigned long long, std::string>> v;
        for (int i = 0; i < 256; i++) v.push_back({0, "x"});
        write_stream("token_0000.bin", v);

        EXPECT_EQ(count().lengths, (std::vector<unsigned int>{256}));
    }
}
