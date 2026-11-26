/**
 * @file query_engine.cpp
 *
 * @brief Query engine for Lexical retrieval
 *
 */

#include "startorch/lexical/query_engine.h"
#include "startorch/lexical/bm25.h"
#include "startorch/lexical/file_names.h"
#include "startorch/utils/file_io.h"
#include "startorch/utils/vbe.h"
#include "startorch/utils/logger.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <format>
#include <functional>
#include <queue>
#include <string>
#include <vector>

namespace fs = std::filesystem;


PostingPointer::PostingPointer(
    const IndexReader& index,
    const index_format::TermRecord& record,
    const int _block_size
) :
    term(index.term_string(record)),
    block_doc_ids(index.block_doc_ids(record)),
    block_addrs(index.block_addrs(record)),
    block_ubs(index.block_ubs(record)),
    doc_count(record.doc_count),
    end_addr(record.end_addr),
    term_ub(record.term_ub),
    posting_file(&index.posting_file(record.file_index)),
    block_size(_block_size),
    cur_block_id(0),
    deep_block_id(0),
    cur_addr(block_addrs[0]),
    doc_id(block_doc_ids[0]),
    doc_pos(0)
{
    // Every block but the last holds exactly block_size postings, and the last
    // holds 1 to block_size. get_cur_block_size relies on it to know where a
    // block ends, so a record that breaks it would read past its block.
    const count_t blocks = block_doc_ids.size();
    if (block_size <= 0
        || doc_count <= (blocks - 1) * static_cast<count_t>(block_size)
        || doc_count > blocks * static_cast<count_t>(block_size)) {
        throw std::runtime_error(std::format(
            "Term {} has {} documents in {} blocks, which does not fit a block size of {}.",
            term, doc_count, blocks, block_size
        ));
    }
}

int PostingPointer::get_cur_block_size(const count_t block_id) const {
    // A term has at least one block, so size() - 1 cannot wrap. Only the last
    // block can be partial, and it holds at most block_size postings.
    if (block_id == block_doc_ids.size() - 1) {
        return static_cast<int>(doc_count - static_cast<count_t>(block_size) * block_id);
    }
    return block_size;
}

count_t PostingPointer::get_doc_count() const {
    return doc_count;
}

doc_id_t PostingPointer::get_doc_id() const {
    return doc_id;
}

count_t PostingPointer::get_shallow_block_id() const {
    return cur_block_id;
}

count_t PostingPointer::get_block_count() const {
    return block_doc_ids.size();
}

doc_id_t PostingPointer::get_next_block_doc_id() const {
    if (cur_block_id + 1 >= block_doc_ids.size()) {
        return MAX_DOC_ID;
    }
    else {
        return block_doc_ids[cur_block_id + 1];
    }
}

score_t PostingPointer::get_term_upper_bound() const {
    return term_ub;
}

score_t PostingPointer::get_block_upper_bound() const {
    if (cur_block_id >= block_ubs.size()) {
        throw std::runtime_error(std::format(
            "Unable to get block upper_bound: cur_block_id {} exceeded range [0,{}).",
            cur_block_id, block_ubs.size()
        ));
    }
    return block_ubs[cur_block_id];
}

unsigned int PostingPointer::get_frequency() const {
    if (doc_id == MAX_DOC_ID) {
        throw std::runtime_error(std::format(
            "Unable to get entry frequency for doc_id {}.",
            doc_id
        ));
    }
    unsigned long long delta; unsigned int freq;
    read_posting_entry(delta, freq);
    return freq;
}

// Index of the block that would contain target_doc_id.
count_t PostingPointer::find_block(const doc_id_t target_doc_id) const {
    // Reads only the doc-id array: the block bounds and addresses stay untouched.
    auto it = std::upper_bound(block_doc_ids.begin(), block_doc_ids.end(), target_doc_id);

    // A target before the first block would be block -1. Block indexes are
    // unsigned, so catch it here instead of letting it wrap. BMW never asks for
    // it: a cursor only moves forward from a doc it has already reached.
    if (it == block_doc_ids.begin()) {
        throw std::runtime_error(std::format(
            "Unable to advance PostingPointer: target doc_id {} is before term {}'s first block.",
            target_doc_id, term
        ));
    }
    count_t new_block = static_cast<count_t>(it - block_doc_ids.begin()) - 1;

    // Impossible given how BMW works.
    if (new_block < cur_block_id) {
        throw std::runtime_error(std::format(
            "Unable to advance PostingPointer: new_block id {} is less than cur_block id {}.",
            new_block, cur_block_id
        ));
    }

    return new_block;
}

