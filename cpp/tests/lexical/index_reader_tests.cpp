#include "test_index_builder.h"

#include "startorch/lexical/file_names.h"
#include "startorch/lexical/index_format.h"
#include "startorch/lexical/index_reader.h"
#include "startorch/lexical/index_writer.h"
#include "startorch/lexical/merge_inverted_blocks.h"

#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <iterator>
#include <random>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using index_format::TermRecord;

namespace {
    fs::path make_temp_dir() {
        std::random_device rd;
        for (int i = 0; i < 100; ++i) {
            fs::path dir = fs::temp_directory_path() / ("startorch_index_reader_" + std::to_string(rd()));
            if (fs::create_directory(dir)) return dir;
        }
        throw std::runtime_error("Could not create a temporary directory.");
    }

    std::vector<unsigned char> read_bytes(const fs::path& path) {
        std::ifstream in(path, std::ios::binary);
        return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    }

    void write_bytes(const fs::path& path, const std::vector<unsigned char>& bytes) {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    }

    // Overwrites a value at offset in a file, in place.
    template <typename T>
    void patch(const fs::path& path, const size_t offset, const T value) {
        auto bytes = read_bytes(path);
        std::memcpy(bytes.data() + offset, &value, sizeof(T));
        write_bytes(path, bytes);
    }

    // Byte offset of field `field_offset` in term record `index` of term_index.bin.
    size_t record_field(const size_t index, const size_t field_offset) {
        return sizeof(index_format::FileHeader) + index * sizeof(TermRecord) + field_offset;
    }

    const std::string ACCENTED = "\xc3\xa9t\xc3\xa9";
}

class IndexReaderTest : public testing::Test {
protected:
    void SetUp() override { dir = make_temp_dir(); }
    void TearDown() override { fs::remove_all(dir); }

    // Four terms, one posting file each. In byte order: apple, banana, cherry,
    // and the accented term (UTF-8 bytes sort after ASCII). Doc 3 has no tokens.
    fs::path build_small_index(count_t extra_posting_files = 0) {
        TestIndexBuilder builder(dir);
        addr_t end;
        auto apple = builder.write_posting_file(0, {{{0, 1}, {2, 2}}, {{5, 1}}}, {0.5f, 0.75f}, &end);
        builder.add_term("apple", TestIndexBuilder::term_meta(apple, 3, 0, end, 0.75f));
        auto cherry = builder.write_posting_file(2, {{{4, 3}}}, {1.25f}, &end);
        builder.add_term("cherry", TestIndexBuilder::term_meta(cherry, 1, 2, end, 1.25f));
        auto banana = builder.write_posting_file(1, {{{1, 1}, {2, 1}}}, {0.25f}, &end);
        builder.add_term("banana", TestIndexBuilder::term_meta(banana, 2, 1, end, 0.25f));
        auto accented = builder.write_posting_file(3, {{{5, 2}}}, {2.0f}, &end);
        builder.add_term(ACCENTED, TestIndexBuilder::term_meta(accented, 1, 3, end, 2.0f));
        builder.posting_file_count += extra_posting_files;
        return builder.finish({2, 1, 3, 0, 1, 4}, /*block_size=*/2, 1.2f, 0.75f, 2.2f);
    }

    fs::path dir;
};

// --- Lookups ---

TEST_F(IndexReaderTest, FindsEveryTermAndNothingElse) {
    const IndexReader index(build_small_index());
    for (const std::string term : {"apple", "banana", "cherry", ACCENTED.c_str()}) {
        const TermRecord* record = index.find_term(term);
        ASSERT_NE(record, nullptr) << term;
        EXPECT_EQ(index.term_string(*record), term);
    }
    for (const std::string absent : {"", "a", "appl", "apples", "b", "bananas", "zzz", "\xc3\xa9"}) {
        EXPECT_EQ(index.find_term(absent), nullptr) << absent;
    }
}

TEST_F(IndexReaderTest, TermsAreInByteOrderWithNonAsciiLast) {
    const IndexReader index(build_small_index());
    std::vector<std::string> terms;
    for (const TermRecord& record : index.terms()) terms.emplace_back(index.term_string(record));
    EXPECT_EQ(terms, (std::vector<std::string>{"apple", "banana", "cherry", ACCENTED}));
}

