#include "startorch/lexical/file_names.h"
#include "startorch/lexical/merge_inverted_blocks.h"
#include "startorch/lexical/index_format.h"
#include "startorch/lexical/index_reader.h"
#include "startorch/lexical/construct_inverted_blocks.h"
#include "startorch/lexical/build_index.h"
#include "startorch/lexical/build_params.h"
#include "startorch/lexical/bm25.h"
#include "startorch/utils/file_io.h"
#include "startorch/utils/vbe.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <gtest/gtest.h>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <unistd.h>
#include <unordered_map>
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

namespace MergeInvertedBlocksTest {
    class MergeInvertedBlocksTest : public testing::Test {
    protected:

        void SetUp() override {
            tmp_path = makeUniqueTempDir();
            block_dir = tmp_path / "blocks";
            merge_dir = tmp_path / "merged";
            fs::create_directory(block_dir);
            fs::create_directory(merge_dir);
        }

        void TearDown() override {
            fs::remove_all(tmp_path);
        }

        fs::path tmp_path, block_dir, merge_dir;

        // Writes a partial block (write_partial_index / Stream wire format)
        // containing a single term's postings.
        void write_raw_block(
            const std::string& file_name,
            const std::string& term,
            const std::vector<std::pair<unsigned long long, unsigned int>>& postings
        ) {
            SafeFile out(block_dir / file_name, "wb");
            unsigned int dict_size = 1;
            fwrite(&dict_size, sizeof(dict_size), 1, out.get());

            unsigned short term_size = term.size();
            unsigned int posting_list_size = postings.size();
            fwrite(&term_size, sizeof(term_size), 1, out.get());
            fwrite(&posting_list_size, sizeof(posting_list_size), 1, out.get());
            fwrite(term.c_str(), sizeof(char), term.size(), out.get());

            unsigned long long last = 0;
            unsigned char buf[BUFFER_LIMIT];
            for (auto [doc_id, freq] : postings) {
                int len = vbe_encode(doc_id - last, buf);
                fwrite(buf, sizeof(unsigned char), len, out.get());
                fwrite(&freq, sizeof(freq), 1, out.get());
                last = doc_id;
            }
        }

        // Writes a partial block containing multiple terms, dictionary
        // order matching the order given (mirrors write_partial_index,
        // which requires the dictionary to be sorted for a real one).
        void write_raw_block_multi(
            const std::string& file_name,
            const std::vector<std::pair<std::string, std::vector<std::pair<unsigned long long, unsigned int>>>>& terms
        ) {
            SafeFile out(block_dir / file_name, "wb");
            unsigned int dict_size = terms.size();
            fwrite(&dict_size, sizeof(dict_size), 1, out.get());

            for (const auto& [term, postings] : terms) {
                unsigned short term_size = term.size();
                unsigned int posting_list_size = postings.size();
                fwrite(&term_size, sizeof(term_size), 1, out.get());
                fwrite(&posting_list_size, sizeof(posting_list_size), 1, out.get());
                fwrite(term.c_str(), sizeof(char), term.size(), out.get());

                unsigned long long last = 0;
                unsigned char buf[BUFFER_LIMIT];
                for (auto [doc_id, freq] : postings) {
                    int len = vbe_encode(doc_id - last, buf);
                    fwrite(buf, sizeof(unsigned char), len, out.get());
                    fwrite(&freq, sizeof(freq), 1, out.get());
                    last = doc_id;
                }
            }
        }

        // Document lengths for the merge, as (doc_id, length) entries; ids not
        // listed have no tokens. The merge takes them in memory, as
        // build_index passes the lengths it counted during the SPIMI pass.
        void set_doc_lens(const std::vector<std::pair<unsigned long long, unsigned int>>& entries) {
            doc_lens.clear();
            for (auto [doc_id, len] : entries) {
                if (doc_id >= doc_lens.size()) doc_lens.resize(doc_id + 1, 0);
                doc_lens[doc_id] = len;
            }
        }

        std::vector<unsigned int> doc_lens;

        // Reads count postings starting at (file_index, start_addr).
        std::vector<std::pair<unsigned long long, unsigned int>> read_postings(
            unsigned int file_index, size_t start_addr, int count
        ) {
            std::vector<std::pair<unsigned long long, unsigned int>> out;
            SafeFile fp(merge_dir / file_names::posting_file_name(file_index), "rb");
            fseek(fp.get(), (long)start_addr, SEEK_SET);

            unsigned long long doc_id = 0;
            for (int k = 0; k < count; k++) {
                unsigned char buf[BUFFER_LIMIT];
                if (!read_vbe(fp.get(), buf)) break;
                doc_id += vbe_decode(buf);
                unsigned int freq;
                fread(&freq, sizeof(freq), 1, fp.get());
                out.push_back({doc_id, freq});
            }
            return out;
        }

        // Reads count postings starting at (file_index, start_addr) and
        // returns the file offset immediately after the last one read - for
        // checking TermMeta.end_addr's strict-endpoint property directly,
        // rather than hand-computing expected byte offsets.
        size_t read_postings_end_addr(unsigned int file_index, size_t start_addr, int count) {
            SafeFile fp(merge_dir / file_names::posting_file_name(file_index), "rb");
            fseek(fp.get(), (long)start_addr, SEEK_SET);

            for (int k = 0; k < count; k++) {
                unsigned char buf[BUFFER_LIMIT];
                read_vbe(fp.get(), buf);
                unsigned int freq;
                fread(&freq, sizeof(freq), 1, fp.get());
            }
            return (size_t)ftell(fp.get());
        }

        // Merges block_dir into merge_dir; returns the path of metadata.bin.
        fs::path merge(
            float k1 = 1.2f, float b = 0.75f, int block_size = 2, size_t split_size = (1ull << 30)
        ) {
            BuildParams params;
            params.k1 = k1;
            params.b = b;
            params.block_size = block_size;
            params.split_size = split_size;
            unsigned long long total_docs = 0, total_frequency = 0;
            for (unsigned int len : doc_lens) {
                if (len != 0) ++total_docs;
                total_frequency += len;
            }
            merge_partial_blocks(block_dir, merge_dir, doc_lens, total_docs, total_frequency, params);
            return merge_dir / file_names::METADATA_BIN;
        }

        // Merges, then reads every term back through IndexReader.
        std::unordered_map<std::string, TermMeta> run_merge(
            float k1 = 1.2f, float b = 0.75f, int block_size = 2, size_t split_size = (1ull << 30)
        ) {
            const IndexReader reader(merge(k1, b, block_size, split_size));
            std::unordered_map<std::string, TermMeta> out;
            for (const index_format::TermRecord& record : reader.terms()) {
                TermMeta tm;
                tm.term_ub = record.term_ub;
                tm.end_addr = record.end_addr;
                tm.doc_count = record.doc_count;
                tm.file_index = record.file_index;
                const auto doc_ids = reader.block_doc_ids(record);
                const auto addrs = reader.block_addrs(record);
                const auto ubs = reader.block_ubs(record);
                for (size_t j = 0; j < doc_ids.size(); j++) tm.block_meta_list.emplace_back(doc_ids[j], addrs[j], ubs[j]);
                out[std::string(reader.term_string(record))] = std::move(tm);
            }
            return out;
        }
    };

