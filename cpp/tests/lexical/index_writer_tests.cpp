#include "startorch/lexical/file_names.h"
#include "startorch/lexical/index_format.h"
#include "startorch/lexical/index_writer.h"
#include "startorch/lexical/merge_inverted_blocks.h"

#include <cstring>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <iterator>
#include <limits>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {
    fs::path make_temp_dir() {
        std::random_device rd;
        for (int i = 0; i < 100; ++i) {
            fs::path dir = fs::temp_directory_path() / ("startorch_index_writer_" + std::to_string(rd()));
            if (fs::create_directory(dir)) return dir;
        }
        throw std::runtime_error("Could not create a temporary directory.");
    }

    std::vector<unsigned char> read_bytes(const fs::path& path) {
        std::ifstream in(path, std::ios::binary);
        return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    }

    index_format::FileHeader header_of(const std::vector<unsigned char>& bytes) {
        index_format::FileHeader header;
        std::memcpy(&header, bytes.data(), sizeof(header));
        return header;
    }

    // The elements after a file's 16-byte header, as a T array.
    template <typename T>
    std::vector<T> body_of(const std::vector<unsigned char>& bytes) {
        const size_t n = (bytes.size() - sizeof(index_format::FileHeader)) / sizeof(T);
        std::vector<T> values(n);
        std::memcpy(values.data(), bytes.data() + sizeof(index_format::FileHeader), n * sizeof(T));
        return values;
    }

    void expect_header(const std::vector<unsigned char>& bytes, const char (&magic)[4], std::uint32_t element_size) {
        ASSERT_GE(bytes.size(), sizeof(index_format::FileHeader));
        const index_format::FileHeader header = header_of(bytes);
        EXPECT_EQ(std::memcmp(header.magic, magic, 4), 0);
        EXPECT_EQ(header.version, index_format::VERSION);
        EXPECT_EQ(header.element_size, element_size);
        EXPECT_EQ(header.reserved, 0u);
        EXPECT_EQ((bytes.size() - sizeof(index_format::FileHeader)) % element_size, 0u);
    }

    TermMeta term_meta(std::vector<BlockMeta> blocks, count_t doc_count, unsigned int file_index, addr_t end_addr, score_t term_ub) {
        TermMeta meta;
        meta.block_meta_list = std::move(blocks);
        meta.doc_count = doc_count;
        meta.file_index = file_index;
        meta.end_addr = end_addr;
        meta.term_ub = term_ub;
        return meta;
    }
}

class IndexWriterTest : public testing::Test {
protected:
    void SetUp() override { dir = make_temp_dir(); }
    void TearDown() override { fs::remove_all(dir); }
    fs::path dir;
};

TEST_F(IndexWriterTest, WritesHeadersStringsRecordsBlocksAndTheSentinel) {
    {
        IndexWriter writer(dir);
        writer.add_term("aaa", term_meta({{0, 0, 0.5f}, {5, 40, 0.9f}}, 7, 0, 60, 0.9f));
        writer.add_term("bb", term_meta({{2, 60, 0.3f}}, 1, 0, 70, 0.3f));
        writer.add_term("cccc", term_meta({{1, 0, 1.5f}, {4, 10, 1.25f}, {9, 20, 1.0f}}, 9, 1, 30, 1.5f));
        EXPECT_EQ(writer.term_count(), 3u);
        EXPECT_EQ(writer.block_count(), 6u);
        writer.finish();
    }

    const auto strings = read_bytes(dir / file_names::TERM_STRINGS);
    expect_header(strings, index_format::TERM_STRINGS_MAGIC, 1);
    const auto chars = body_of<char>(strings);
    EXPECT_EQ(std::string(chars.begin(), chars.end()), "aaabbcccc");

    const auto records_file = read_bytes(dir / file_names::TERM_INDEX);
    expect_header(records_file, index_format::TERM_INDEX_MAGIC, 40);
    const auto records = body_of<index_format::TermRecord>(records_file);
    ASSERT_EQ(records.size(), 4u) << "three terms and the sentinel";

    EXPECT_EQ(records[0].string_offset, 0u);
    EXPECT_EQ(records[0].string_length, 3u);
    EXPECT_EQ(records[0].first_block, 0u);
    EXPECT_EQ(records[0].doc_count, 7u);
    EXPECT_EQ(records[0].end_addr, 60u);
    EXPECT_EQ(records[0].file_index, 0u);
    EXPECT_EQ(records[0].term_ub, 0.9f);

    EXPECT_EQ(records[1].string_offset, 3u);
    EXPECT_EQ(records[1].string_length, 2u);
    EXPECT_EQ(records[1].first_block, 2u);

    EXPECT_EQ(records[2].string_offset, 5u);
    EXPECT_EQ(records[2].string_length, 4u);
    EXPECT_EQ(records[2].first_block, 3u);
    EXPECT_EQ(records[2].doc_count, 9u);
    EXPECT_EQ(records[2].file_index, 1u);
    EXPECT_EQ(records[2].term_ub, 1.5f);

    // The sentinel closes the last term's ranges.
    EXPECT_EQ(records[3].string_offset, 9u);
    EXPECT_EQ(records[3].first_block, 6u);
    EXPECT_EQ(records[3].string_length, 0u);
    EXPECT_EQ(records[3].doc_count, 0u);

    const auto doc_ids_file = read_bytes(dir / file_names::BLOCK_DOC_IDS);
    expect_header(doc_ids_file, index_format::BLOCK_DOC_IDS_MAGIC, 8);
    EXPECT_EQ(body_of<doc_id_t>(doc_ids_file), (std::vector<doc_id_t>{0, 5, 2, 1, 4, 9}));

    const auto addrs_file = read_bytes(dir / file_names::BLOCK_ADDRS);
    expect_header(addrs_file, index_format::BLOCK_ADDRS_MAGIC, 8);
    EXPECT_EQ(body_of<addr_t>(addrs_file), (std::vector<addr_t>{0, 40, 60, 0, 10, 20}));

    const auto ubs_file = read_bytes(dir / file_names::BLOCK_UBS);
    expect_header(ubs_file, index_format::BLOCK_UBS_MAGIC, 4);
    EXPECT_EQ(body_of<score_t>(ubs_file), (std::vector<score_t>{0.5f, 0.9f, 0.3f, 1.5f, 1.25f, 1.0f}));
}