void PostingPointer::next_shallow(const doc_id_t target_doc_id) {
    cur_block_id = find_block(target_doc_id);
}

void PostingPointer::next_shallow_deep(const doc_id_t target_doc_id) {
    count_t new_block = find_block(target_doc_id);

    if (new_block > deep_block_id) {
        deep_block_id = new_block;
        cur_block_id = new_block;
        cur_addr = block_addrs[new_block];
        doc_id = block_doc_ids[new_block];
        doc_pos = 0;
    }
}

void PostingPointer::next(const doc_id_t target_doc_id) {
    next_shallow_deep(target_doc_id);

    if (doc_id >= target_doc_id) {
        return;
    }

    unsigned long long delta;
    unsigned int freq;
    cur_addr += read_posting_entry(delta, freq);
    for (int i = doc_pos+1; i < get_cur_block_size(deep_block_id); i++){
        size_t entry_size = read_posting_entry(delta, freq);
        doc_id += delta;
        ++doc_pos;

        if (doc_id >= target_doc_id) break;

        cur_addr += entry_size;
    }

    if (doc_id < target_doc_id) {
        ++deep_block_id;
        ++cur_block_id;
        if (deep_block_id == block_doc_ids.size()) {
            cur_addr = end_addr;
            doc_id = MAX_DOC_ID;
            doc_pos = 0;
        }
        else {
            cur_addr = block_addrs[deep_block_id];
            doc_id = block_doc_ids[deep_block_id];
            doc_pos = 0;
        }
    }
}


// Return size of the entry (for posting iteration)
size_t PostingPointer::read_posting_entry(
    unsigned long long &delta,
    unsigned int &freq
) const {
    const size_t file_size = posting_file->size();
    if (cur_addr >= file_size) {
        throw std::runtime_error(std::format(
            "Unable to read VBE Encoding in posting {}: address {} is past the end of the file.",
            term, cur_addr
        ));
    }
    const unsigned char* entry = posting_file->data() + cur_addr;
    const size_t available = file_size - cur_addr;

    // Throws on a value with no terminator within BUFFER_LIMIT bytes.
    const size_t vbe_size = vbe_decode_from(entry, available, delta);
    if (vbe_size == 0 || available - vbe_size < sizeof(freq)) {
        throw std::runtime_error(std::format(
            "Unable to read VBE Encoding in posting {}.",
            term
        ));
    }

    // freq was written in native byte order (BufferedWriter::fwrite).
    std::memcpy(&freq, entry + vbe_size, sizeof(freq));
    return vbe_size + sizeof(freq);
}

void sort_posting(std::vector<PostingPointer>& postings) {
    std::sort(postings.begin(), postings.end(), [&](const PostingPointer& a, const PostingPointer& b) {
        return a.get_doc_id() < b.get_doc_id();
    });
}

int find_pivot(std::vector<PostingPointer>& postings, const float theta) {
    float running_score = 0.0;
    for (int i = 0; i < static_cast<int>(postings.size()); i++) {
        running_score += postings[i].get_term_upper_bound();
        if (running_score > theta) {
            return i;
        }
    }
    return static_cast<int>(postings.size());

}

bool check_block_max(std::vector<PostingPointer>& postings, const int pivot, const float theta) {
    doc_id_t doc = postings[pivot].get_doc_id();

    float running_sum = 0.0;
    int idx = 0;
    while (idx < static_cast<int>(postings.size()) && postings[idx].get_doc_id() <= doc) {
        running_sum += postings[idx].get_block_upper_bound();
        ++idx;
    }
    return (running_sum > theta);
}