    TEST_F(MergeInvertedBlocksTest, MergesMultiShardMultiTermCorpus) {
        // Same 8-doc / 6-term / 3-shard corpus. Bound values below were
        // recomputed in float32 for IDF = ln((N - df + 0.5) / (df + 0.5) + 1).
        // doc lengths: [3,2,4,1,2,3,1,2] for docs 0..7 -> N=8, avgdl=2.25.
        set_doc_lens({{0,3},{1,2},{2,4},{3,1},{4,2},{5,3},{6,1},{7,2}});

        write_raw_block_multi(file_names::partial_block_file_name(0), {
            {"alpha", {{0,1}}},
            {"beta", {{0,1}}},
            {"delta", {{2,2}}},
            {"epsilon", {{2,1}}},
            {"gamma", {{0,1}}},
        });
        write_raw_block_multi(file_names::partial_block_file_name(1), {
            {"alpha", {{1,1},{2,1},{3,1},{5,1}}},
            {"beta", {{1,1},{4,1},{5,1}}},
            {"gamma", {{4,1},{5,1},{7,1}}},
        });
        write_raw_block_multi(file_names::partial_block_file_name(2), {
            {"alpha", {{7,1}}},
            {"zeta", {{6,1}}},
        });

        auto tm = run_merge(/*k1=*/1.2f, /*b=*/0.75f, /*block_size=*/2);

        ASSERT_EQ(tm.size(), 6);

        // doc_count for every term.
        EXPECT_EQ(tm["alpha"].doc_count, 6);
        EXPECT_EQ(tm["beta"].doc_count, 4);
        EXPECT_EQ(tm["gamma"].doc_count, 4);
        EXPECT_EQ(tm["delta"].doc_count, 1);
        EXPECT_EQ(tm["epsilon"].doc_count, 1);
        EXPECT_EQ(tm["zeta"].doc_count, 1);

        // end_addr: [block_meta_list[0].start_addr, end_addr) must hold
        // exactly this term's doc_count postings and nothing more or less
        // (strict endpoint property).
        for (const std::string& term : {"alpha", "beta", "gamma", "delta", "epsilon", "zeta"}) {
            const TermMeta& term_meta = tm[term];
            EXPECT_EQ(
                read_postings_end_addr(
                    term_meta.file_index, term_meta.block_meta_list[0].start_addr, term_meta.doc_count
                ),
                term_meta.end_addr
            ) << "term \"" << term << "\" end_addr mismatch";
        }

        // "alpha": 6 postings / block_size=2 -> 3 blocks: [0,1],[2,3],[5,7].
        // block_meta_list[i].doc_id is each block's absolute start_doc_id.
        ASSERT_EQ(tm["alpha"].block_meta_list.size(), 3);
        EXPECT_EQ(tm["alpha"].block_meta_list[0].doc_id, 0);
        EXPECT_EQ(tm["alpha"].block_meta_list[1].doc_id, 2);
        EXPECT_EQ(tm["alpha"].block_meta_list[2].doc_id, 5);
        EXPECT_NEAR(tm["alpha"].block_meta_list[0].block_ub, 0.340919f, 1e-4);
        EXPECT_NEAR(tm["alpha"].block_meta_list[1].block_ub, 0.421135f, 1e-4);
        EXPECT_NEAR(tm["alpha"].block_meta_list[2].block_ub, 0.340919f, 1e-4);
        EXPECT_NEAR(tm["alpha"].term_ub, 0.421135f, 1e-4);

        EXPECT_EQ(
            read_postings(tm["alpha"].file_index, tm["alpha"].block_meta_list[1].start_addr, 2),
            (std::vector<std::pair<unsigned long long, unsigned int>>{{2,1},{3,1}})
        );

        // "zeta": singleton, one partial block.
        ASSERT_EQ(tm["zeta"].block_meta_list.size(), 1);
        EXPECT_EQ(tm["zeta"].block_meta_list[0].doc_id, 6);
        EXPECT_NEAR(tm["zeta"].block_meta_list[0].block_ub, 2.318748f, 1e-3);
        EXPECT_NEAR(tm["zeta"].term_ub, 2.318748f, 1e-3);
        EXPECT_EQ(
            read_postings(tm["zeta"].file_index, tm["zeta"].block_meta_list[0].start_addr, 1),
            (std::vector<std::pair<unsigned long long, unsigned int>>{{6,1}})
        );
    }

    TEST_F(MergeInvertedBlocksTest, StreamsWithMultipleTermsAllGetMerged) {
        // Regression test: streams weren't being re-pushed into the term
        // heap after their first term was drained, so any stream
        // contributing more than one distinct term would silently lose
        // every term after its first. This shard has 3 terms in one
        // stream, none of which share a doc_id, so if the bug were back
        // only "aaa" would show up.
        set_doc_lens({{1,1},{2,1},{3,1}});
        write_raw_block_multi(file_names::partial_block_file_name(0), {
            {"aaa", {{1,1}}},
            {"bbb", {{2,1}}},
            {"ccc", {{3,1}}},
        });

        auto tm = run_merge();

        ASSERT_EQ(tm.size(), 3) << "not every term from a multi-term stream was merged";
        EXPECT_TRUE(tm.count("aaa"));
        EXPECT_TRUE(tm.count("bbb"));
        EXPECT_TRUE(tm.count("ccc"));
    }

    TEST_F(MergeInvertedBlocksTest, DuplicateDocIdSplitAcrossShardsAtBlockBoundaryMerges) {
        // A document's tokens for a term can be split across two SPIMI
        // partial blocks (build_partial_index's memory-limit check is
        // per-token, not per-document). This must merge into one posting,
        // even when the duplicate arrives exactly when the block buffer is
        // already full (block_size=2 here: doc5 then doc10's first copy
        // exactly fill the buffer before doc10's second copy arrives).
        set_doc_lens({{5,2},{10,3}});
        write_raw_block(file_names::partial_block_file_name(0), "omega", {{5,1},{10,3}});
        write_raw_block(file_names::partial_block_file_name(1), "omega", {{10,2}});

        auto tm = run_merge(1.2f, 0.75f, /*block_size=*/2);

        ASSERT_EQ(tm.size(), 1);
        const TermMeta& omega = tm["omega"];
        EXPECT_EQ(omega.doc_count, 2) << "doc10 counted as two documents instead of one";
        ASSERT_EQ(omega.block_meta_list.size(), 1);

        auto postings = read_postings(
            omega.file_index, omega.block_meta_list[0].start_addr, 2
        );
        ASSERT_EQ(postings.size(), 2);
        EXPECT_EQ(postings[0], (std::pair<unsigned long long, unsigned int>{5, 1}));
        EXPECT_EQ(postings[1], (std::pair<unsigned long long, unsigned int>{10, 5}))
            << "doc10's freq should be merged 3+2=5, not left as two separate entries";

        EXPECT_EQ(
            read_postings_end_addr(omega.file_index, omega.block_meta_list[0].start_addr, omega.doc_count),
            omega.end_addr
        );
    }