TEST_F(IndexReaderTest, ExposesBlocksLengthsAndMetadata) {
    const IndexReader index(build_small_index());
    const TermRecord& apple = *index.find_term("apple");
    EXPECT_EQ(apple.doc_count, 3u);
    EXPECT_EQ(apple.file_index, 0u);
    EXPECT_EQ(apple.term_ub, 0.75f);

    const auto doc_ids = index.block_doc_ids(apple);
    const auto addrs = index.block_addrs(apple);
    const auto ubs = index.block_ubs(apple);
    EXPECT_EQ(std::vector<doc_id_t>(doc_ids.begin(), doc_ids.end()), (std::vector<doc_id_t>{0, 5}));
    EXPECT_EQ(addrs.size(), 2u);
    EXPECT_EQ(addrs[0], 0u);
    EXPECT_GT(addrs[1], addrs[0]);
    EXPECT_EQ(std::vector<score_t>(ubs.begin(), ubs.end()), (std::vector<score_t>{0.5f, 0.75f}));

    const auto lengths = index.doc_lens();
    EXPECT_EQ(std::vector<doc_len_t>(lengths.begin(), lengths.end()), (std::vector<doc_len_t>{2, 1, 3, 0, 1, 4}));

    const IndexMetadata& meta = index.metadata();
    EXPECT_EQ(meta.n_docs, 6u);
    EXPECT_EQ(meta.term_count, 4u);
    EXPECT_EQ(meta.block_count, 5u);
    EXPECT_EQ(meta.posting_file_count, 4u);
    EXPECT_EQ(meta.avgdl, 2.2f);
    EXPECT_EQ(index.posting_dir(), dir);
}

TEST_F(IndexReaderTest, FindsEveryOneOfManyTerms) {
    // 2,000 terms of mixed lengths and bytes, all pointing at one posting.
    std::mt19937 rng(7);
    std::uniform_int_distribution<int> length(1, 12), byte(0x21, 0xfe);
    std::set<std::string> terms;
    while (terms.size() < 2000) {
        std::string term(length(rng), ' ');
        for (char& c : term) c = static_cast<char>(byte(rng));
        terms.insert(term);
    }

    TestIndexBuilder builder(dir);
    addr_t end;
    auto blocks = builder.write_posting_file(0, {{{0, 1}}}, {1.0f}, &end);
    for (const std::string& term : terms) builder.add_term(term, TestIndexBuilder::term_meta(blocks, 1, 0, end, 1.0f));
    const IndexReader index(builder.finish({1}, 2));

    ASSERT_EQ(index.terms().size(), terms.size());
    for (const std::string& term : terms) {
        const TermRecord* record = index.find_term(term);
        ASSERT_NE(record, nullptr) << term;
        EXPECT_EQ(index.term_string(*record), term);
    }
    for (int i = 0; i < 2000; i++) {
        std::string probe(length(rng), ' ');
        for (char& c : probe) c = static_cast<char>(byte(rng));
        EXPECT_EQ(index.find_term(probe) != nullptr, terms.count(probe) == 1) << probe;
    }
}

TEST_F(IndexReaderTest, ReadTermDfMappingSortsByDescendingDfThenByteOrder) {
    const auto mapping = read_term_df_mapping(build_small_index());
    const std::vector<std::pair<std::string, count_t>> expected = {
        {"apple", 3}, {"banana", 2}, {"cherry", 1}, {ACCENTED, 1}
    };
    EXPECT_EQ(mapping, expected);
}

// --- Loading: every file is checked against its header and metadata.bin ---

TEST_F(IndexReaderTest, LoadFailsWithoutMetadata) {
    build_small_index();
    fs::remove(dir / file_names::METADATA_BIN);
    EXPECT_THROW(IndexReader(dir / file_names::METADATA_BIN), std::runtime_error);
}

TEST_F(IndexReaderTest, LoadFailsOnFormatTwoMetadataWithRebuildMessage) {
    const fs::path meta = build_small_index();
    patch<std::uint32_t>(meta, 4, 2);  // the version field
    try {
        IndexReader index(meta);
        FAIL() << "a format 2 index must not load";
    } catch (const std::runtime_error& e) {
        EXPECT_NE(std::string(e.what()).find("Rebuild the index"), std::string::npos) << e.what();
    }
}

TEST_F(IndexReaderTest, LoadFailsWhenADataFileIsMissing) {
    const fs::path meta = build_small_index();
    fs::remove(dir / file_names::BLOCK_ADDRS);
    try {
        IndexReader index(meta);
        FAIL() << "an index without block_addrs.bin must not load";
    } catch (const std::runtime_error& e) {
        EXPECT_NE(std::string(e.what()).find("missing"), std::string::npos) << e.what();
    }
}

TEST_F(IndexReaderTest, LoadFailsWhenAFileHasAnotherFilesMagic) {
    const fs::path meta = build_small_index();
    // Same element size and count, different file: only the magic tells them apart.
    fs::copy_file(dir / file_names::BLOCK_DOC_IDS, dir / file_names::BLOCK_ADDRS, fs::copy_options::overwrite_existing);
    EXPECT_THROW(IndexReader{meta}, std::runtime_error);
}

TEST_F(IndexReaderTest, LoadFailsOnADataFileOfAnotherVersion) {
    const fs::path meta = build_small_index();
    patch<std::uint32_t>(dir / file_names::TERM_INDEX, 4, index_format::VERSION - 1);
    EXPECT_THROW(IndexReader{meta}, std::runtime_error);
}

