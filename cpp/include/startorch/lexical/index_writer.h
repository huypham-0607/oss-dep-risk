#ifndef INDEX_WRITER_H
#define INDEX_WRITER_H

#include "startorch/lexical/index_format.h"
#include "startorch/lexical/index_types.h"
#include "startorch/lexical/merge_inverted_blocks.h"
#include "startorch/utils/file_io.h"

#include <filesystem>
#include <string>
#include <vector>

// Each of the five term and block files gets its own buffer; 4 MiB keeps the
// five together small next to the merge's other buffers.
constexpr size_t INDEX_WRITE_BUFFER_SIZE = size_t(4) << 20;

/**
 * @brief Writes index format 3's term and block files, one finished term at a
 * time (docs/lexical_opt.md §3.6).
 *
 * The merge visits terms in ascending byte order, which is the order
 * term_index.bin needs, so each term is appended the moment it is merged:
 * there is no sort and no in-memory table of every term. add_term checks the
 * order, so a merge that ever produced terms out of order fails the build
 * instead of writing an index whose binary search misses terms.
 *
 * Writes term_strings.bin, term_index.bin, block_doc_ids.bin, block_addrs.bin
 * and block_ubs.bin. finish() writes the sentinel record and closes every
 * file; the counts it leaves in term_count() and block_count() go into
 * metadata.bin, which the caller writes after it.
 */
class IndexWriter {
public:
    explicit IndexWriter(const std::filesystem::path& out_dir, size_t buf_size = INDEX_WRITE_BUFFER_SIZE);

    IndexWriter(const IndexWriter&) = delete;
    IndexWriter& operator=(const IndexWriter&) = delete;

    /**
     * @brief Append one finished term: its bytes, its blocks, and its record.
     *
     * @throws std::runtime_error if term is not strictly greater than the
     * previous term in byte order, is empty or longer than term_len_t holds,
     * has no blocks, or names a posting file beyond file_index_t, or if
     * finish() has already been called
     */
    void add_term(const std::string& term, const TermMeta& meta);

    /**
     * @brief Write the sentinel record and close every file, throwing if any
     * final write fails. No term can be added afterwards.
     */
    void finish();

    count_t term_count() const { return terms; }
    count_t block_count() const { return blocks; }

private:
    BufferedWriter strings_file;
    BufferedWriter records_file;
    BufferedWriter block_doc_ids_file;
    BufferedWriter block_addrs_file;
    BufferedWriter block_ubs_file;

    std::string last_term;
    addr_t string_bytes = 0;
    count_t terms = 0;
    count_t blocks = 0;
    bool finished = false;
};

/**
 * @brief Write doc_len.bin: a FileHeader, then one doc_len_t per document id.
 *
 * @param path where to write it
 * @param doc_len_list doc_id -> token count, as the merge computed block upper
 * bounds with; ids with no tokens are 0. Its size is N.
 * @throws std::runtime_error if a length exceeds doc_len_t, rather than
 * clipping it (which would change scores), or a write fails
 */
void write_doc_len_file(const std::filesystem::path& path, const std::vector<unsigned int>& doc_len_list);

#endif