    TEST_F(MergeInvertedBlocksTest, EndAddrMarksExclusiveEndOfTermsByteRange) {
        set_doc_lens({{0,1},{1,1},{2,1}});
        write_raw_block_multi(file_names::partial_block_file_name(0), {
            {"aaa", {{0,1}}},
            {"bbb", {{1,1},{2,1}}},
        });

        // block_size=128 comfortably exceeds either term's posting count,
        // so each term lands in exactly one block, both in the same file
        // (posting_0000.bin), written back to back: "aaa" first, "bbb"
        // immediately after.
        auto tm = run_merge(1.2f, 0.75f, /*block_size=*/128);

        ASSERT_EQ(tm["aaa"].block_meta_list.size(), 1);
        ASSERT_EQ(tm["bbb"].block_meta_list.size(), 1);

        // Delta-encoding resets to 0 at each block's first item, so "aaa"'s
        // sole posting (doc_id=0) VBE-encodes its delta (0) in 1 byte, plus
        // a 4-byte freq = 5 bytes total. "bbb" starts immediately after.
        EXPECT_EQ(tm["aaa"].block_meta_list[0].start_addr, 0u);
        EXPECT_EQ(tm["aaa"].end_addr, 5u);
        EXPECT_EQ(tm["bbb"].block_meta_list[0].start_addr, 5u);

        // General property, not tied to the hand-verified byte count above:
        // reading exactly doc_count postings from the first block's
        // start_addr must land the cursor exactly on end_addr - no gap,
        // no overlap into whatever comes next.
        for (const std::string& term : {"aaa", "bbb"}) {
            const TermMeta& term_meta = tm[term];
            EXPECT_EQ(
                read_postings_end_addr(
                    term_meta.file_index, term_meta.block_meta_list[0].start_addr, term_meta.doc_count
                ),
                term_meta.end_addr
            ) << "term \"" << term << "\" end_addr mismatch";
        }
    }

    TEST_F(MergeInvertedBlocksTest, EmptyBlockDirProducesAnIndexWithNoTerms) {
        set_doc_lens({{0, 1}});
        // No block_*.bin written at all.

        std::unordered_map<std::string, TermMeta> tm;
        ASSERT_NO_THROW(tm = run_merge());
        ASSERT_EQ(tm.size(), 0);
    }

    TEST_F(MergeInvertedBlocksTest, SplitSizeRoutesTermsAcrossMultiplePostingFiles) {
        set_doc_lens({{0,1},{1,1},{2,1}});
        write_raw_block_multi(file_names::partial_block_file_name(0), {
            {"aaa", {{0,1}}},
            {"bbb", {{1,1}}},
            {"ccc", {{2,1}}},
        });

        // The split check runs *after* build_posting_list has already
        // written the current term's data, so crossing split_size while
        // writing term N only takes effect for term N+1 - term N itself
        // still lands wherever out_file already pointed. With split_size=1,
        // "aaa" (first term, check never fires yet) and "bbb" (crosses the
        // threshold, but too late to redirect its own write) both land in
        // file 0; "ccc" is the first term guaranteed to land in file 1.
        auto tm = run_merge(1.2f, 0.75f, /*block_size=*/128, /*split_size=*/1);

        ASSERT_EQ(tm.size(), 3);
        ASSERT_EQ(tm["aaa"].block_meta_list.size(), 1);
        ASSERT_EQ(tm["bbb"].block_meta_list.size(), 1);
        ASSERT_EQ(tm["ccc"].block_meta_list.size(), 1);

        unsigned int aaa_file = tm["aaa"].file_index;
        unsigned int bbb_file = tm["bbb"].file_index;
        unsigned int ccc_file = tm["ccc"].file_index;

        EXPECT_EQ(aaa_file, bbb_file) << "the term that crosses split_size still lands in the file already open";
        EXPECT_NE(bbb_file, ccc_file) << "the *next* term after crossing split_size should roll to a new file";

        EXPECT_EQ(
            read_postings(aaa_file, tm["aaa"].block_meta_list[0].start_addr, 1),
            (std::vector<std::pair<unsigned long long, unsigned int>>{{0,1}})
        );
        EXPECT_EQ(
            read_postings(bbb_file, tm["bbb"].block_meta_list[0].start_addr, 1),
            (std::vector<std::pair<unsigned long long, unsigned int>>{{1,1}})
        );
        EXPECT_EQ(
            read_postings(ccc_file, tm["ccc"].block_meta_list[0].start_addr, 1),
            (std::vector<std::pair<unsigned long long, unsigned int>>{{2,1}})
        );
    }

    TEST_F(MergeInvertedBlocksTest, MergeInvertedBlocksWritesMetadataFile) {
        set_doc_lens({{0,1},{1,1}});
        write_raw_block_multi(file_names::partial_block_file_name(0), {
            {"aaa", {{0,1}}},
            {"bbb", {{1,1}}},
        });

        merge(/*k1=*/1.3f, /*b=*/0.6f, /*block_size=*/4, /*split_size=*/(1ull << 20));

        // write_metadata writes both a human-readable .txt and the
        // authoritative .bin twin read_metadata actually parses.
        ASSERT_TRUE(fs::exists(merge_dir / file_names::METADATA_TXT));
        ASSERT_TRUE(fs::exists(merge_dir / file_names::METADATA_BIN));

        IndexMetadata meta;
        ASSERT_NO_THROW(meta = read_metadata(merge_dir / file_names::METADATA_BIN));

        EXPECT_EQ(meta.k1, 1.3f);
        EXPECT_EQ(meta.b, 0.6f);
        EXPECT_EQ(meta.avgdl, 1.0f);  // 2 tokens over 2 documents
        EXPECT_EQ(meta.block_size, 4);
        EXPECT_EQ(meta.split_size, (1ull << 20));
        EXPECT_EQ(meta.n_docs, 2u);
        EXPECT_EQ(meta.term_count, 2u);
        EXPECT_EQ(meta.block_count, 2u);
        EXPECT_EQ(meta.posting_file_count, 1u);
    }

    TEST_F(MergeInvertedBlocksTest, AvgdlCountsOnlyDocumentsWithTokensAndMatchesBlockBounds) {
        // Regression test: merge used to divide by doc_len_list.size(),
        // which also counts doc_id gaps, while the query engine divided by
        // documents with tokens. A smaller build-time avgdl made block upper
        // bounds lower than real query-time scores, so pruning could drop
        // documents. Doc ids 1 and 2 have no tokens here: doc_len_list spans
        // 4 slots but only 2 documents exist, 6 tokens total.
        set_doc_lens({{0,2},{3,4}});
        write_raw_block(file_names::partial_block_file_name(0), "omega", {{0,1},{3,2}});

        const float k1 = 1.2f, b = 0.75f;
        auto tm = run_merge(k1, b, /*block_size=*/128);

        const IndexMetadata meta = read_metadata(merge_dir / file_names::METADATA_BIN);
        const float avgdl = meta.avgdl;

        EXPECT_EQ(meta.n_docs, 4u) << "N spans doc ids 0 to 3, gaps included";
        EXPECT_EQ(avgdl, 3.0f) << "avgdl should be 6 tokens / 2 documents, not 6 / doc_len_list.size() = 1.5";

        // Scoring with the stored avgdl must never exceed the stored bounds.
        const unsigned long long N = 4;  // doc_len_list.size(), as both merge and query use
        const float doc0 = calc_BM25(N, /*df_t=*/2, /*tf=*/1.0f, /*doc_len=*/2.0f, avgdl, k1, b);
        const float doc3 = calc_BM25(N, /*df_t=*/2, /*tf=*/2.0f, /*doc_len=*/4.0f, avgdl, k1, b);

        ASSERT_EQ(tm["omega"].block_meta_list.size(), 1);
        const float block_ub = tm["omega"].block_meta_list[0].block_ub;
        EXPECT_GE(block_ub, doc0);
        EXPECT_GE(block_ub, doc3);
        EXPECT_FLOAT_EQ(block_ub, std::max(doc0, doc3));
        EXPECT_FLOAT_EQ(tm["omega"].term_ub, std::max(doc0, doc3));
    }

    // --- The term, block and length files, read as raw bytes ---

    namespace {
        std::vector<unsigned char> read_file(const fs::path& path) {
            std::ifstream in(path, std::ios::binary);
            return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
        }

