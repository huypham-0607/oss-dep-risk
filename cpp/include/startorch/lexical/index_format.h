#ifndef INDEX_FORMAT_H
#define INDEX_FORMAT_H

#include "startorch/lexical/index_types.h"

#include <cstddef>
#include <cstdint>
#include <type_traits>

/**
 * @brief The layout of index format 3's data files (docs/lexical_opt.md §3.2).
 *
 * Six data files sit next to metadata.bin. Each starts with a 16-byte
 * FileHeader, then a flat array of one element type:
 *
 *   term_strings.bin   char          every term's bytes, concatenated, in sorted order
 *   term_index.bin     TermRecord    one per term, same order, plus one sentinel
 *   block_doc_ids.bin  doc_id_t      each block's first doc id, grouped by term
 *   block_addrs.bin    addr_t        each block's start address, same order
 *   block_ubs.bin      score_t       each block's upper bound, same order
 *   doc_len.bin        doc_len_t     one length per document id, 0 if it has no tokens
 *
 * The element counts are in metadata.bin, which is written last. Terms are in
 * ascending byte order: std::string's comparison, which compares characters
 * as unsigned values, the order the merge produces them in.
 *
 * All values are in the machine's byte order; both machines that build and
 * serve indexes are little-endian x86-64.
 */
namespace index_format {
    // The version of every file in an index: metadata.bin and the six data
    // files. Any layout change bumps it, and the engine rejects other values.
    inline constexpr std::uint32_t VERSION = 3;

    // 16 bytes, so every array that follows starts 8-byte aligned and can be
    // read in place from a memory mapping.
    struct FileHeader {
        char magic[4];
        std::uint32_t version;
        std::uint32_t element_size;  // bytes per element; catches a type change without a rebuild
        std::uint32_t reserved;      // 0
    };
    static_assert(sizeof(FileHeader) == 16 && std::is_trivially_copyable_v<FileHeader>);

    // One term. Its block count is the next record's first_block minus its
    // own, so term_index.bin ends with a sentinel record whose string_offset
    // is the total string bytes and whose first_block is the total blocks.
    struct TermRecord {
        addr_t string_offset;       // into term_strings.bin
        addr_t end_addr;            // one past the term's last posting byte, in its posting file
        count_t doc_count;          // the term's document frequency
        count_t first_block;        // index into the three block files
        score_t term_ub;            // max of the term's block upper bounds
        term_len_t string_length;   // bytes, in term_strings.bin
        file_index_t file_index;    // which posting_NNNN.bin holds the postings
    };
    static_assert(sizeof(TermRecord) == 40 && alignof(TermRecord) == 8);
    static_assert(std::is_trivially_copyable_v<TermRecord> && std::is_standard_layout_v<TermRecord>);
    static_assert(offsetof(TermRecord, term_ub) == 32 && offsetof(TermRecord, file_index) == 38);

    inline constexpr char TERM_STRINGS_MAGIC[4]  = {'S', 'T', 'T', 'S'};
    inline constexpr char TERM_INDEX_MAGIC[4]    = {'S', 'T', 'T', 'I'};
    inline constexpr char BLOCK_DOC_IDS_MAGIC[4] = {'S', 'T', 'B', 'D'};
    inline constexpr char BLOCK_ADDRS_MAGIC[4]   = {'S', 'T', 'B', 'A'};
    inline constexpr char BLOCK_UBS_MAGIC[4]     = {'S', 'T', 'B', 'U'};
    inline constexpr char DOC_LEN_MAGIC[4]       = {'S', 'T', 'D', 'L'};
}

#endif
