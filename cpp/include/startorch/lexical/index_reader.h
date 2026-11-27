#ifndef INDEX_READER_H
#define INDEX_READER_H

#include "startorch/lexical/index_format.h"
#include "startorch/lexical/index_types.h"
#include "startorch/lexical/merge_inverted_blocks.h"
#include "startorch/utils/file_io.h"

#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

/**
 * @brief A read-only, memory-mapped view of an index in format 3
 * (docs/lexical_opt.md §3).
 *
 * Loading reads metadata.bin, then maps the six data files and every posting
 * file next to it. It checks each file's header (magic, version, element size)
 * and element count against metadata.bin, and the sentinel record against the
 * block and string counts. That is a fixed amount of work per file, not a scan
 * of the data, so an index of any size loads in milliseconds and stays on
 * disk: the kernel reads in only the pages that lookups and searches touch.
 *
 * Records are checked one at a time, when find_term returns one, so a corrupt
 * file fails with an error instead of a read out of bounds. Checking every
 * record is the verifier's job.
 *
 * Thread safety: immutable once constructed. Every method is const and only
 * reads mapped memory, so any number of threads may share one reader.
 */
class IndexReader {
public:
    /**
     * @throws std::runtime_error if metadata.bin is missing or not format 3, or
     * any data or posting file is missing, mislabelled, or the wrong size
     */
    explicit IndexReader(const std::filesystem::path& meta_path);

    IndexReader(const IndexReader&) = delete;
    IndexReader& operator=(const IndexReader&) = delete;

    const IndexMetadata& metadata() const { return meta; }
    const std::filesystem::path& posting_dir() const { return dir; }

    // Every term's record, in byte order, without the sentinel.
    std::span<const index_format::TermRecord> terms() const { return records.first(records.size() - 1); }

    /**
     * @brief The record of term, or nullptr if it is not in the index. Binary
     * search in byte order, the order the index was written in.
     *
     * @throws std::runtime_error if the record found is inconsistent with the
     * rest of the index (its block range, posting file or addresses)
     */
    const index_format::TermRecord* find_term(std::string_view term) const;

    // A record's term, as a view into term_strings.bin.
    std::string_view term_string(const index_format::TermRecord& record) const;

    // A term's blocks, one element per block in each of the three spans.
    std::span<const doc_id_t> block_doc_ids(const index_format::TermRecord& record) const;
    std::span<const addr_t> block_addrs(const index_format::TermRecord& record) const;
    std::span<const score_t> block_ubs(const index_format::TermRecord& record) const;

    // One length per document id; its size is N.
    std::span<const doc_len_t> doc_lens() const { return lengths; }

    /**
     * @throws std::runtime_error if index is not a posting file of this index,
     * or that file is empty (the merge can leave its last file empty)
     */
    const SafeFileMmap& posting_file(file_index_t index) const;

    /**
     * @brief Size of a posting file in bytes, 0 for an empty one.
     * @throws std::runtime_error if index is not a posting file of this index
     */
    addr_t posting_file_size(file_index_t index) const;

    // The whole arrays, unchecked, for verify_index, which checks every record
    // against them. Searches use the per-term accessors above.
    std::span<const char> term_bytes() const { return strings; }
    const index_format::TermRecord& sentinel() const { return records.back(); }
    std::span<const doc_id_t> every_block_doc_id() const { return all_block_doc_ids; }
    std::span<const addr_t> every_block_addr() const { return all_block_addrs; }
    std::span<const score_t> every_block_ub() const { return all_block_ubs; }

private:
    std::filesystem::path dir;
    IndexMetadata meta;

    SafeFileMmap strings_file;
    SafeFileMmap records_file;
    SafeFileMmap block_doc_ids_file;
    SafeFileMmap block_addrs_file;
    SafeFileMmap block_ubs_file;
    SafeFileMmap doc_len_file;

    std::span<const char> strings;
    std::span<const index_format::TermRecord> records;  // with the sentinel
    std::span<const doc_id_t> all_block_doc_ids;
    std::span<const addr_t> all_block_addrs;
    std::span<const score_t> all_block_ubs;
    std::span<const doc_len_t> lengths;

    // Empty slots for empty posting files.
    std::vector<std::optional<SafeFileMmap>> posting_files;

    // [first_block, end) of a record, checked against the block count.
    std::pair<count_t, count_t> block_range(const index_format::TermRecord& record) const;
    void check_record(const index_format::TermRecord& record) const;
};

/**
 * @brief Return every indexed term with its document frequency, sorted by
 * descending df. Builds synthetic query sets for the benchmarks.
 *
 * @param meta_path path to the index's metadata.bin
 */
std::vector<std::pair<std::string, count_t>> read_term_df_mapping(const std::filesystem::path& meta_path);

#endif