        // The elements after a format 3 file's header. Fails the test if the
        // header is not this file's, or the body is not whole elements.
        template <typename T>
        std::vector<T> format3_body(const fs::path& path, const char (&magic)[4]) {
            const std::vector<unsigned char> bytes = read_file(path);
            index_format::FileHeader header{};
            EXPECT_GE(bytes.size(), sizeof(header)) << path;
            if (bytes.size() < sizeof(header)) return {};
            std::memcpy(&header, bytes.data(), sizeof(header));
            EXPECT_EQ(std::memcmp(header.magic, magic, 4), 0) << path;
            EXPECT_EQ(header.version, index_format::VERSION) << path;
            EXPECT_EQ(header.element_size, sizeof(T)) << path;
            const size_t body = bytes.size() - sizeof(header);
            EXPECT_EQ(body % sizeof(T), 0u) << path;
            std::vector<T> values(body / sizeof(T));
            std::memcpy(values.data(), bytes.data() + sizeof(header), values.size() * sizeof(T));
            return values;
        }
    }

    TEST_F(MergeInvertedBlocksTest, IndexFilesMatchAnIndependentMergeOfThePartialBlocks) {
        // The files are parsed here byte by byte, not through IndexReader, and
        // checked against a merge the test does itself: every term in byte
        // order, every block's postings, first doc id, address and bound, each
        // term's end address and bound, and the lengths.
        //
        // Doc id 4 has no tokens, so N (9) is not the document count (8).
        // Two partial blocks, blocks of 2 postings, a new posting file after
        // almost every term, a document whose "gamma" tokens are split across
        // both partial blocks, and a non-ASCII term, which sorts after every
        // ASCII one.
        set_doc_lens({{0,3},{1,2},{2,4},{3,1},{5,2},{6,3},{7,1},{8,2}});
        const std::string accented = "\xc3\xa9t\xc3\xa9";
        using Shard = std::vector<std::pair<std::string, std::vector<std::pair<unsigned long long, unsigned int>>>>;
        const std::vector<Shard> shards = {
            {
                {"alpha", {{0,1},{1,2},{2,1},{3,1}}},
                {"beta",  {{1,1}}},
                {"gamma", {{2,2},{3,1},{6,1}}},
                {"zeta",  {{0,3}}},
            },
            {
                {"alpha", {{5,1}}},
                {"beta",  {{6,2}}},
                {"gamma", {{5,1},{6,1},{7,1},{8,2}}},
                {accented, {{8,1}}},
            },
        };
        std::map<std::string, std::map<unsigned long long, unsigned int>> expected;  // byte order, like the index
        for (size_t shard = 0; shard < shards.size(); shard++) {
            write_raw_block_multi(file_names::partial_block_file_name(shard), shards[shard]);
            for (const auto& [term, postings] : shards[shard]) {
                for (auto [doc_id, freq] : postings) expected[term][doc_id] += freq;
            }
        }
        ASSERT_EQ(expected.rbegin()->first, accented);
        ASSERT_EQ(expected["gamma"][6], 2u) << "doc 6's gamma tokens come from both shards";

        const float k1 = 1.2f, b = 0.75f;
        const int block_size = 2;
        const IndexMetadata meta = read_metadata(merge(k1, b, block_size, /*split_size=*/1));
        EXPECT_EQ(meta.n_docs, 9u);
        EXPECT_EQ(meta.avgdl, 2.25f) << "18 tokens over 8 documents";
        EXPECT_EQ(meta.term_count, expected.size());
        EXPECT_GT(meta.posting_file_count, 1u);
        EXPECT_TRUE(fs::exists(merge_dir / file_names::posting_file_name(meta.posting_file_count - 1)));
        EXPECT_FALSE(fs::exists(merge_dir / file_names::posting_file_name(meta.posting_file_count)));

        const auto strings = format3_body<char>(merge_dir / file_names::TERM_STRINGS, index_format::TERM_STRINGS_MAGIC);
        const auto records = format3_body<index_format::TermRecord>(merge_dir / file_names::TERM_INDEX, index_format::TERM_INDEX_MAGIC);
        const auto doc_ids = format3_body<doc_id_t>(merge_dir / file_names::BLOCK_DOC_IDS, index_format::BLOCK_DOC_IDS_MAGIC);
        const auto addrs = format3_body<addr_t>(merge_dir / file_names::BLOCK_ADDRS, index_format::BLOCK_ADDRS_MAGIC);
        const auto ubs = format3_body<score_t>(merge_dir / file_names::BLOCK_UBS, index_format::BLOCK_UBS_MAGIC);

        ASSERT_EQ(records.size(), meta.term_count + 1) << "every term plus the sentinel";
        ASSERT_EQ(doc_ids.size(), meta.block_count);
        ASSERT_EQ(addrs.size(), meta.block_count);
        ASSERT_EQ(ubs.size(), meta.block_count);
        EXPECT_EQ(records.back().string_offset, strings.size());
        EXPECT_EQ(records.back().first_block, meta.block_count);

        size_t i = 0;
        count_t expected_blocks = 0;
        unsigned int previous_file = 0;
        for (const auto& [term, postings] : expected) {
            const index_format::TermRecord& r = records[i];
            ASSERT_EQ(std::string(strings.data() + r.string_offset, r.string_length), term) << "position " << i;
            EXPECT_EQ(r.doc_count, postings.size()) << term;
            EXPECT_GE(r.file_index, previous_file) << term;
            EXPECT_LT(r.file_index, meta.posting_file_count) << term;
            previous_file = r.file_index;

            const std::vector<std::pair<unsigned long long, unsigned int>> all(postings.begin(), postings.end());
            const size_t blocks = (all.size() + block_size - 1) / block_size;
            EXPECT_EQ(r.first_block, expected_blocks) << term;
            ASSERT_EQ(records[i + 1].first_block - r.first_block, blocks) << term;

            float term_ub = 0.0f;
            for (size_t j = 0; j < blocks; j++) {
                const size_t begin = j * block_size, end = std::min(all.size(), begin + block_size);
                const std::vector<std::pair<unsigned long long, unsigned int>> chunk(all.begin() + begin, all.begin() + end);
                const count_t block = r.first_block + j;

                EXPECT_EQ(doc_ids[block], chunk.front().first) << term << " block " << j;
                EXPECT_EQ(read_postings(r.file_index, addrs[block], chunk.size()), chunk) << term << " block " << j;
                float block_ub = 0.0f;
                for (auto [doc_id, freq] : chunk) {
                    block_ub = std::max(block_ub, calc_BM25(
                        meta.n_docs, all.size(), static_cast<float>(freq), static_cast<float>(doc_lens[doc_id]),
                        meta.avgdl, k1, b
                    ));
                }
                EXPECT_FLOAT_EQ(ubs[block], block_ub) << term << " block " << j;
                term_ub = std::max(term_ub, ubs[block]);
                if (j + 1 == blocks) {
                    EXPECT_EQ(read_postings_end_addr(r.file_index, addrs[block], chunk.size()), r.end_addr) << term;
                }
            }
            EXPECT_EQ(r.term_ub, term_ub) << term;
            expected_blocks += blocks;
            ++i;
        }
        EXPECT_EQ(meta.block_count, expected_blocks);

        const auto lengths = format3_body<doc_len_t>(merge_dir / file_names::DOC_LEN, index_format::DOC_LEN_MAGIC);
        ASSERT_EQ(lengths.size(), meta.n_docs);
        for (size_t doc_id = 0; doc_id < lengths.size(); doc_id++) {
            EXPECT_EQ(lengths[doc_id], doc_lens[doc_id]) << "doc " << doc_id;
        }
        EXPECT_EQ(lengths[4], 0u) << "the doc id with no tokens";
    }