float evaluate_prefix(
    std::vector<PostingPointer>& postings,
    const int pivot,
    std::span<const doc_len_t> doc_lens,
    const float avgdl,
    const float k1,
    const float b
) {
    float running_sum = 0.0;
    doc_id_t doc = postings[pivot].get_doc_id();
    // Postings are not checked when the index loads, so a doc id past N would
    // otherwise read beyond doc_len.bin's mapping.
    if (doc >= doc_lens.size()) {
        throw std::runtime_error(std::format(
            "Document {} has no length entry (N = {}): the index is corrupt.",
            doc, doc_lens.size()
        ));
    }
    int idx = 0;
    while (idx <static_cast<int>(postings.size()) && postings[idx].get_doc_id() <= doc) {
        // Prefix of postings has to be tied run of doc_id = doc
        if (postings[idx].get_doc_id() != doc) {
            throw std::runtime_error(std::format(
                "Unable to complete full evaluation for doc_id {}: postings[{}].get_doc_id() expected {}, found {}.",
                doc, idx, doc, postings[idx].get_doc_id()
            ));
        }

        const count_t N = doc_lens.size();
        const count_t df_t = postings[idx].get_doc_count();
        const unsigned int tf = postings[idx].get_frequency();
        const float doc_len = doc_lens[doc];

        running_sum += calc_BM25(N, df_t, tf, doc_len, avgdl, k1, b);
        ++idx;
    }
    return running_sum;
}

void advance_prefix(
    std::vector<PostingPointer>& postings,
    const int pivot,
    const doc_id_t target_doc_id
) {
    doc_id_t doc = postings[pivot].get_doc_id();
    int idx = 0;
    while (idx < static_cast<int>(postings.size()) && postings[idx].get_doc_id() <= doc) {
        // Prefix of postings has to be tied run of doc_id = doc
        if (postings[idx].get_doc_id() != doc) {
            throw std::runtime_error(std::format(
                "Unable to complete full evaluation for doc_id {}: postings[{}].get_doc_id() expected {}, found {}.",
                doc, idx, doc, postings[idx].get_doc_id()
            ));
        }

        postings[idx].next(target_doc_id);

        ++idx;
    }
}

doc_id_t get_new_candidate(
    std::vector<PostingPointer>& postings,
    const int pivot
) {
    doc_id_t doc = postings[pivot].get_doc_id();

    doc_id_t target_doc_id = MAX_DOC_ID;
    int idx = 0;
    while (idx < static_cast<int>(postings.size()) && postings[idx].get_doc_id() <= doc) {
        doc_id_t cand = postings[idx].get_next_block_doc_id();
        target_doc_id = std::min(target_doc_id, cand);
        ++idx;
    }

    if (idx < static_cast<int>(postings.size())) target_doc_id = std::min(target_doc_id, postings[idx].get_doc_id());

    return target_doc_id;
}

QueryEngine::QueryEngine(const fs::path& meta_path) :
    logger(__FILE_NAME__, Logger::INFO),
    index(meta_path)
{
    // avgdl comes from metadata, not recomputed: it must be exactly the value
    // the merge built the block upper bounds with, or those bounds can
    // underestimate real scores. N is doc_len.bin's size, which IndexReader
    // checked against the N the merge recorded.
    const IndexMetadata& meta = index.metadata();
    k1 = meta.k1;
    b = meta.b;
    avgdl = meta.avgdl;
    block_size = meta.block_size;

    logger.log(std::format(
        "QueryEngine ready: {} terms, {} blocks, {} documents, {} posting files.",
        meta.term_count, meta.block_count, meta.n_docs, meta.posting_file_count
    ));
}

std::pair<QueryResult, QueryElapsed> QueryEngine::query(
    const std::vector<std::string>& raw_terms,
    const int k
) const {
    auto start = std::chrono::high_resolution_clock::now();
    QueryResult result = search(raw_terms, k);
    QueryElapsed elapsed = std::chrono::high_resolution_clock::now() - start;

    logger.log(std::format("Finished query. Time elapsed: {}", elapsed));
    return std::make_pair(std::move(result), elapsed);
}

