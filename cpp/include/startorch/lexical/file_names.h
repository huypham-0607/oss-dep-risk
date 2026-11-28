#ifndef FILE_NAMES_H
#define FILE_NAMES_H

#include <format>
#include <string>

/**
 * @brief Fixed on-disk filenames and naming patterns shared by the retrieval
 * pipeline's writers and readers (SPIMI construction, merge, query engine),
 * centralized here so the naming convention only needs to change in one
 * place instead of drifting independently across files.
 */
namespace file_names {
    inline constexpr const char* METADATA_TXT = "metadata.txt";
    inline constexpr const char* METADATA_BIN = "metadata.bin";
    inline constexpr const char* METADATA_BIN_EXTENSION = ".bin";

    // Index format 3 data files (docs/lexical_opt.md §3.2). Each starts with
    // an index_format::FileHeader; their element counts are in metadata.bin.
    inline constexpr const char* TERM_STRINGS = "term_strings.bin";
    inline constexpr const char* TERM_INDEX = "term_index.bin";
    inline constexpr const char* BLOCK_DOC_IDS = "block_doc_ids.bin";
    inline constexpr const char* BLOCK_ADDRS = "block_addrs.bin";
    inline constexpr const char* BLOCK_UBS = "block_ubs.bin";
    inline constexpr const char* DOC_LEN = "doc_len.bin";

    // Extension of token, partial block and posting files.
    inline constexpr const char* PARTIAL_BLOCK_EXT = ".bin";

    // Prefixes each stage globs its input by. Each stage reads exactly the
    // files its predecessor writes, and the build deletes exactly those, so a
    // stray .bin file in a folder is never read as input.
    inline constexpr const char* TOKEN_FILE_PREFIX = "token_";      // the tokenizer's token_NNNN.bin
    inline constexpr const char* PARTIAL_BLOCK_PREFIX = "block_";   // SPIMI's block_NNNN.bin
    inline constexpr const char* POSTING_FILE_PREFIX = "posting_";  // the merge's posting_NNNN.bin

    // posting_XXXX.bin - one of the merge's final posting-data output files
    // (merge_partial_blocks), split by split_size.
    inline std::string posting_file_name(unsigned int file_index) {
        return std::format("posting_{:04}.bin", file_index);
    }

    // block_XXXX.bin - one partial index produced by a single SPIMI
    // construction pass (construct_inverted_blocks).
    inline std::string partial_block_file_name(unsigned int block_index) {
        return std::format("block_{:04}.bin", block_index);
    }
}

#endif