    TEST_F(MergeInvertedBlocksTest, FailedBuildLeavesNoMetadata) {
        // A document too long for doc_len_t fails the build after the term
        // files are written. metadata.bin comes last, so it must not exist:
        // the engine refuses a folder without it.
        set_doc_lens({{0, 70000}});
        write_raw_block(file_names::partial_block_file_name(0), "aaa", {{0, 1}});

        ASSERT_THROW(merge(), std::runtime_error);
        EXPECT_TRUE(fs::exists(merge_dir / file_names::TERM_INDEX)) << "the build got past the term files";
        EXPECT_FALSE(fs::exists(merge_dir / file_names::METADATA_BIN));
        EXPECT_FALSE(fs::exists(merge_dir / file_names::METADATA_TXT));
    }

    // --- Opening the merged index / read_term_df_mapping ---

    TEST_F(MergeInvertedBlocksTest, ReaderOpensTheMergedIndexWithItsParameters) {
        set_doc_lens({{0,1},{1,2},{2,3}});
        write_raw_block_multi(file_names::partial_block_file_name(0), {
            {"aaa", {{0,1},{2,1}}},
            {"bbb", {{1,2},{2,2}}},
        });
        const IndexReader reader(merge(/*k1=*/1.3f, /*b=*/0.6f, /*block_size=*/4, /*split_size=*/(1ull << 20)));

        EXPECT_EQ(reader.posting_dir(), merge_dir);
        EXPECT_EQ(reader.metadata().k1, 1.3f);
        EXPECT_EQ(reader.metadata().b, 0.6f);
        EXPECT_EQ(reader.metadata().avgdl, 2.0f);  // 6 tokens over 3 documents
        EXPECT_EQ(reader.metadata().block_size, 4);
        EXPECT_EQ(reader.metadata().split_size, (1ull << 20));
        ASSERT_EQ(reader.terms().size(), 2u);
        for (const char* term : {"aaa", "bbb"}) {
            const index_format::TermRecord* record = reader.find_term(term);
            ASSERT_NE(record, nullptr) << term;
            EXPECT_EQ(record->doc_count, 2u) << term;
            EXPECT_EQ(reader.block_doc_ids(*record).size(), 1u) << term;
        }
    }

    TEST_F(MergeInvertedBlocksTest, ReaderOpensTheIndexAfterItsFolderIsRenamed) {
        // Every index file sits next to metadata.bin, which stores no paths,
        // so a renamed index folder (e.g. full_en -> full-en) still opens.
        set_doc_lens({{0,1},{1,1}});
        write_raw_block_multi(file_names::partial_block_file_name(0), {
            {"aaa", {{0,1}}},
            {"bbb", {{1,1}}},
        });
        merge();

        fs::path renamed_dir = tmp_path / "renamed";
        fs::rename(merge_dir, renamed_dir);
        ASSERT_FALSE(fs::exists(merge_dir));

        std::unique_ptr<IndexReader> reader;
        ASSERT_NO_THROW(reader = std::make_unique<IndexReader>(renamed_dir / file_names::METADATA_BIN));
        EXPECT_EQ(reader->posting_dir(), renamed_dir);
        EXPECT_EQ(reader->terms().size(), 2u);
        EXPECT_NE(reader->find_term("bbb"), nullptr);
    }

    TEST_F(MergeInvertedBlocksTest, ReadTermDfMappingIsSortedByDescendingDf) {
        set_doc_lens({{0,1},{1,2},{2,3}});
        write_raw_block_multi(file_names::partial_block_file_name(0), {
            {"aaa", {{0,1}}},
            {"bbb", {{0,1},{1,1},{2,1}}},
            {"ccc", {{1,1},{2,2}}},
        });
        run_merge();

        auto mapping = read_term_df_mapping(merge_dir / file_names::METADATA_BIN);

        std::vector<std::pair<std::string, count_t>> expected = {{"bbb", 3}, {"ccc", 2}, {"aaa", 1}};
        EXPECT_EQ(mapping, expected);
    }

    // --- Token stream order ---

    TEST_F(MergeInvertedBlocksTest, ShuffledAndSortedDocOrderBuildIdenticalIndexes) {
        // The tokenizer writes documents in corpus file order, not doc_id
        // order. The whole build (doc lengths, SPIMI, merge) must give the
        // same index either way. A tiny SPIMI memory limit splits each token
        // file into several partial blocks, whose doc_id ranges overlap in
        // the shuffled build.
        const unsigned long long doc_count = 40;
        auto doc_tokens = [](unsigned long long doc) {
            std::vector<std::string> tokens;
            if (doc == 13) return tokens;  // no tokens: leaves a doc_id gap
            for (unsigned long long j = 0; j < 1 + doc % 4; j++) {
                tokens.push_back(std::format("t{}", (doc * 7 + j) % 5));
                tokens.push_back(std::format("t{}", (doc + j) % 3));  // repeats give tf > 1
            }
            return tokens;
        };

        auto build = [&](const std::string& name, const std::vector<unsigned long long>& doc_order) {
            fs::path root = tmp_path / name;
            fs::path token_dir = root / "tokens", partial_dir = root / "partial", posting_dir = root / "posting";
            fs::create_directories(token_dir);

            // Two token files, split halfway through doc_order.
            const size_t half = doc_order.size() / 2;
            for (size_t file = 0; file < 2; file++) {
                SafeFile fp(token_dir / std::format("token_{:04}.bin", file), "wb");
                for (size_t i = (file == 0 ? 0 : half); i < (file == 0 ? half : doc_order.size()); i++) {
                    unsigned long long doc = doc_order[i];
                    for (const auto& term : doc_tokens(doc)) {
                        unsigned short term_size = term.size();
                        fwrite(&doc, sizeof(doc), 1, fp.get());
                        fwrite(&term_size, sizeof(term_size), 1, fp.get());
                        fwrite(term.c_str(), sizeof(char), term_size, fp.get());
                    }
                }
            }

            BuildParams params;
            params.block_size = 4;
            params.split_size = 64;     // several posting files
            params.mem_limit = 600;     // several partial blocks
            build_index(token_dir, partial_dir, posting_dir, params);

            EXPECT_GT(glob_files(partial_dir, "", file_names::PARTIAL_BLOCK_EXT).size(), 2u)
                << name << ": mem_limit should force several partial blocks";
            return posting_dir;
        };

        std::vector<unsigned long long> sorted_order, shuffled_order;
        for (unsigned long long i = 0; i < doc_count; i++) {
            sorted_order.push_back(i);
            shuffled_order.push_back((i * 17) % doc_count);  // a permutation: gcd(17, 40) = 1
        }
        fs::path sorted_dir = build("sorted", sorted_order);
        fs::path shuffled_dir = build("shuffled", shuffled_order);

        // Every file, metadata.bin included: it stores no paths, and every
        // other file depends only on the documents, not their order.
        auto index_files = [](const fs::path& dir) {
            std::map<std::string, std::vector<unsigned char>> files;
            for (const auto& entry : fs::directory_iterator(dir)) files[entry.path().filename().string()] = read_file(entry.path());
            return files;
        };
        const auto sorted = index_files(sorted_dir);
        const auto shuffled = index_files(shuffled_dir);
        ASSERT_GT(glob_files(sorted_dir, "posting_", ".bin").size(), 1u) << "split_size should force several posting files";
        ASSERT_EQ(sorted.size(), shuffled.size());
        for (const auto& [name, bytes] : sorted) {
            ASSERT_TRUE(shuffled.contains(name)) << name;
            EXPECT_TRUE(shuffled.at(name) == bytes) << name << " differs between sorted and shuffled doc order";
        }
    }
}

