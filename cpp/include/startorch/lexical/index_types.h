#ifndef INDEX_TYPES_H
#define INDEX_TYPES_H

#include <cstdint>

/**
 * @brief The one home of every width the lexical index stores or counts.
 *
 * The engine and the on-disk index format both use these names, so the
 * engine's types cannot drift from the file's (docs/lexical_opt.md §3.1).
 * Widening one is a one-line change here, plus an index format version bump.
 *
 * Ids, counts and addresses are 64-bit. The four narrow types are not ids,
 * counts or addresses: a document's length, a term's length in bytes, a
 * posting file's index, and BM25 upper bounds, which must stay bit-identical.
 */
using doc_id_t     = std::uint64_t;  // document ids, and N (the IDF document count)
using count_t      = std::uint64_t;  // document counts, block counts and block indexes
using addr_t       = std::uint64_t;  // byte offsets into posting and string files
using doc_len_t    = std::uint16_t;  // tokens in one document
using term_len_t   = std::uint16_t;  // bytes in one term
using file_index_t = std::uint16_t;  // which posting file
using score_t      = float;          // term and block upper bounds

static_assert(sizeof(doc_id_t) == 8 && sizeof(count_t) == 8 && sizeof(addr_t) == 8);
static_assert(sizeof(score_t) == 4);

#endif
