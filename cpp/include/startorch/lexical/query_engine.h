#ifndef QUERY_ENGINE_H
#define QUERY_ENGINE_H

#include "startorch/lexical/index_format.h"
#include "startorch/lexical/index_reader.h"
#include "startorch/lexical/index_types.h"
#include "startorch/utils/file_io.h"
#include "startorch/utils/logger.h"

#include <chrono>
#include <format>
#include <functional>
#include <limits>
#include <queue>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

inline constexpr doc_id_t MAX_DOC_ID = std::numeric_limits<doc_id_t>::max();

// A cursor over one term's posting list. All of its state is its own; the
// index it reads (the term's block arrays, its posting file) is only ever read
// through spans and const pointers into an IndexReader's mappings, so any
// number of cursors may share one index across threads. The reader must
// outlive the cursor.
class PostingPointer {
public:
    /**
     * @param index the index the term belongs to
     * @param record the term's record, from index.find_term
     * @param _block_size the index's block size: every block but the last
     * holds exactly this many postings
     * @throws std::runtime_error if the term's document count does not fit its
     * block count at this block size
     */
    PostingPointer(
        const IndexReader& index,
        const index_format::TermRecord& record,
        const int _block_size
    );

    int get_cur_block_size(const count_t block_id) const;
    count_t get_doc_count() const;
    doc_id_t get_doc_id() const;
    count_t get_shallow_block_id() const;
    count_t get_block_count() const;
    doc_id_t get_next_block_doc_id() const;
    score_t get_term_upper_bound() const;
    score_t get_block_upper_bound() const;
    unsigned int get_frequency() const;

    void next_shallow(const doc_id_t target_doc_id);
    void next_shallow_deep(const doc_id_t target_doc_id);
    void next(const doc_id_t target_doc_id);

private:
    std::string_view term;
    std::span<const doc_id_t> block_doc_ids;
    std::span<const addr_t> block_addrs;
    std::span<const score_t> block_ubs;
    count_t doc_count;
    addr_t end_addr;
    score_t term_ub;
    const SafeFileMmap* posting_file;
    int block_size;
    count_t cur_block_id;
    count_t deep_block_id;
    addr_t cur_addr;
    doc_id_t doc_id;
    int doc_pos;

    size_t read_posting_entry(unsigned long long &delta, unsigned int &freq) const;
    count_t find_block(const doc_id_t target_doc_id) const;
};

void sort_posting(std::vector<PostingPointer>& postings);

int find_pivot(std::vector<PostingPointer>& postings, const float theta);

bool check_block_max(std::vector<PostingPointer>& postings, const int pivot, const float theta);

/**
 * @brief Full BM25 score of the pivot's document, summed over the tied run of
 * cursors on it. N is doc_lens.size().
 *
 * @throws std::runtime_error if the run is not tied, or the document has no
 * length entry (a corrupt posting)
 */
float evaluate_prefix(
    std::vector<PostingPointer>& postings,
    const int pivot,
    std::span<const doc_len_t> doc_lens,
    const float avgdl,
    const float k1,
    const float b
);

void advance_prefix(
    std::vector<PostingPointer>& postings,
    const int pivot,
    const doc_id_t target_doc_id
);

/**
 * @brief Advance one cursor to target_doc_id: among the sorted prefix whose
 * doc id satisfies cmp(doc_id, pivot doc), the one with the smallest df
 * (highest IDF). The only difference between call sites is cmp:
 * std::less<>{} considers cursors strictly before the pivot doc,
 * std::less_equal<>{} also includes the pivot doc's tied run.
 */
template <typename Compare>
void advance_one(
    std::vector<PostingPointer>& postings,
    const int pivot,
    const count_t N,
    const doc_id_t target_doc_id,
    Compare cmp
) {
    doc_id_t doc = postings[pivot].get_doc_id();

    // Every df is at most N, so N + 1 starts above all of them. 64-bit: a
    // 32-bit min_df would wrap to 0 at N = 2^32 - 1 and match nothing.
    count_t min_df = N + 1;
    int advance_id = -1;

    int idx = 0;
    while (idx < static_cast<int>(postings.size()) && cmp(postings[idx].get_doc_id(), doc)) {

        const count_t df = postings[idx].get_doc_count();
        if (df < min_df) {
            min_df = df;
            advance_id = idx;
        }

        ++idx;
    }
    if (advance_id == -1) {
        throw std::runtime_error(std::format(
            "Unable to find advancing index for pivot doc_id {}.",
            doc
        ));
    }
    postings[advance_id].next(target_doc_id);
}

doc_id_t get_new_candidate(
    std::vector<PostingPointer>& postings,
    const int pivot
);

// Best-first (score, doc_id) pairs.
using QueryResult = std::vector<std::pair<float, doc_id_t>>;
using QueryElapsed = std::chrono::duration<double, std::milli>;

/**
 * @brief An opened index that answers many queries.
 *
 * The constructor opens the index once through an IndexReader: it reads
 * metadata.bin and maps every index file, which takes milliseconds and keeps
 * the data on disk until searches touch it. Callers keep one engine and call
 * query()/query_exhaustive() repeatedly; each call returns its results and the
 * time spent searching.
 *
 * Thread safety: once constructed, the engine is immutable. query() and
 * query_exhaustive() are const and build all per-query state (cursors, the
 * top-k heap) locally, so any number of threads may call them on one engine at
 * the same time. The const qualifiers make the compiler reject any write to
 * shared state on that path; QueryEngineConcurrencyTest checks it under TSan.
 */
class QueryEngine {
public:
    explicit QueryEngine(const fs::path& meta_path);

    // Block-Max WAND top-k.
    std::pair<QueryResult, QueryElapsed> query(
        const std::vector<std::string>& raw_terms,
        const int k
    ) const;

    // Scores every candidate with no pruning. Ground truth for query(): the
    // results must match exactly, only the time differs.
    std::pair<QueryResult, QueryElapsed> query_exhaustive(
        const std::vector<std::string>& raw_terms,
        const int k
    ) const;

private:
    using TopK = std::priority_queue<
        std::pair<float, doc_id_t>,
        std::vector<std::pair<float, doc_id_t>>,
        std::greater<std::pair<float, doc_id_t>>
    >;

    QueryResult search(const std::vector<std::string>& raw_terms, const int k) const;
    QueryResult search_exhaustive(const std::vector<std::string>& raw_terms, const int k) const;

    std::vector<PostingPointer> open_postings(const std::vector<std::string>& raw_terms) const;
    static TopK make_top_k(const int k);
    static QueryResult drain_top_k(TopK& top_k);

    Logger logger;
    IndexReader index;
    float k1, b, avgdl;
    int block_size;
};

#endif