namespace BuildIndexTest {
    class BuildIndexTest : public testing::Test {
    protected:
        void SetUp() override { tmp_path = makeUniqueTempDir(); }
        void TearDown() override { fs::remove_all(tmp_path); }

        fs::path tmp_path;

        // 40 documents in a shuffled order across two token files; doc 13
        // has no tokens, and repeated terms give tf > 1.
        fs::path write_tokens(const std::string& name) {
            fs::path token_dir = tmp_path / name;
            fs::create_directories(token_dir);
            std::vector<unsigned long long> order;
            for (unsigned long long i = 0; i < 40; i++) order.push_back((i * 17) % 40);
            for (size_t file = 0; file < 2; file++) {
                SafeFile fp(token_dir / std::format("token_{:04}.bin", file), "wb");
                for (size_t i = (file == 0 ? 0 : 20); i < (file == 0 ? 20 : 40); i++) {
                    unsigned long long doc = order[i];
                    if (doc == 13) continue;
                    for (unsigned long long j = 0; j < 1 + doc % 4; j++) {
                        for (const std::string term : {std::format("t{}", (doc * 7 + j) % 5), std::format("t{}", (doc + j) % 3)}) {
                            unsigned short term_size = term.size();
                            fwrite(&doc, sizeof(doc), 1, fp.get());
                            fwrite(&term_size, sizeof(term_size), 1, fp.get());
                            fwrite(term.c_str(), sizeof(char), term_size, fp.get());
                        }
                    }
                }
            }
            return token_dir;
        }

        static std::string read_bytes(const fs::path& path) {
            std::ifstream in(path, std::ios::binary);
            return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        }

        // Every file of an index folder (not subfolders), by name.
        static std::map<std::string, std::string> index_files(const fs::path& dir) {
            std::map<std::string, std::string> files;
            for (const auto& entry : fs::directory_iterator(dir)) {
                if (entry.is_regular_file()) files[entry.path().filename().string()] = read_bytes(entry.path());
            }
            return files;
        }
    };

    TEST_F(BuildIndexTest, WritesExactlyTheIndexFiles) {
        // No format 2 file (block_meta.bin, doc_len_list.bin, doc_len_meta.bin)
        // and no stray file: the folder holds the six data files, metadata in
        // both forms, and posting_file_count posting files.
        fs::path token_dir = write_tokens("tokens");
        BuildParams params;
        params.block_size = 4;
        params.split_size = 64;     // several posting files
        params.mem_limit = 600;     // several partial blocks
        fs::path out = tmp_path / "posting";
        build_index(token_dir, tmp_path / "partial", out, params);

        const IndexMetadata meta = read_metadata(out / file_names::METADATA_BIN);
        ASSERT_GT(meta.posting_file_count, 1u);
        std::set<std::string> expected = {
            file_names::METADATA_TXT, file_names::METADATA_BIN,
            file_names::TERM_STRINGS, file_names::TERM_INDEX,
            file_names::BLOCK_DOC_IDS, file_names::BLOCK_ADDRS, file_names::BLOCK_UBS,
            file_names::DOC_LEN,
        };
        for (count_t i = 0; i < meta.posting_file_count; i++) expected.insert(file_names::posting_file_name(i));

        std::set<std::string> written;
        for (const auto& entry : fs::directory_iterator(out)) written.insert(entry.path().filename().string());
        EXPECT_EQ(written, expected);

        EXPECT_NO_THROW(IndexReader{out / file_names::METADATA_BIN});
    }

    TEST_F(BuildIndexTest, RemovesPartialBlocksLeftByAnEarlierBuild) {
        fs::path token_dir = write_tokens("tokens");
        BuildParams params;
        params.block_size = 4;

        fs::path clean_out = tmp_path / "clean" / "posting";
        build_index(token_dir, tmp_path / "clean" / "partial", clean_out, params);

        // A stale block with a term the real stream doesn't have.
        fs::path partial = tmp_path / "dirty" / "partial", out = tmp_path / "dirty" / "posting";
        fs::create_directories(partial);
        {
            std::unordered_map<std::string, PostingList> mapping;
            mapping["stale"].add_document(3);
            std::vector<std::string> dictionary = {"stale"};
            write_partial_index(partial / file_names::partial_block_file_name(99), mapping, dictionary);
        }
        build_index(token_dir, partial, out, params);

        EXPECT_FALSE(fs::exists(partial / file_names::partial_block_file_name(99)));
        EXPECT_TRUE(index_files(out) == index_files(clean_out)) << "the stale block must not be merged";
    }

    TEST_F(BuildIndexTest, InvalidParamsThrowBeforeReadingAnything) {
        BuildParams params;
        params.k1 = 0.0f;
        EXPECT_THROW(build_index(tmp_path / "missing", tmp_path / "partial", tmp_path / "out", params), std::invalid_argument);
        EXPECT_FALSE(fs::exists(tmp_path / "out"));
    }

    // --- Rebuilding over an existing index ---

    TEST_F(BuildIndexTest, RebuildWithFewerPostingFilesLeavesNoneBehind) {
        // The first build splits into many posting files, the rebuild into one.
        // The old posting_0001.bin and later must go: the verifier and searches
        // ignore files past posting_file_count, so leftovers would go unnoticed.
        fs::path token_dir = write_tokens("tokens");
        fs::path out = tmp_path / "posting", partial = tmp_path / "partial";
        BuildParams many;
        many.block_size = 4;
        many.split_size = 64;
        build_index(token_dir, partial, out, many);
        ASSERT_GT(read_metadata(out / file_names::METADATA_BIN).posting_file_count, 2u);

        BuildParams one = many;
        one.split_size = size_t(1) << 30;
        build_index(token_dir, partial, out, one);
        EXPECT_EQ(read_metadata(out / file_names::METADATA_BIN).posting_file_count, 1u);
        EXPECT_EQ(glob_files(out, file_names::POSTING_FILE_PREFIX, ".bin").size(), 1u);

        fs::path fresh = tmp_path / "fresh";
        build_index(token_dir, tmp_path / "fresh_partial", fresh, one);
        EXPECT_TRUE(index_files(out) == index_files(fresh)) << "a rebuild must equal a build into an empty folder";
    }

    TEST_F(BuildIndexTest, FailedRebuildLeavesAnIndexThatDoesNotLoad) {
        // The rebuild fails after the term files are written: one document has
        // more tokens than doc_len_t holds. The earlier build's metadata.bin
        // must not survive, or the half-written folder would load as finished.
        fs::path out = tmp_path / "posting", partial = tmp_path / "partial";
        build_index(write_tokens("tokens"), partial, out, BuildParams{});
        ASSERT_TRUE(fs::exists(out / file_names::METADATA_BIN));

        fs::path long_doc = tmp_path / "long_doc";
        fs::create_directories(long_doc);
        {
            SafeFile fp(long_doc / "token_0000.bin", "wb");
            const unsigned long long doc = 0;
            const std::string term = "x";
            const unsigned short term_size = term.size();
            for (int i = 0; i < 70000; i++) {
                fwrite(&doc, sizeof(doc), 1, fp.get());
                fwrite(&term_size, sizeof(term_size), 1, fp.get());
                fwrite(term.c_str(), sizeof(char), term_size, fp.get());
            }
        }
        EXPECT_THROW(build_index(long_doc, partial, out, BuildParams{}), std::runtime_error);

        EXPECT_FALSE(fs::exists(out / file_names::METADATA_BIN));
        EXPECT_FALSE(fs::exists(out / file_names::METADATA_TXT));
        EXPECT_THROW(IndexReader{out / file_names::METADATA_BIN}, std::runtime_error);
    }

