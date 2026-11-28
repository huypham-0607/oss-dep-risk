#include "startorch/lexical/index_writer.h"
#include "startorch/lexical/index_format.h"
#include "startorch/lexical/file_names.h"

#include <algorithm>
#include <cstring>
#include <format>
#include <limits>
#include <stdexcept>

namespace fs = std::filesystem;

namespace {
    void write_header(BufferedWriter& out, const char (&magic)[4], const std::uint32_t element_size) {
        index_format::FileHeader header{};
        std::memcpy(header.magic, magic, sizeof(header.magic));
        header.version = index_format::VERSION;
        header.element_size = element_size;
        header.reserved = 0;
        out.write(header);
    }
}

IndexWriter::IndexWriter(const fs::path& out_dir, const size_t buf_size) :
    strings_file(out_dir / file_names::TERM_STRINGS, buf_size),
    records_file(out_dir / file_names::TERM_INDEX, buf_size),
    block_doc_ids_file(out_dir / file_names::BLOCK_DOC_IDS, buf_size),
    block_addrs_file(out_dir / file_names::BLOCK_ADDRS, buf_size),
    block_ubs_file(out_dir / file_names::BLOCK_UBS, buf_size)
{
    write_header(strings_file, index_format::TERM_STRINGS_MAGIC, sizeof(char));
    write_header(records_file, index_format::TERM_INDEX_MAGIC, sizeof(index_format::TermRecord));
    write_header(block_doc_ids_file, index_format::BLOCK_DOC_IDS_MAGIC, sizeof(doc_id_t));
    write_header(block_addrs_file, index_format::BLOCK_ADDRS_MAGIC, sizeof(addr_t));
    write_header(block_ubs_file, index_format::BLOCK_UBS_MAGIC, sizeof(score_t));
}

void IndexWriter::add_term(const std::string& term, const TermMeta& meta) {
    if (finished) {
        throw std::runtime_error(std::format("Cannot add term {}: the index writer is already finished.", term));
    }
    // std::string compares characters as unsigned values: plain byte order,
    // the order the merge's heap produces and the engine's lookup searches.
    if (terms > 0 && term <= last_term) {
        throw std::runtime_error(std::format(
            "Term {} does not come after {} in byte order. Index terms must be strictly increasing.",
            term, last_term
        ));
    }
    if (term.empty() || term.size() > std::numeric_limits<term_len_t>::max()) {
        throw std::runtime_error(std::format(
            "Term of {} bytes cannot be indexed: a term must be 1 to {} bytes.",
            term.size(), std::numeric_limits<term_len_t>::max()
        ));
    }
    if (meta.block_meta_list.empty()) {
        throw std::runtime_error(std::format("Term {} has no blocks.", term));
    }
    if (meta.file_index > std::numeric_limits<file_index_t>::max()) {
        throw std::runtime_error(std::format(
            "Term {} is in posting file {}, beyond the {} that file_index_t can name.",
            term, meta.file_index, std::numeric_limits<file_index_t>::max()
        ));
    }

    index_format::TermRecord record{};
    record.string_offset = string_bytes;
    record.end_addr = meta.end_addr;
    record.doc_count = meta.doc_count;
    record.first_block = blocks;
    record.term_ub = meta.term_ub;
    record.string_length = static_cast<term_len_t>(term.size());
    record.file_index = static_cast<file_index_t>(meta.file_index);

    strings_file.fwrite(term.data(), sizeof(char), term.size());
    records_file.write(record);
    for (const BlockMeta& block : meta.block_meta_list) {
        doc_id_t doc_id = block.doc_id;
        addr_t start_addr = block.start_addr;
        score_t block_ub = block.block_ub;
        block_doc_ids_file.write(doc_id);
        block_addrs_file.write(start_addr);
        block_ubs_file.write(block_ub);
    }

    string_bytes += term.size();
    blocks += meta.block_meta_list.size();
    ++terms;
    last_term = term;
}

void IndexWriter::finish() {
    if (finished) return;

    index_format::TermRecord sentinel{};
    sentinel.string_offset = string_bytes;
    sentinel.first_block = blocks;
    records_file.write(sentinel);

    strings_file.close();
    records_file.close();
    block_doc_ids_file.close();
    block_addrs_file.close();
    block_ubs_file.close();
    finished = true;
}

void write_doc_len_file(const fs::path& path, const std::vector<unsigned int>& doc_len_list) {
    BufferedWriter out(path, INDEX_WRITE_BUFFER_SIZE);
    write_header(out, index_format::DOC_LEN_MAGIC, sizeof(doc_len_t));

    // Converted a chunk at a time, so the whole 16-bit array never exists in
    // memory next to the 32-bit one.
    constexpr size_t CHUNK = size_t(1) << 20;
    std::vector<doc_len_t> chunk;
    chunk.reserve(std::min(CHUNK, doc_len_list.size()));
    for (size_t start = 0; start < doc_len_list.size(); start += CHUNK) {
        const size_t end = std::min(start + CHUNK, doc_len_list.size());
        chunk.clear();
        for (size_t doc_id = start; doc_id < end; doc_id++) {
            const unsigned int length = doc_len_list[doc_id];
            if (length > std::numeric_limits<doc_len_t>::max()) {
                throw std::runtime_error(std::format(
                    "Document {} has {} tokens, more than doc_len_t's {}. Widen doc_len_t in index_types.h.",
                    doc_id, length, std::numeric_limits<doc_len_t>::max()
                ));
            }
            chunk.push_back(static_cast<doc_len_t>(length));
        }
        out.fwrite(chunk.data(), sizeof(doc_len_t), chunk.size());
    }
    out.close();
}