TEST_F(IndexReaderTest, LoadFailsOnAnElementSizeChange) {
    const fs::path meta = build_small_index();
    patch<std::uint32_t>(dir / file_names::DOC_LEN, 8, 4);  // as if doc_len_t had been widened
    EXPECT_THROW(IndexReader{meta}, std::runtime_error);
}

TEST_F(IndexReaderTest, LoadFailsOnATruncatedBlockFile) {
    const fs::path meta = build_small_index();
    auto bytes = read_bytes(dir / file_names::BLOCK_DOC_IDS);
    bytes.resize(bytes.size() - sizeof(doc_id_t));
    write_bytes(dir / file_names::BLOCK_DOC_IDS, bytes);
    EXPECT_THROW(IndexReader{meta}, std::runtime_error);
}

TEST_F(IndexReaderTest, LoadFailsOnAnExtraTermRecord) {
    const fs::path meta = build_small_index();
    auto bytes = read_bytes(dir / file_names::TERM_INDEX);
    bytes.resize(bytes.size() + sizeof(TermRecord), 0);
    write_bytes(dir / file_names::TERM_INDEX, bytes);
    EXPECT_THROW(IndexReader{meta}, std::runtime_error);
}

TEST_F(IndexReaderTest, LoadFailsOnATruncatedStringFile) {
    const fs::path meta = build_small_index();
    auto bytes = read_bytes(dir / file_names::TERM_STRINGS);
    bytes.pop_back();
    write_bytes(dir / file_names::TERM_STRINGS, bytes);
    EXPECT_THROW(IndexReader{meta}, std::runtime_error);
}

TEST_F(IndexReaderTest, LoadFailsWhenLengthsDisagreeWithN) {
    const fs::path meta = build_small_index();
    write_doc_len_file(dir / file_names::DOC_LEN, {2, 1, 3, 0, 1});  // N is 6
    EXPECT_THROW(IndexReader{meta}, std::runtime_error);
}

TEST_F(IndexReaderTest, LoadFailsWhenAPostingFileIsMissing) {
    // metadata.bin counts 6 posting files, but only 4 exist.
    EXPECT_THROW(IndexReader(build_small_index(/*extra_posting_files=*/2)), std::runtime_error);
}

TEST_F(IndexReaderTest, AnEmptyPostingFileLoadsButCannotBeRead) {
    // The merge can leave its last posting file empty; no term points into it.
    TestIndexBuilder builder(dir);
    addr_t end;
    auto blocks = builder.write_posting_file(0, {{{0, 1}}}, {1.0f}, &end);
    builder.add_term("only", TestIndexBuilder::term_meta(blocks, 1, 0, end, 1.0f));
    builder.write_raw_posting_file(1, {});
    const IndexReader index(builder.finish({1}, 2));

    EXPECT_NE(index.find_term("only"), nullptr);
    EXPECT_NO_THROW(index.posting_file(0));
    EXPECT_THROW(index.posting_file(1), std::runtime_error);
    EXPECT_THROW(index.posting_file(2), std::runtime_error);
}

// --- Records are checked when a lookup returns them ---

TEST_F(IndexReaderTest, LookupRejectsARecordPointingPastThePostingFiles) {
    const fs::path meta = build_small_index();
    patch<file_index_t>(dir / file_names::TERM_INDEX, record_field(0, offsetof(TermRecord, file_index)), 9);
    const IndexReader index(meta);
    EXPECT_THROW(index.find_term("apple"), std::runtime_error);
    EXPECT_NE(index.find_term("banana"), nullptr) << "other terms are unaffected";
}

TEST_F(IndexReaderTest, LookupRejectsPostingsPastTheEndOfTheFile) {
    const fs::path meta = build_small_index();
    patch<addr_t>(dir / file_names::TERM_INDEX, record_field(1, offsetof(TermRecord, end_addr)), 1000);
    const IndexReader index(meta);
    EXPECT_THROW(index.find_term("banana"), std::runtime_error);
}

TEST_F(IndexReaderTest, LookupRejectsATermWithoutBlocks) {
    const fs::path meta = build_small_index();
    // banana's blocks would start where cherry's do: an empty range.
    const TermRecord cherry = [&] {
        const IndexReader index(meta);
        return *index.find_term("cherry");
    }();
    patch<count_t>(dir / file_names::TERM_INDEX, record_field(1, offsetof(TermRecord, first_block)), cherry.first_block);
    const IndexReader index(meta);
    EXPECT_THROW(index.find_term("banana"), std::runtime_error);
}

TEST_F(IndexReaderTest, LookupRejectsAStringPastTheEndOfTheStringFile) {
    const fs::path meta = build_small_index();
    patch<addr_t>(dir / file_names::TERM_INDEX, record_field(3, offsetof(TermRecord, string_offset)), 1000);
    const IndexReader index(meta);
    // The binary search reads this record's string on the way, so any lookup
    // that reaches it fails rather than reading out of bounds.
    EXPECT_THROW(index.find_term(ACCENTED), std::runtime_error);
}