    TEST_F(BuildIndexTest, MissingTokenStreamFailsBeforeDeletingAnything) {
        fs::path out = tmp_path / "posting", partial = tmp_path / "partial";
        build_index(write_tokens("tokens"), partial, out, BuildParams{});
        const auto before = index_files(out);
        const auto partials = glob_files(partial, file_names::PARTIAL_BLOCK_PREFIX, ".bin");

        fs::create_directories(tmp_path / "empty");
        for (const fs::path& token_dir : {tmp_path / "missing", tmp_path / "empty"}) {
            try {
                build_index(token_dir, partial, out, BuildParams{});
                ADD_FAILURE() << token_dir << ": a build without token files must fail";
            } catch (const std::runtime_error& e) {
                EXPECT_NE(std::string(e.what()).find("nothing was deleted"), std::string::npos) << e.what();
            }
            EXPECT_TRUE(index_files(out) == before) << token_dir << ": the index must be untouched";
            EXPECT_EQ(glob_files(partial, file_names::PARTIAL_BLOCK_PREFIX, ".bin"), partials) << token_dir;
        }
        EXPECT_NO_THROW(IndexReader{out / file_names::METADATA_BIN});
    }

    TEST_F(BuildIndexTest, RebuildKeepsFilesItDoesNotWrite) {
        // Format 2 leftovers and anything else in the index folder are not the
        // build's to delete (lexical_opt.md §3.7 removes them explicitly).
        fs::path out = tmp_path / "posting";
        fs::create_directories(out);
        for (const char* name : {"block_meta.bin", "doc_len_list.bin", "notes.txt"}) {
            std::ofstream(out / name) << "not the build's";
        }
        build_index(write_tokens("tokens"), tmp_path / "partial", out, BuildParams{});
        for (const char* name : {"block_meta.bin", "doc_len_list.bin", "notes.txt"}) {
            EXPECT_EQ(read_bytes(out / name), "not the build's") << name;
        }
    }

    TEST_F(BuildIndexTest, StrayBinFilesInTheInputFoldersAreNotRead) {
        // SPIMI reads only token_*.bin and the merge only block_*.bin, the
        // files the build itself deletes and rewrites. A stray .bin of garbage
        // in either folder would otherwise be parsed as input.
        fs::path token_dir = write_tokens("tokens");
        BuildParams params;
        params.block_size = 4;
        fs::path clean = tmp_path / "clean";
        build_index(token_dir, tmp_path / "clean_partial", clean, params);

        fs::path partial = tmp_path / "partial";
        fs::create_directories(partial);
        std::ofstream(token_dir / "notes.bin", std::ios::binary) << "garbage that is not a token stream";
        std::ofstream(partial / "stray.bin", std::ios::binary) << "garbage that is not a partial block";
        fs::path out = tmp_path / "posting";
        ASSERT_NO_THROW(build_index(token_dir, partial, out, params));

        EXPECT_TRUE(index_files(out) == index_files(clean));
        EXPECT_TRUE(fs::exists(partial / "stray.bin")) << "not the build's to delete";
    }

    TEST_F(BuildIndexTest, RefusesAPartialFolderThatIsTheIndexFolder) {
        // The stale-partials cleanup deletes block_*.bin, which in the index
        // folder would match block_doc_ids.bin, block_addrs.bin and block_ubs.bin.
        fs::path out = tmp_path / "posting";
        build_index(write_tokens("tokens"), tmp_path / "partial", out, BuildParams{});
        const auto before = index_files(out);

        EXPECT_THROW(build_index(tmp_path / "tokens", out, out, BuildParams{}), std::runtime_error);
        EXPECT_TRUE(index_files(out) == before);
    }
}

namespace BuildParamsTest {
    TEST(BuildParamsTest, DefaultsAreValid) {
        EXPECT_NO_THROW(BuildParams{}.validate());
    }

    TEST(BuildParamsTest, AcceptsBothCorporasParameters) {
        BuildParams openalex;                    // k1 1.2, b 0.75
        BuildParams msmarco;
        msmarco.k1 = 0.82f;                      // Anserini's MS MARCO setting,
        msmarco.b = 0.68f;                       // outside the old documented [1, 2]
        EXPECT_NO_THROW(openalex.validate());
        EXPECT_NO_THROW(msmarco.validate());
    }

    TEST(BuildParamsTest, RejectsEachOutOfRangeField) {
        const float nan = std::numeric_limits<float>::quiet_NaN();
        for (float k1 : {0.0f, -1.0f, 5.01f, nan}) {
            BuildParams p;
            p.k1 = k1;
            EXPECT_THROW(p.validate(), std::invalid_argument) << "k1 = " << k1;
        }
        for (float b : {-0.01f, 1.01f, nan}) {
            BuildParams p;
            p.b = b;
            EXPECT_THROW(p.validate(), std::invalid_argument) << "b = " << b;
        }
        BuildParams block;
        block.block_size = 0;
        EXPECT_THROW(block.validate(), std::invalid_argument);
        BuildParams split;
        split.split_size = 0;
        EXPECT_THROW(split.validate(), std::invalid_argument);
        BuildParams mem;
        mem.mem_limit = 0;
        EXPECT_THROW(mem.validate(), std::invalid_argument);
    }

    TEST(BuildParamsTest, AcceptsRangeEdges) {
        BuildParams p;
        p.k1 = 5.0f;
        p.b = 0.0f;
        EXPECT_NO_THROW(p.validate());
        p.b = 1.0f;
        EXPECT_NO_THROW(p.validate());
    }
}

namespace MetadataTest {
    class MetadataTest : public testing::Test {
    protected:

        void SetUp() override {
            tmp_path = makeUniqueTempDir();
        }

        void TearDown() override {
            fs::remove_all(tmp_path);
        }

        static IndexMetadata sample() {
            IndexMetadata meta;
            meta.k1 = 1.2f;
            meta.b = 0.75f;
            meta.avgdl = 39.72734f;
            meta.block_size = 128;
            meta.split_size = (1ull << 30);
            meta.n_docs = 345897793ull;
            meta.term_count = 24698967ull;
            meta.block_count = 93937047ull;
            meta.posting_file_count = 47;
            return meta;
        }

        fs::path tmp_path;
    };

    TEST_F(MetadataTest, WriteThenReadRoundTrips) {
        fs::path txt_path = tmp_path / file_names::METADATA_TXT;
        fs::path bin_path = tmp_path / file_names::METADATA_BIN;

        write_metadata(txt_path, sample());
        ASSERT_TRUE(fs::exists(bin_path));
        EXPECT_EQ(fs::file_size(bin_path), 64u) << "format 3 metadata is 64 bytes";

        // Binary storage is exact - no tolerance needed.
        const IndexMetadata meta = read_metadata(bin_path);
        EXPECT_EQ(meta.k1, 1.2f);
        EXPECT_EQ(meta.b, 0.75f);
        EXPECT_EQ(meta.avgdl, 39.72734f);
        EXPECT_EQ(meta.block_size, 128);
        EXPECT_EQ(meta.split_size, (1ull << 30));
        EXPECT_EQ(meta.n_docs, 345897793ull);
        EXPECT_EQ(meta.term_count, 24698967ull);
        EXPECT_EQ(meta.block_count, 93937047ull);
        EXPECT_EQ(meta.posting_file_count, 47u);
    }

