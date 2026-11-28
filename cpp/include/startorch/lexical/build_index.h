#ifndef BUILD_INDEX_H
#define BUILD_INDEX_H

#include "startorch/lexical/build_params.h"

#include <filesystem>

/**
 * @brief Build a complete index from a token stream, reading the stream once.
 *
 * 1. SPIMI writes partial blocks into partial_dir and counts every token
 *    toward its document's length during the same pass.
 * 2. The partial blocks are merged into out_dir with those lengths, which
 *    writes the posting files, the index format 3 term and block files and
 *    doc_len.bin, then metadata.bin last (merge_partial_blocks).
 *
 * Before anything is written, an earlier build's files are removed:
 * - in out_dir, metadata.bin and metadata.txt first, then the six data files
 *   and every posting_*.bin. Until the new metadata.bin is written last, the
 *   folder does not load, so an interrupted build is refused, never mistaken
 *   for a finished one; and a build with fewer posting files leaves none
 *   behind. Files the build does not write are left alone.
 * - in partial_dir, every block_*.bin, which the merge would otherwise read.
 *
 * SPIMI reads only token_*.bin from token_dir, and the merge only block_*.bin
 * from partial_dir, so other files in those folders are never read.
 *
 * @throws std::runtime_error, before deleting anything, if token_dir holds no
 * token_*.bin, or partial_dir and out_dir are the same folder
 *
 * @param token_dir directory of token_*.bin files, in any document order
 * @param partial_dir scratch directory for SPIMI partial blocks (created)
 * @param out_dir index directory (created)
 * @param params validated before anything is read
 */
void build_index(
    const std::filesystem::path& token_dir,
    const std::filesystem::path& partial_dir,
    const std::filesystem::path& out_dir,
    const BuildParams& params = {}
);

#endif
