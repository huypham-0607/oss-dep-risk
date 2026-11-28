#include "startorch/lexical/build_index.h"
#include "startorch/lexical/doc_len_counter.h"
#include "startorch/lexical/construct_inverted_blocks.h"
#include "startorch/lexical/file_names.h"
#include "startorch/lexical/merge_inverted_blocks.h"
#include "startorch/utils/file_io.h"
#include "startorch/utils/logger.h"

#include <format>
#include <stdexcept>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {
    // Every file a build writes into out_dir, metadata first: once metadata.bin
    // is gone the folder no longer loads, so a build that stops at any later
    // point leaves an index that is refused, never one that looks finished.
    // Files the build does not write (for example format 2 leftovers) stay.
    std::vector<fs::path> index_files_in(const fs::path& out_dir) {
        std::vector<fs::path> files = {
            out_dir / file_names::METADATA_BIN,
            out_dir / file_names::METADATA_TXT,
        };
        for (const char* name : {
            file_names::TERM_STRINGS, file_names::TERM_INDEX,
            file_names::BLOCK_DOC_IDS, file_names::BLOCK_ADDRS, file_names::BLOCK_UBS,
            file_names::DOC_LEN,
        }) {
            files.push_back(out_dir / name);
        }
        for (const fs::path& path : glob_files(out_dir, file_names::POSTING_FILE_PREFIX, file_names::PARTIAL_BLOCK_EXT)) {
            files.push_back(path);
        }
        return files;
    }
}

void build_index(
    const fs::path& token_dir,
    const fs::path& partial_dir,
    const fs::path& out_dir,
    const BuildParams& params
) {
    params.validate();
    Logger logger(__FILE_NAME__, Logger::INFO);

    // Inputs are checked before anything is deleted: a wrong path must fail
    // with the current index intact.
    if (!fs::is_directory(token_dir)
        || glob_files(token_dir, file_names::TOKEN_FILE_PREFIX, file_names::PARTIAL_BLOCK_EXT).empty()) {
        throw std::runtime_error(std::format(
            "No token files ({}*{}) in {}. Run the tokenizer first; nothing was deleted.",
            file_names::TOKEN_FILE_PREFIX, file_names::PARTIAL_BLOCK_EXT, token_dir.string()
        ));
    }
    if (fs::exists(partial_dir) && fs::exists(out_dir) && fs::equivalent(partial_dir, out_dir)) {
        throw std::runtime_error(std::format(
            "partial_dir and out_dir are the same folder, {}: the partial blocks need their own.", out_dir.string()
        ));
    }

    fs::create_directories(partial_dir);
    fs::create_directories(out_dir);

    size_t removed = 0;
    for (const fs::path& path : index_files_in(out_dir)) removed += fs::remove(path) ? 1 : 0;
    if (removed > 0) {
        logger.log(std::format("Removed {} files of an earlier index in {}, metadata first.", removed, out_dir.string()));
    }

    const std::vector<fs::path> stale = glob_files(partial_dir, file_names::PARTIAL_BLOCK_PREFIX, file_names::PARTIAL_BLOCK_EXT);
    if (!stale.empty()) {
        logger.log(std::format("Removing {} partial blocks left in {} by an earlier build.", stale.size(), partial_dir.string()));
        for (const fs::path& path : stale) fs::remove(path);
    }

    logger.log("Started SPIMI pass, counting document lengths in the same pass.");
    DocLenCounter doc_lens;
    construct_inverted_blocks(token_dir, partial_dir, params.mem_limit, &doc_lens);

    merge_partial_blocks(
        partial_dir,
        out_dir,
        doc_lens.lengths,
        doc_lens.total_docs(),
        doc_lens.total_frequency,
        params
    );
    logger.log("Finished building index.");
}