    TEST_F(MetadataTest, WriteThenReadRoundTripsValuesPastThirtyTwoBits) {
        // Regression guard against field-order mixups, against values that
        // would NOT survive "%f" round-tripping (1.69161642f lost precision in
        // the old text format), and against any count stored narrower than
        // 64 bits.
        fs::path txt_path = tmp_path / file_names::METADATA_TXT;
        fs::path bin_path = tmp_path / file_names::METADATA_BIN;
        IndexMetadata meta;
        meta.k1 = 1.69161642f;
        meta.b = 0.30673251f;
        meta.avgdl = 2.71828183f;
        meta.block_size = 256;
        meta.split_size = 12345678ull;
        meta.n_docs = 5000000001ull;
        meta.term_count = 6000000002ull;
        meta.block_count = 7000000003ull;
        meta.posting_file_count = 8000000004ull;

        write_metadata(txt_path, meta);
        const IndexMetadata read = read_metadata(bin_path);

        EXPECT_EQ(read.k1, meta.k1);
        EXPECT_EQ(read.b, meta.b);
        EXPECT_EQ(read.avgdl, meta.avgdl);
        EXPECT_EQ(read.block_size, 256);
        EXPECT_EQ(read.split_size, 12345678ull);
        EXPECT_EQ(read.n_docs, 5000000001ull);
        EXPECT_EQ(read.term_count, 6000000002ull);
        EXPECT_EQ(read.block_count, 7000000003ull);
        EXPECT_EQ(read.posting_file_count, 8000000004ull);
    }

    TEST_F(MetadataTest, WriteMetadataAlsoWritesHumanReadableTextFile) {
        fs::path txt_path = tmp_path / file_names::METADATA_TXT;
        IndexMetadata meta = sample();
        meta.avgdl = 2.5f;

        write_metadata(txt_path, meta);
        ASSERT_TRUE(fs::exists(txt_path));

        SafeFile in(txt_path, "r");
        std::string content;
        char buf[256];
        while (std::fgets(buf, sizeof(buf), in.get()) != nullptr) {
            content += buf;
        }

        EXPECT_NE(content.find(std::format("format_version={}\n", METADATA_FORMAT_VERSION)), std::string::npos);
        EXPECT_NE(content.find("k1=1.2\n"), std::string::npos);
        EXPECT_NE(content.find("b=0.75\n"), std::string::npos);
        EXPECT_NE(content.find("avgdl=2.5\n"), std::string::npos);
        EXPECT_NE(content.find("block_size=128\n"), std::string::npos);
        EXPECT_NE(content.find("split_size=1073741824\n"), std::string::npos);
        EXPECT_NE(content.find("n_docs=345897793\n"), std::string::npos);
        EXPECT_NE(content.find("term_count=24698967\n"), std::string::npos);
        EXPECT_NE(content.find("block_count=93937047\n"), std::string::npos);
        EXPECT_NE(content.find("posting_file_count=47\n"), std::string::npos);
        EXPECT_EQ(content.find("_dir="), std::string::npos) << "no paths are stored";
    }

    TEST_F(MetadataTest, ReadThrowsOnMissingFile) {
        ASSERT_THROW(read_metadata(tmp_path / "does_not_exist.bin"), std::runtime_error);
    }

    TEST_F(MetadataTest, ReadThrowsOnFileTruncatedBeforeTrailingField) {
        fs::path txt_path = tmp_path / file_names::METADATA_TXT;
        fs::path bin_path = tmp_path / file_names::METADATA_BIN;
        write_metadata(txt_path, sample());

        // Every field but the trailing 8-byte posting_file_count is intact.
        std::error_code ec;
        fs::resize_file(bin_path, fs::file_size(bin_path) - 4, ec);
        ASSERT_FALSE(ec);

        ASSERT_THROW(read_metadata(bin_path), std::runtime_error);
    }

    TEST_F(MetadataTest, ReadThrowsOnFileWithTrailingBytes) {
        fs::path txt_path = tmp_path / file_names::METADATA_TXT;
        fs::path bin_path = tmp_path / file_names::METADATA_BIN;
        write_metadata(txt_path, sample());
        {
            std::ofstream out(bin_path, std::ios::binary | std::ios::app);
            out.put('x');
        }
        ASSERT_THROW(read_metadata(bin_path), std::runtime_error);
    }

    TEST_F(MetadataTest, ReadThrowsOnFileTruncatedInsideMagic) {
        fs::path txt_path = tmp_path / file_names::METADATA_TXT;
        fs::path bin_path = tmp_path / file_names::METADATA_BIN;
        write_metadata(txt_path, sample());

        std::error_code ec;
        fs::resize_file(bin_path, 1, ec);
        ASSERT_FALSE(ec);

        ASSERT_THROW(read_metadata(bin_path), std::runtime_error);
    }

    TEST_F(MetadataTest, ReadRejectsFormatOneFileWithRebuildMessage) {
        // Format 1 began with a length-prefixed absolute path.
        fs::path bin_path = tmp_path / file_names::METADATA_BIN;
        {
            SafeFile out(bin_path, "wb");
            std::string path = "/data/scholar_rank/posting/full_en/posting";
            unsigned short len = path.size();
            fwrite(&len, sizeof(len), 1, out.get());
            fwrite(path.data(), 1, path.size(), out.get());
            float k1 = 1.2f;
            fwrite(&k1, sizeof(k1), 1, out.get());
        }

        try {
            read_metadata(bin_path);
            FAIL() << "a format 1 file must not load";
        }
        catch (const std::runtime_error& e) {
            EXPECT_NE(std::string(e.what()).find("Rebuild the index"), std::string::npos) << e.what();
        }
    }

    TEST_F(MetadataTest, ReadRejectsFormatTwoFileWithRebuildMessage) {
        // Format 2: magic, version 2, then k1, b, avgdl, block_size, split_size.
        fs::path bin_path = tmp_path / file_names::METADATA_BIN;
        {
            SafeFile out(bin_path, "wb");
            fwrite("STMD", 1, 4, out.get());
            unsigned int version = 2;
            float k1 = 1.2f, b = 0.75f, avgdl = 39.7f;
            int block_size = 128;
            size_t split_size = (1ull << 30);
            fwrite(&version, sizeof(version), 1, out.get());
            fwrite(&k1, sizeof(k1), 1, out.get());
            fwrite(&b, sizeof(b), 1, out.get());
            fwrite(&avgdl, sizeof(avgdl), 1, out.get());
            fwrite(&block_size, sizeof(block_size), 1, out.get());
            fwrite(&split_size, sizeof(split_size), 1, out.get());
        }

        try {
            read_metadata(bin_path);
            FAIL() << "a format 2 file must not load";
        }
        catch (const std::runtime_error& e) {
            EXPECT_NE(std::string(e.what()).find("format 2"), std::string::npos) << e.what();
            EXPECT_NE(std::string(e.what()).find("Rebuild the index"), std::string::npos) << e.what();
        }
    }

    TEST_F(MetadataTest, ReadRejectsUnknownFormatVersion) {
        fs::path bin_path = tmp_path / file_names::METADATA_BIN;
        {
            SafeFile out(bin_path, "wb");
            fwrite("STMD", 1, 4, out.get());
            unsigned int version = METADATA_FORMAT_VERSION + 1;
            fwrite(&version, sizeof(version), 1, out.get());
        }
        ASSERT_THROW(read_metadata(bin_path), std::runtime_error);
    }
}
