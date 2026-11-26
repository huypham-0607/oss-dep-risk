#ifndef TEST_INDEX_BUILDER_H
#define TEST_INDEX_BUILDER_H

// Builds a small index format 3 folder by hand, for tests that need exact
// control over terms, blocks and postings: posting files are written directly,
// terms may be added in any order (they are written in byte order), then
// finish() writes the term and block files, doc_len.bin and metadata.bin, as
// the merge would.

#include "startorch/lexical/file_names.h"
#include "startorch/lexical/index_types.h"
#include "startorch/lexical/index_writer.h"
#include "startorch/lexical/merge_inverted_blocks.h"
#include "startorch/utils/file_io.h"
#include "startorch/utils/vbe.h"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <map>
#include <string>
#include <utility>
#include <vector>

class TestIndexBuilder {
public:
    explicit TestIndexBuilder(std::filesystem::path _dir) : dir(std::move(_dir)) {}

    // Writes posting_NNNN.bin for file_index: blocks of (doc_id, freq), each
    // block's doc ids delta-encoded from 0, as the merge writes them. Returns
    // each block's metadata (first doc id, start address, block_ubs[i]), and
    // sets end_addr to the file's size.
    std::vector<BlockMeta> write_posting_file(
        const unsigned int file_index,
        const std::vector<std::vector<std::pair<unsigned long long, unsigned int>>>& blocks,
        const std::vector<float>& block_ubs,
        addr_t* end_addr = nullptr
    ) {
        SafeFile out(dir / file_names::posting_file_name(file_index), "wb");
        std::vector<BlockMeta> block_metas;
        for (size_t bi = 0; bi < blocks.size(); bi++) {
            const addr_t start_addr = static_cast<addr_t>(std::ftell(out.get()));
            unsigned long long last = 0;
            unsigned char buf[BUFFER_LIMIT];
            for (auto [doc_id, freq] : blocks[bi]) {
                int len = vbe_encode(doc_id - last, buf);
                std::fwrite(buf, sizeof(unsigned char), len, out.get());
                std::fwrite(&freq, sizeof(freq), 1, out.get());
                last = doc_id;
            }
            block_metas.push_back(BlockMeta(blocks[bi][0].first, start_addr, block_ubs[bi]));
        }
        if (end_addr) *end_addr = static_cast<addr_t>(std::ftell(out.get()));
        posting_file_count = std::max<count_t>(posting_file_count, count_t(file_index) + 1);
        return block_metas;
    }

    // Writes raw bytes as posting_NNNN.bin, for tests of corrupt postings.
    void write_raw_posting_file(const unsigned int file_index, const std::vector<unsigned char>& bytes) {
        SafeFile out(dir / file_names::posting_file_name(file_index), "wb");
        if (!bytes.empty()) std::fwrite(bytes.data(), 1, bytes.size(), out.get());
        posting_file_count = std::max<count_t>(posting_file_count, count_t(file_index) + 1);
    }

    void add_term(const std::string& term, TermMeta meta) {
        terms[term] = std::move(meta);
    }

    static TermMeta term_meta(
        std::vector<BlockMeta> blocks, count_t doc_count, unsigned int file_index, addr_t end_addr, score_t term_ub
    ) {
        TermMeta tm;
        tm.block_meta_list = std::move(blocks);
        tm.doc_count = doc_count;
        tm.file_index = file_index;
        tm.end_addr = end_addr;
        tm.term_ub = term_ub;
        return tm;
    }

    // Writes the term and block files, doc_len.bin and metadata.bin (last).
    // Returns the path of metadata.bin. posting_file_count can be raised past
    // the files written, to test a missing posting file.
    std::filesystem::path finish(
        const std::vector<unsigned int>& doc_lens,
        const int block_size,
        const float k1 = 1.2f,
        const float b = 0.75f,
        const float avgdl = 1.0f
    ) {
        IndexWriter writer(dir);
        for (const auto& [term, meta] : terms) writer.add_term(term, meta);  // std::map: byte order
        writer.finish();
        write_doc_len_file(dir / file_names::DOC_LEN, doc_lens);

        IndexMetadata meta;
        meta.k1 = k1;
        meta.b = b;
        meta.avgdl = avgdl;
        meta.block_size = block_size;
        meta.split_size = size_t(1) << 30;
        meta.n_docs = doc_lens.size();
        meta.term_count = writer.term_count();
        meta.block_count = writer.block_count();
        meta.posting_file_count = posting_file_count;
        write_metadata(dir / file_names::METADATA_TXT, meta);
        return dir / file_names::METADATA_BIN;
    }

    count_t posting_file_count = 0;

private:
    std::filesystem::path dir;
    std::map<std::string, TermMeta> terms;
};

#endif