TEST_F(IndexWriterTest, EmptyIndexHasOnlyTheSentinel) {
    {
        IndexWriter writer(dir);
        writer.finish();
        EXPECT_EQ(writer.term_count(), 0u);
        EXPECT_EQ(writer.block_count(), 0u);
    }
    const auto records = body_of<index_format::TermRecord>(read_bytes(dir / file_names::TERM_INDEX));
    ASSERT_EQ(records.size(), 1u);
    EXPECT_EQ(records[0].string_offset, 0u);
    EXPECT_EQ(records[0].first_block, 0u);
    EXPECT_EQ(read_bytes(dir / file_names::TERM_STRINGS).size(), sizeof(index_format::FileHeader));
    EXPECT_EQ(read_bytes(dir / file_names::BLOCK_DOC_IDS).size(), sizeof(index_format::FileHeader));
}

TEST_F(IndexWriterTest, RejectsTermsThatAreNotStrictlyIncreasing) {
    IndexWriter writer(dir);
    writer.add_term("bbb", term_meta({{0, 0, 1.0f}}, 1, 0, 5, 1.0f));
    EXPECT_THROW(writer.add_term("aaa", term_meta({{0, 0, 1.0f}}, 1, 0, 5, 1.0f)), std::runtime_error);
    EXPECT_THROW(writer.add_term("bbb", term_meta({{0, 0, 1.0f}}, 1, 0, 5, 1.0f)), std::runtime_error);
    EXPECT_EQ(writer.term_count(), 1u) << "a rejected term writes nothing";
}

TEST_F(IndexWriterTest, OrdersBytesAsUnsignedSoNonAsciiTermsComeLast) {
    // UTF-8 lead bytes are 0xC0 and above. As signed chars they would sort
    // before 'a'; as unsigned bytes, the order the merge uses, they sort after.
    IndexWriter writer(dir);
    writer.add_term("zeta", term_meta({{0, 0, 1.0f}}, 1, 0, 5, 1.0f));
    EXPECT_NO_THROW(writer.add_term("\xc3\xa9t\xc3\xa9", term_meta({{0, 5, 1.0f}}, 1, 0, 10, 1.0f)));
}

TEST_F(IndexWriterTest, RejectsATermWithoutBlocks) {
    IndexWriter writer(dir);
    EXPECT_THROW(writer.add_term("aaa", term_meta({}, 0, 0, 0, 0.0f)), std::runtime_error);
}

TEST_F(IndexWriterTest, RejectsAnEmptyOrTooLongTerm) {
    IndexWriter writer(dir);
    EXPECT_THROW(writer.add_term("", term_meta({{0, 0, 1.0f}}, 1, 0, 5, 1.0f)), std::runtime_error);
    const std::string too_long(size_t(std::numeric_limits<term_len_t>::max()) + 1, 'a');
    EXPECT_THROW(writer.add_term(too_long, term_meta({{0, 0, 1.0f}}, 1, 0, 5, 1.0f)), std::runtime_error);
}

TEST_F(IndexWriterTest, RejectsAPostingFileBeyondFileIndexT) {
    IndexWriter writer(dir);
    const unsigned int too_far = std::numeric_limits<file_index_t>::max() + 1u;
    EXPECT_THROW(writer.add_term("aaa", term_meta({{0, 0, 1.0f}}, 1, too_far, 5, 1.0f)), std::runtime_error);
}

TEST_F(IndexWriterTest, RejectsATermAfterFinish) {
    IndexWriter writer(dir);
    writer.finish();
    EXPECT_THROW(writer.add_term("aaa", term_meta({{0, 0, 1.0f}}, 1, 0, 5, 1.0f)), std::runtime_error);
}

TEST_F(IndexWriterTest, DocLenFileHoldsOneLengthPerDocIdWithZerosForGaps) {
    write_doc_len_file(dir / file_names::DOC_LEN, {3, 0, 0, 65535, 7});
    const auto bytes = read_bytes(dir / file_names::DOC_LEN);
    expect_header(bytes, index_format::DOC_LEN_MAGIC, 2);
    EXPECT_EQ(body_of<doc_len_t>(bytes), (std::vector<doc_len_t>{3, 0, 0, 65535, 7}));
}

TEST_F(IndexWriterTest, DocLenFileRejectsALengthBeyondDocLenT) {
    // Clipping would silently change scores, so the build must fail instead.
    EXPECT_THROW(write_doc_len_file(dir / file_names::DOC_LEN, {3, 65536}), std::runtime_error);
}

TEST_F(IndexWriterTest, EmptyDocLenFileIsJustTheHeader) {
    write_doc_len_file(dir / file_names::DOC_LEN, {});
    EXPECT_EQ(read_bytes(dir / file_names::DOC_LEN).size(), sizeof(index_format::FileHeader));
}