std::pair<QueryResult, QueryElapsed> QueryEngine::query_exhaustive(
    const std::vector<std::string>& raw_terms,
    const int k
) const {
    auto start = std::chrono::high_resolution_clock::now();
    QueryResult result = search_exhaustive(raw_terms, k);
    QueryElapsed elapsed = std::chrono::high_resolution_clock::now() - start;

    logger.log(std::format("Finished exhaustive query. Time elapsed: {}", elapsed));
    return std::make_pair(std::move(result), elapsed);
}

QueryResult QueryEngine::search(
    const std::vector<std::string>& raw_terms,
    const int k
) const {
    std::vector<PostingPointer> postings = open_postings(raw_terms);
    TopK top_k = make_top_k(k);
    const std::span<const doc_len_t> doc_lens = index.doc_lens();

    for (unsigned long long epoch = 0; epoch < (1LL<<32); epoch++) {
        sort_posting(postings);

        float theta = top_k.top().first;
        int pivot = find_pivot(postings, theta);

        if (pivot == static_cast<int>(postings.size())) break;
        doc_id_t doc = postings[pivot].get_doc_id();
        if (doc == MAX_DOC_ID) break;

        for (int idx = 0; idx < pivot; idx++) {
            postings[idx].next_shallow(doc);
        }

        bool flag = check_block_max(postings, pivot, theta);
        if (flag) {
            if (postings[0].get_doc_id() == doc) {
                float score = evaluate_prefix(
                    postings,
                    pivot,
                    doc_lens,
                    avgdl,
                    k1,
                    b
                );
                if (score > theta) {
                    top_k.pop();
                    top_k.push(std::make_pair(score, doc));
                }
                advance_prefix(
                    postings,
                    pivot,
                    doc + 1
                );
            }
            else {
                // std::less: only cursors lagging behind the pivot doc move, up to doc itself.
                advance_one(postings, pivot, doc_lens.size(), doc, std::less<>{});
            }
        }
        else {
            doc_id_t target_doc_id = get_new_candidate(postings, pivot);
            // std::less_equal: no doc before target_doc_id can beat theta, so the pivot's run may skip too.
            advance_one(postings, pivot, doc_lens.size(), target_doc_id, std::less_equal<>{});
        }
    }
    return drain_top_k(top_k);
}

QueryResult QueryEngine::search_exhaustive(
    const std::vector<std::string>& raw_terms,
    const int k
) const {
    std::vector<PostingPointer> postings = open_postings(raw_terms);
    TopK top_k = make_top_k(k);
    const std::span<const doc_len_t> doc_lens = index.doc_lens();

    for (unsigned long long epoch = 0; epoch < (1LL<<32); epoch++) {
        sort_posting(postings);

        if (postings.empty() || postings.front().get_doc_id() == MAX_DOC_ID) break;
        doc_id_t doc = postings.front().get_doc_id();

        float score = evaluate_prefix(
            postings,
            0,
            doc_lens,
            avgdl,
            k1,
            b
        );

        if (score > top_k.top().first) {
            top_k.pop();
            top_k.push(std::make_pair(score, doc));
        }

        advance_prefix(postings, 0, doc + 1);
    }
    return drain_top_k(top_k);
}

// One cursor per query term; terms not in the index are dropped. Each term is
// looked up once, and the cursor reads the record the lookup found.
std::vector<PostingPointer> QueryEngine::open_postings(const std::vector<std::string>& raw_terms) const {
    std::vector<PostingPointer> postings;
    for (const auto& term : raw_terms) {
        if (const index_format::TermRecord* record = index.find_term(term)) {
            postings.emplace_back(index, *record, block_size);
        }
    }
    return postings;
}

// Min-heap seeded with k sentinels (score -1), so top() is theta from the start.
QueryEngine::TopK QueryEngine::make_top_k(const int k) {
    TopK top_k;
    for (int i = 0; i < k; i++) top_k.push(std::make_pair(-1.0f, MAX_DOC_ID));
    return top_k;
}

// Best-first results with the unfilled sentinels removed.
QueryResult QueryEngine::drain_top_k(TopK& top_k) {
    QueryResult res;
    while (!top_k.empty()) {
        if (top_k.top().first != -1) res.push_back(top_k.top());
        top_k.pop();
    }
    std::reverse(res.begin(), res.end());
    return res;
}
