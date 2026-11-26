#ifndef MERGE_INVERTED_BLOCKS_H
#define MERGE_INVERTED_BLOCKS_H

#include "startorch/lexical/build_params.h"
#include "startorch/lexical/index_format.h"
#include "startorch/lexical/index_types.h"

#include <filesystem>
#include <string>
#include <utility>
#include <vector>

/**
 * @brief Per-block BMW metadata.
 *
 * doc_id is this block's absolute start_doc_id - binary-searchable
 * directly, no reconstruction needed by callers. On disk, consecutive
 * blocks' start_doc_id are still delta+VBE encoded for space; the
 * delta<->absolute conversion happens at the serialization boundary
 * (write_block_meta_file encodes the delta, read_block_meta_file
 * reconstructs the absolute value), so every BlockMeta that ever exists in
 * memory - just-flushed or just-loaded - already holds an absolute doc_id.
 */
struct BlockMeta {
    doc_id_t doc_id;
    addr_t start_addr;
    score_t block_ub;

    BlockMeta(
        doc_id_t _doc_id,
        addr_t _start_addr,
        score_t _block_ub
    );
};

/**
 * @brief Per-term BMW metadata: the term-level upper bound plus the list
 * of this term's blocks.
 *
 * file_index lives here, not on BlockMeta: build_posting_list writes one
 * term's entire posting list in a single call, so every block it produces
 * for that term always lands in whichever posting_*.bin file was open at
 * the time - a term's blocks never span multiple files.
 *
 * end_addr is the exclusive end of this term's byte range in that file:
 * every (doc_id, freq) posting for this term lies in
 * [block_meta_list[0].start_addr, end_addr) - a strict half-open interval,
 * so end_addr itself is one past the last valid byte. Combined with the
 * first block's start_addr, this gives a hard, self-contained bound for
 * safe reads/seeks over this term's data without depending on adjacent
 * terms' placement.
 *
 * In memory, doc_count is 64-bit. block_meta.bin (index format 2) still
 * stores it, file_index and each term's block count as 32-bit values;
 * write_block_meta_file and read_block_meta_file convert explicitly, so the
 * file layout does not change with these types.
 */
struct TermMeta {
    score_t term_ub;
    addr_t end_addr;
    count_t doc_count;
    unsigned int file_index;
    std::vector<BlockMeta> block_meta_list;

    TermMeta();
};

/**
 * @brief Merge partial SPIMI blocks (construct_inverted_blocks output) into
 * a small, fixed number of final posting-data files plus one consolidated
 * BMW block-metadata file (out_dir / "block_meta.bin"), then metadata.
 *
 * Document lengths come in as arguments. build_index passes the lengths it
 * counted during the SPIMI pass; merge_inverted_blocks loads them from files.
 *
 * @param in_dir directory containing partial block_*.bin files
 * @param out_dir directory to write posting_*.bin, block_meta.bin and
 * metadata into
 * @param doc_len_list doc_id -> token count; its size is N
 * @param total_docs documents with at least one token
 * @param total_frequency tokens over all documents
 * @param params k1, b, block_size and split_size are used; validated here
 */
void merge_partial_blocks(
    const std::filesystem::path& in_dir,
    const std::filesystem::path& out_dir,
    const std::vector<unsigned int>& doc_len_list,
    const unsigned long long total_docs,
    const unsigned long long total_frequency,
    const BuildParams& params
);

/**
 * @brief merge_partial_blocks with document lengths loaded from
 * out_dir/doc_len_list.bin and out_dir/doc_len_meta.bin (construct_doc_len_list
 * output). For the standalone app and tests; the Python build uses build_index.
 */
void merge_inverted_blocks(
    const std::filesystem::path& in_dir,
    const std::filesystem::path& out_dir,
    const BuildParams& params = {}
);

// Positional form of the above, kept for existing callers. No defaults here:
// they live in BuildParams.
void merge_inverted_blocks(
    const std::filesystem::path& in_dir,
    const std::filesystem::path& out_dir,
    const float k1,
    const float b,
    const int block_size,
    const size_t split_size
);

std::vector<std::pair<std::string, TermMeta>> read_block_meta_file(
    const std::filesystem::path& in_path
);

/**
 * @brief Everything metadata.bin holds (index format 3).
 *
 * Binary layout, in the machine's byte order: magic "STMD", uint32 format
 * version, then k1, b, avgdl (float), block_size (int32), split_size, n_docs,
 * term_count, block_count, posting_file_count (uint64 each): 64 bytes.
 * Format 1 (before 2026-09-19) began with index paths; format 2 (before
 * lexical_opt's phase 3) stopped after split_size.
 *
 * The merge writes metadata.bin after every other index file, so its presence
 * marks a finished build.
 */
struct IndexMetadata {
    float k1 = 0.0f;
    float b = 0.0f;
    float avgdl = 0.0f;           // the engine must score with exactly the value the bounds were built with
    int block_size = 0;
    size_t split_size = 0;
    doc_id_t n_docs = 0;          // N for IDF: the largest doc id with a length entry, plus 1
    count_t term_count = 0;       // records in term_index.bin, not counting the sentinel
    count_t block_count = 0;      // elements in each of the three block files
    count_t posting_file_count = 0;
};

constexpr unsigned int METADATA_FORMAT_VERSION = index_format::VERSION;

/**
 * @brief Write index metadata in two forms: a plain-text key=value file at
 * out_path, for humans to read, never read back programmatically; and a
 * binary twin at out_path with its extension replaced by ".bin", the exact
 * encoding read_metadata parses.
 *
 * No paths are stored: every index file sits next to metadata.bin, which
 * load_index relies on.
 *
 * @param out_path path to write the human-readable metadata file to; the
 * binary file is written alongside it with the same stem and a .bin extension
 * @throws std::runtime_error if either file cannot be written completely
 */
void write_metadata(const std::filesystem::path& out_path, const IndexMetadata& meta);

/**
 * @brief Read back the binary metadata file written by write_metadata (the
 * .bin twin, not the human-readable .txt).
 *
 * @param in_path path to the .bin metadata file to read
 * @throws std::runtime_error on a missing or truncated file, or one in another
 * format (the message says to rebuild the index)
 */
IndexMetadata read_metadata(const std::filesystem::path& in_path);

/**
 * @brief Everything load_index reads to open an index: the metadata from
 * metadata.bin, plus every term's TermMeta from block_meta.bin.
 *
 * posting_dir is the folder holding metadata.bin, block_meta.bin,
 * doc_len_list.bin and posting_*.bin.
 */
struct IndexMeta : IndexMetadata {
    std::filesystem::path posting_dir;
    std::vector<std::pair<std::string, TermMeta>> terms;
};

/**
 * @brief The one way to open an index: read metadata.bin at meta_path, then
 * block_meta.bin next to it. Every reader of an index (QueryEngine,
 * read_term_df_mapping) goes through here.
 *
 * Index files are resolved relative to meta_path's own folder: the merge
 * writes metadata into the posting folder itself, and metadata.bin stores no
 * paths, so a moved or renamed index folder still loads.
 *
 * @param meta_path path to the index's metadata.bin
 */
IndexMeta load_index(const std::filesystem::path& meta_path);

/**
 * @brief Return every indexed term with its document frequency, sorted by
 * descending df.
 *
 * @param meta_path path to the index's metadata.bin
 */
std::vector<std::pair<std::string, count_t>> read_term_df_mapping(
    const std::filesystem::path& meta_path
);

#endif
