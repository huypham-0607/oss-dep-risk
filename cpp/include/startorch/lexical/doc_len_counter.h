#ifndef DOC_LEN_COUNTER_H
#define DOC_LEN_COUNTER_H

#include <algorithm>
#include <vector>

/**
 * @brief Token count per mapped doc id, built one token at a time during the
 * SPIMI pass (construct_inverted_blocks with a counter; see build_index).
 *
 * Mapped doc ids are dense in [0, N), so lengths live in an array indexed by
 * id, and tokens may arrive in any document order. Doc ids that never get a
 * token keep length 0. The merge computes block upper bounds from these
 * lengths and writes them to doc_len.bin (write_doc_len_file).
 */
class DocLenCounter {
public:
    void add(const unsigned long long doc_id) {
        if (doc_id >= lengths.size()) lengths.resize(doc_id + 1, 0);
        ++lengths[doc_id];
        ++total_frequency;
    }

    // Documents with at least one token: the denominator of avgdl.
    unsigned long long total_docs() const {
        return static_cast<unsigned long long>(
            std::count_if(lengths.begin(), lengths.end(), [](unsigned int len) { return len != 0; })
        );
    }

    std::vector<unsigned int> lengths;
    unsigned long long total_frequency = 0;
};

#endif
