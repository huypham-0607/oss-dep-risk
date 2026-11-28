# Lexical engine optimization

Two changes to the lexical side, planned together:

- **A. Index metadata out of the heap.** The query engine stops parsing its term metadata and document lengths
  into the heap. It serves them straight from flat, memory-mapped files instead, with 64-bit ids, counts and
  addresses. The build writes these files directly.
- **B. The doc-id lookup without a signed 32-bit column.** The lookup drops its `mapped_id` column, which is the
  nearest overflow limit in the system.

Status: implemented on the `lexical-opt` branch; msmarco, math-en and full-en are rebuilt and checked (§3.7), and
the results are in §5.5. Still to do: measure on the OptiPlex, and deploy. Written 2026-11-24, updated 2026-11-28.
All counts below were measured on the full-en index (345,897,793 documents). Except for results dated after the
rebuild, "now" and "today" mean format 2, before this change.

**Why now.** Startorch is moving to a self-hosted Dell OptiPlex 7060 Micro: 16 GB of RAM, shared with other
projects. Today the engine holds 6.7 GiB of heap for as long as it runs, and peaks at 8.7 GiB while loading. On
a shared 16 GB machine that leaves about 7 GiB for everything else, including the page cache that the 44 GiB of
posting files depend on.

---

## 1. Summary

| | Format 2 (measured) | Format 3 (measured, §5.5) |
|---|---|---|
| Heap after the load (whole process) | 6.65 GiB | 0.06 to 0.10 GiB |
| Heap after every query pass (whole process) | 6.7 GiB* | 0.14 to 0.17 GiB |
| Peak resident memory while loading | 8.7 GiB | 0.17 GiB (common set's run) |
| Load time | 14.2 to 15.0 s | 17 to 32 ms |
| Term and block metadata | 5.3 GiB of heap | 2.87 GiB of files, paged in on demand |
| Document lengths | 1.29 GiB of heap | 0.64 GiB file, paged in on demand |
| Doc-id lookup | 3.87 GiB file, signed 32-bit `mapped_id` | 2.58 GiB file, no `mapped_id` column |
| Merge memory during a build | Holds every term's metadata until the end | One term at a time |
| Posting files (44.4 GiB) | memory-mapped | unchanged |

\* Excludes the very common set, where memory pressure had pushed some heap out of RAM: 2.0 GiB was still resident.

There is no converter. The build writes the new files directly, and every existing index is rebuilt.

### Decisions (2026-11-26)

1. **The build writes version 3 directly** (§3.6). No converter, no intermediate files.
2. **Rebuild every index from scratch,** tokenizer included, so the doc-id lookup is regenerated with it (§4).
   Overwriting the current index in place is fine, after a rollback copy to `posting/full-en-cached/` (§3.7).
3. **Tests first.** A comprehensive test suite passes before any real index is rebuilt (§5).
4. **Term and block counts live in `metadata.bin`,** written last, so it also marks a finished build (§3.2).
5. **The writer checks sorted order,** and a separate verifier checks a finished index (§5.2).
6. **No strict old-vs-new comparison.** The gate is that all tests pass and search behaves as expected, with
   MS MARCO MRR@10 as the measurable check (§5.3).
7. **The engine reads version 3 only.** Rollback is the previous commit plus the rollback copy.

## 2. Where the memory goes today

**Load path.** `load_index` calls `read_block_meta_file`, which parses `block_meta.bin` into a
`std::vector<std::pair<std::string, TermMeta>>`. The `QueryEngine` constructor then moves every pair into
`std::unordered_map<std::string, TermMeta> term_meta_mapping`. Each `TermMeta` owns a
`std::vector<BlockMeta>`. Separately, `read_doc_len_list` decodes `doc_len_list.bin` into a
`std::vector<unsigned int>`.

**What the index contains** (measured by reading the index files, November 2026):

| Quantity | Value |
|---|---|
| Terms | 24,698,967 |
| Terms in exactly 1 document | 17,189,459 (69.6%) |
| Terms in 5 or fewer documents | 22,548,055 (91.3%) |
| Terms with a single block | 24,333,510 (98.5%) |
| Blocks | 93,937,047 |
| Most blocks for one term | 2,125,678 |
| Term string bytes, total | 214,124,434 |
| Longest term | 4,900 bytes |
| Largest block start address | 1,626,073,180 |
| Largest term end address, and largest posting file | 1,626,073,809 bytes |
| Posting files | 47 (indexes 0 to 46) |
| Largest document id | 345,897,792 |
| Documents with a length entry | 345,701,167 |
| Longest document | 1,657 tokens |
| Documents longer than 255 tokens | 2,460 |

**Where 5.3 GiB of term metadata comes from** (estimate, consistent with the measured total):

| Part | Size |
|---|---|
| `BlockMeta`: 93.9M blocks × 24 bytes (`unsigned long long`, `size_t`, `float`, padded) | 2.10 GiB |
| Hash nodes: 24.7M × about 100 bytes (string, `TermMeta`, the vector header, the cached hash, the next pointer) | about 2.3 GiB |
| Buckets, plus one heap allocation per vector | about 0.4 GiB |

Document lengths add 345.9M × 4 bytes = 1.29 GiB.

**Root cause.** These structures are built for the merge, which grows and changes them. Serving only reads
them. Most of the cost is per-term overhead, and 91% of terms appear in 5 or fewer documents, so they are almost
never queried. Yet every one of them sits in RAM.

**The load peak** comes from the parsed vector of pairs still being alive while the map grows.

## 3. Change A: flat, read-only, memory-mapped files

**The idea.** Lay the data out on disk exactly as the engine reads it, then `mmap` the files. Nothing is parsed
at load. The kernel reads in only the pages that queries touch. Those pages are clean and file-backed, so under
memory pressure the kernel drops them instead of killing the process. A query touches the dictionary entries
and blocks of its own few terms, a few pages each.

### 3.1 One header for the index types

Every width is defined once, in one header such as `cpp/include/startorch/lexical/index_types.h`. The file
format **and** the engine use these names, so the engine's types cannot drift from the file's. Widening a type
later is a one-line change plus a format version bump.

```cpp
using doc_id_t     = std::uint64_t;  // document ids, and N
using count_t      = std::uint64_t;  // document counts, block indexes
using addr_t       = std::uint64_t;  // byte offsets into posting and string files
using doc_len_t    = std::uint16_t;  // tokens in one document
using term_len_t   = std::uint16_t;  // bytes in one term
using file_index_t = std::uint16_t;  // which posting file
using score_t      = float;          // term and block upper bounds
```

**64-bit for ids, counts and addresses.** Unsigned 32-bit would hold 4.29 billion, 12 times today's document
count, but the addresses are closer to their limit: the largest posting file already uses 38% of a 32-bit
range, and one very common term can make a file larger. 64-bit removes the question, and matches the engine,
which already uses 64-bit doc ids. The cost is about 1.1 GiB of extra disk, and almost no extra RAM, because the
files are paged in only as needed.

**Four fields stay narrow,** because they are not ids, counts or addresses:

| Field | Type | Why |
|---|---|---|
| Document length | `doc_len_t`, 16-bit | A token count; the longest document is 1,657. The build must fail loudly above 65,535, never clip. |
| Term string length | `term_len_t`, 16-bit | The longest term is 4,900 bytes. |
| Posting file index | `file_index_t`, 16-bit | There are 47 files. |
| `term_ub`, `block_ub` | `score_t`, `float` | They are scores, and must stay bit-identical. |

Add a `static_assert` on the size and alignment of each record, so a layout change cannot slip through.

### 3.2 Files (index format version 3)

| File | Contents | Element | Size |
|---|---|---|---|
| `term_strings.bin` | Every term's bytes, concatenated, in sorted order | 1 byte | 0.20 GiB |
| `term_index.bin` | One record per term, in the same sorted order | 40 bytes | 0.92 GiB |
| `block_doc_ids.bin` | Each block's first doc id, grouped by term | `doc_id_t`, 8 bytes | 0.70 GiB |
| `block_addrs.bin` | Each block's start address, same order | `addr_t`, 8 bytes | 0.70 GiB |
| `block_ubs.bin` | Each block's upper bound, same order | `score_t`, 4 bytes | 0.35 GiB |
| `doc_len.bin` | One length per document id, dense | `doc_len_t`, 2 bytes | 0.64 GiB |
| `metadata.bin` | Parameters and counts (below) | — | bytes |
| **Total** | | | **3.51 GiB** |

**Term record** (`term_index.bin`), 40 bytes with no padding:

| Field | Type | Note |
|---|---|---|
| `string_offset` | `addr_t` | Into `term_strings.bin` |
| `end_addr` | `addr_t` | End of the term's postings in its posting file |
| `doc_count` | `count_t` | |
| `first_block` | `count_t` | Index into the three block files |
| `term_ub` | `score_t` | |
| `string_length` | `term_len_t` | |
| `file_index` | `file_index_t` | |

A term's block count is the next record's `first_block` minus its own, so it is not stored. One sentinel record
at the end makes that work for the last term.

**Blocks as three arrays, not one array of structs.**
- **No padding.** A struct of two 8-byte values and a `float` pads to 24 bytes. Three arrays use 20 bytes per
  block, which saves 0.35 GiB.
- **Better locality.** Finding the next block searches only the doc-id array, and the block-max check reads only
  the bounds. Each touches only the bytes it needs, so a page holds more of the values a query actually reads.

**Document lengths** (`doc_len.bin`): one length per document id, 0 for the 196,626 documents with no tokens.

**File headers.** Each data file starts with a magic number, the format version, and the element size, padded to
a multiple of 8 bytes. The element size catches a mismatch if a type in `index_types.h` changes without a rebuild.
As built (`index_format.h`): a 16-byte `FileHeader` of magic (4 bytes), version, element size and a reserved 0
(`uint32` each). The magics are `STTS`, `STTI`, `STBD`, `STBA`, `STBU` and `STDL`, in the table's order.

**`metadata.bin`, as built:** magic `STMD`, version 3, `k1`, `b`, `avgdl` (`float`), `block_size` (`int32`), then
`split_size`, `n_docs`, `term_count`, `block_count`, `posting_file_count` (`uint64` each): 64 bytes.

**`metadata.bin` holds the counts,** because a streaming writer only knows them at the end: the format version,
`k1`, `b`, `avgdl`, `N`, the block size, the split size, the term count and the block count. The engine checks
every data file's size against its header and these counts at load, which also catches a truncated copy.

**`metadata.bin` is written last,** so it marks a finished build. The engine refuses a folder without it, or with
a different format version, so a crashed build can never be loaded half-written.

Today the same data takes 6.6 GiB of heap. These 3.51 GiB are files, read into RAM only as queries touch them.
For the most common term, the block data a query can touch is about 42 MB.

### 3.3 Two values that must not change

The BM25 scores stay the same only if these keep today's definitions:

- **`N`, the document count for IDF.** Today it is `doc_len_list.size()`, which is the largest document id with
  a length entry, plus 1: **345,897,793** on full-en. Write it explicitly to `metadata.bin`. Don't recompute it
  from a file size or a count of non-empty documents; both give different numbers.
- **`avgdl`** is already stored in the metadata, and stays as it is.

### 3.4 Term lookup

**Binary search** over the sorted term records: about 25 comparisons for 24.7M terms. The first few levels are
shared by every query, so they stay cached. A cold lookup costs a handful of page faults, which is a few hundred
microseconds on an NVMe drive.

**The comparison is byte order,** as `memcmp` and `std::string` compare. The merge produces terms in exactly this
order (§3.6). Never compare with a locale (`strcoll`).

Options, if cold lookups turn out slow on the OptiPlex:

- Keep a sparse index in RAM, for example every 64th term (about 386,000 entries), and binary search only
  within the 64 records it points to.
- Use an on-disk hash table instead of sorting. It is faster to look up but more code to write and to check.

Start with plain binary search and measure.

### 3.5 Engine changes

- **`QueryEngine`** owns the six mappings (with `SafeFileMmap`) and keeps `std::span` views over them. The
  `unordered_map` and both vectors go away.
- **A lookup function** returns a pointer to the term's record, or `nullptr` for an unknown term. It only reads,
  so it is safe to call from several threads, like the rest of the query path. `open_postings` passes that
  pointer to `PostingPointer`, so each term is looked up once, not twice as today.
- **`PostingPointer`** holds a pointer to the term record and three spans, one per block array, sliced to its
  term's blocks. They replace `const TermMeta*`. Every `term_meta->block_meta_list[i].doc_id` becomes
  `block_doc_ids[i]`, and likewise for addresses and bounds.
- **`evaluate_prefix`** reads lengths from the span, and `N` from the metadata.
- **Widen the engine's narrow types** to the aliases, so no value is narrowed on its way out of a file:

  | Now | Where | Becomes |
  |---|---|---|
  | `unsigned int doc_count` | `TermMeta` | `count_t` |
  | `unsigned int get_doc_count()` | `PostingPointer` | `count_t` |
  | `unsigned int df_t` | `evaluate_prefix` | `count_t` |
  | `unsigned int min_df = N+1` | `query_engine.h`; wraps to 0 if `N` reaches the 32-bit limit | `count_t` |
  | `int` block indexes and `static_cast<int>(...size())` | `PostingPointer` | `count_t` |

  `int doc_pos` (at most the block size) and `unsigned int freq` (at most a document's length) can stay.
- **The Python side does not change.** `QueryEngine(meta_path)`, `query` and `query_exhaustive` keep their
  signatures, so `Searcher`, the API and the type stub stay as they are.

**Alignment and byte order.** `mmap` returns page-aligned memory, and every header is padded to a multiple of 8
bytes, so naturally aligned elements can be read through a pointer. Both machines are little-endian x86-64.

### 3.6 The build writes version 3 directly

**Where the old files came from.** `build_index` runs the SPIMI pass, during which `DocLenCounter` counts each
document's tokens into a dense in-RAM array. `DocLenCounter::write` then writes `doc_len_list.bin`. The merge
collects every term's metadata in `term_meta_mapping`, and `write_block_meta_file` dumps it once at the end.

**Why direct writing works.** The merge takes the next term from a min-heap of `(term, stream)` pairs ordered
with `std::greater`, so it processes terms in **ascending byte order**. That is the order `term_index.bin` needs.
When a term is finished, its record is complete: its blocks, `term_ub`, `end_addr`, `doc_count` and
`file_index`. So each term is appended the moment it is written, with no sort and no in-RAM map.

```text
build_index
├── SPIMI pass, counting document lengths            (unchanged)
├── └── merge, one term at a time, already in byte order
      ├── postings → posting_NNNN.bin                (unchanged; file splitting stays here)
      └── finished term → index writer
            ├── term bytes  → term_strings.bin
            ├── blocks      → block_doc_ids / block_addrs / block_ubs.bin
            └── term record → term_index.bin         first_block = the running block count
end: the sentinel record; doc_len.bin (dense 16-bit lengths, failing above 65,535);
     then metadata.bin with every count
```

**As built, the merge writes `doc_len.bin`,** not `DocLenCounter`: from the same length array it computes the block
bounds with, so `N` in `metadata.bin`, `doc_len.bin` and the bounds cannot disagree. Every data file's last write is
checked (`BufferedWriter::close()`, which throws; the destructor's flush cannot report errors), so `metadata.bin`
only ever follows complete files.

- **An index writer object** owns the five term and block files. `build_posting_list` hands it one finished term
  instead of filling `TermMeta` in a map. Splitting posting files stays in the merge loop, because that is where
  `file_index` and `end_addr` are decided. The largest term has 2.1M blocks, about 42 MB, buffered for that one
  term only.
- **The writer checks the order.** Each term must be strictly greater than the previous one, in byte order, or
  the build fails. It depends on every partial block being sorted, which holds today but was never checked.
- **`term_meta_mapping` goes away,** so the merge no longer holds every term's metadata until the end.

**What happens to the old functions:**

| Function | Becomes |
|---|---|
| `write_block_meta_file`, `DocLenCounter::write` (old format) | The version 3 writers |
| `read_block_meta_file`, `read_doc_len_list` | The version 3 readers |
| `load_index`, `read_term_df_mapping` (used by the benchmark's query generator) | Ported to version 3 |
| The `merge_inverted_blocks(in_dir, out_dir, params)` wrapper and `construct_doc_len_list`'s separate pass | Only tests use them. Port the wrapper, or rewrite those tests to call `build_index` on fixtures. |

**Version check.** Bump `METADATA_FORMAT_VERSION` from 2 to 3. The engine reads version 3 only.

### 3.7 Rebuilding the indexes

Only after the whole test suite passes (§5). The user runs every step that writes under `/data`. Order: msmarco,
then math-en, then full-en. Commands run from `python/` unless they `cd` elsewhere.

**What a rebuild touches,** in order:
1. `build-posting` first removes the old `metadata.bin` and `metadata.txt`, so the old index no longer loads.
2. The tokenizer writes the new `lookup/doc_ids.bin`, deletes the old token files, and writes a fresh token stream.
3. `build_index` checks that the token stream exists (if not, it fails with nothing deleted), then removes the old
   index files it writes itself: the posting files and the six data files. It also removes the old partial blocks.
4. SPIMI and the merge write the new index, and `metadata.bin` comes last.

A build interrupted at any point therefore leaves a folder the engine and the verifier refuse, never one that looks
finished. SPIMI reads only `token_*.bin` and the merge only `block_*.bin`, so stray files in those folders are never
read. The format 2 files (`block_meta.bin`, `doc_len_list.bin`, `doc_len_meta.bin`, `lookup/doc_id_lookup.bin`) are
not the build's to delete: they stay until step 6 deletes them. This order was fixed on 2026-11-27, after msmarco
was rebuilt; before then, the build overwrote files in place and left the old `metadata.bin` until the end. `/data` has 468 GB free, enough for every step.

**Why the posting files are copied.** They are overwritten in place, and they should come out byte-identical. A
copy of the old ones shows whether they did and, if not, exactly where they differ (`diff_postings.py`, below), and
it makes rolling back a file copy instead of an hours-long rebuild. `/data` is btrfs, where `cp --reflink=auto`
shares the file's blocks: the copy takes about a second and no space until the rebuild writes new data. Then it
keeps the old blocks, about 45 GB for full-en.

**0. Before starting.**
- Branch `lexical-opt`, with `cmake --build build` run from `cpp/`, and `ctest` and `uv run pytest` green.
- **Nothing may have the index open.** Stop `fastapi dev` and any local `docker compose` stack: posting files are
  rewritten in place, and a process that has them mapped can crash.
- Keep the format 2 MS MARCO results to compare against, in `python/.tmp`:

  ```bash
  R=$PWD/.tmp/rebuild        # set it again in any new shell; later steps use it
  mkdir -p $R
  cp /data/scholar_rank/benchmark/msmarco/query_result/{ms_mrr10.tsv,mrr10.txt,recall1000.txt} $R/
  ```

**1. Copy the old indexes** of msmarco and full-en: the format 2 files, the metadata, the old lookup, and the posting
files. math-en needs none (step 3).

```bash
for pair in /data/scholar_rank/benchmark/msmarco:/data/scholar_rank/benchmark/msmarco-cached \
            /data/scholar_rank/posting/full-en:/data/scholar_rank/posting/full-en-cached; do
  F=${pair%%:*} C=${pair##*:}
  mkdir -p $C/posting $C/lookup
  cp -p --reflink=auto $F/posting/{block_meta.bin,doc_len_list.bin,doc_len_meta.bin,metadata.bin,metadata.txt} $C/posting/
  cp -p --reflink=auto $F/posting/posting_*.bin $C/posting/
  cp -p --reflink=auto $F/lookup/doc_id_lookup.bin $C/lookup/
done
```

**2. msmarco** (a few minutes).

```bash
uv run startorch build-posting --profile msmarco
uv run startorch verify-index --profile msmarco            # "The index is valid."
uv run python $R/same_lookup.py msmarco          # same raw ids in the same order
uv run python $R/diff_postings.py /data/scholar_rank/benchmark/msmarco-cached/posting \
    /data/scholar_rank/benchmark/msmarco/posting           # "2 of 2 posting files identical"
uv run pytest                                              # the 20 index tests run now, instead of skipping
uv run python benchmark/retrieval/bmw_correctness.py ms-marco
cd /data/scholar_rank/benchmark/msmarco
python3 ms_marco_eval.py ../data/msmarco/qrels.dev.small.tsv query_result/ms_mrr10.tsv     # MRR @10: 0.19248072...
trec_eval/trec_eval -m recall.1000 ../data/msmarco/qrels.dev.small.tsv query_result/trec_recall1000.trec  # 0.8778
cd -
```

- **Expected:** MRR@10 0.1924807272479192 and Recall@1000 0.8778, the values since round 1's IDF change
  (recorded in `refractor.md`, now only in git history). The `mrr10.txt`, `recall1000.txt` and `ms_mrr10.tsv` that step 0 saved are older, from
  2026-08-16, before that change: 0.19256867694546775, with 6,842 of 6,980 top-10s identical to today's. They
  do not describe format 2 on the current index.
- **Result (2026-11-27):** MRR@10 0.1924807272479192 and Recall@1000 0.8778, as expected. The verifier passes, the
  lookup lists the same raw ids, both posting files are byte-identical, and `pytest` passes 177 with nothing
  skipped. At k=10, all of the first 1,000 dev queries return the same top 10 as the format 2 baseline (§5.4). The
  k=1000 run's top 10s match it on 982: a deeper search prunes differently and can order tied scores another way.

**3. math-en** (minutes). Its current index is format 1 (August), so it has not loaded since 2026-09-19 anyway.

```bash
uv run startorch build-posting --profile math-en
uv run startorch verify-index --profile math-en
```

- **Result (2026-11-27):** valid (489,739 terms, 1,322,914 blocks, N = 3,794,495, one posting file), and the new lookup
  lists the August lookup's raw ids in the same order.
- **msmarco and math-en were built before the stale-file fix** and need no rebuild: the fix changes what a build
  deletes and which inputs it reads, not what it writes. Neither folder had a stray `.bin` input or a leftover
  posting file, so both indexes are what the fixed build would write.

engr-en is also format 1 (August), and has no step here. Rebuild it the same way, or delete
`/data/scholar_rank/posting/engr-en` if it is no longer needed.

**4. full-en** (about 68 minutes on the workstation). Close anything else using
much memory first. The build should need less than before, because the merge no longer keeps every term's metadata.

```bash
( time uv run startorch build-posting --profile full-en ) 2>&1 | tee $R/full-en_build.log
uv run startorch verify-index --profile full-en
uv run python $R/same_lookup.py full-en
uv run python $R/diff_postings.py /data/scholar_rank/posting/full-en-cached/posting \
    /data/scholar_rank/posting/full-en/posting             # "47 of 47 posting files identical"
```

- **If posting files differ,** `diff_postings.py` lists, per file, how many bytes differ and the first regions,
  each named by the term and block it falls in, plus files present on one side only. Keep `full-en-cached/` and
  bring the output back before going on. A changed file size shifts every later byte, so only that file's first
  region is meaningful.
- **Keep the log small:** DuckDB's progress bar can make it very large. To record the time, read the last lines with
  `tail -c 500`, or run `time` without `tee`.
- **Result (2026-11-27, reported by the user; the verifier was rerun on 2026-11-28):** all step 4 checks pass. The
  index is valid (24,698,967 terms, 93,937,047 blocks, 47 posting files), the new lookup lists the same raw ids in
  the same order, and the old and new posting files are identical. So the rollback copy is valid.
- **Build time: about 68 minutes,** worked out from file times because the log was not kept:

  | Stage | Time |
  |---|---|
  | Scan and sort ids | under a minute (estimate: the whole lookup stage took 30 s when last timed) |
  | Write the lookup | 27 s |
  | Tokenize (202 files) | 34 min |
  | SPIMI (202 partial blocks) | 20.5 min |
  | Merge, lengths and metadata | 12 min |

**5. Measure** (§5.3), on the workstation now and on the OptiPlex later:

```bash
uv run python .tmp/lexical_baseline/engine_profile.py all --out .tmp/lexical_baseline/format3
uv run python .tmp/lexical_baseline/compare_top10.py .tmp/lexical_baseline/format2 .tmp/lexical_baseline/format3
```

The first command records load time, heap and latency for format 3, the same way as §5.4. The second compares
every saved top 10, full-en included, against format 2's. Then run a handful of full-en queries through the site.

- **Result (2026-11-27):** all 2,000 saved top 10s are identical to format 2's, in the same order: 1,000 from
  msmarco and 200 from each of the five full-en sets. Speed and memory are in §5.5. Searching through the site and
  measuring on the OptiPlex are still to do.

**6. Clean up,** once everything above checks out:

```bash
for d in /data/scholar_rank/benchmark/msmarco /data/scholar_rank/posting/math-en /data/scholar_rank/posting/full-en; do
  rm -f $d/posting/{block_meta.bin,doc_len_list.bin,doc_len_meta.bin} $d/lookup/doc_id_lookup.bin
done
```

Delete `msmarco-cached/` once msmarco checks out. Keep `full-en-cached/` until format 3 has served for a while
(for example, until `lexical-opt` is merged and the deployment uses it), then delete it.

**Rolling back.** Check out the commit before the rewrite (`eda0cda`, also `main`) in a separate worktree, build
its `.so`, and copy `<profile>-cached/posting/*` and `<profile>-cached/lookup/doc_id_lookup.bin` back into the
profile's folder. The old engine reads only those files, and ignores the format 3 files. math-en has no copy:
rebuild it on the old commit in minutes.

**An optional `build-index` command,** for later. It would run only `build_index` from an existing token stream,
which skips the tokenizer when only the index format changes. If added, it must check its inputs **before
deleting anything**: fail if the token stream folder is missing, or has no `token_*.bin` files. Otherwise a wrong
path would delete the current index and then fail.

## 4. Change B: the doc-id lookup

**The problem.** `doc_id_lookup.bin` stores 12-byte records: an `int64` raw id, then an **`int32`** `mapped_id`
([`doc_id_lookup.py`](../python/src/startorch/lexical/doc_id_lookup.py)). A signed 32-bit value tops out at
2,147,483,647, only 4.2 times the whole OpenAlex snapshot (510.4M works). That is the nearest overflow limit in the
system, and `np.arange(..., dtype=np.int32)` would wrap past it silently. The C++ engine never reads this file;
only Python does.

**The fix: drop the column.** A record's `mapped_id` is always its own position in the file. That is how the
tokenizer builds it, and a sample of every 1,000th record of the full-en lookup confirms it. So the file becomes
just the sorted raw ids, one `int64` each, and a document's mapped id is its position.

| | Now | After |
|---|---|---|
| Record | `int64` raw id + `int32` mapped id, 12 bytes | `int64` raw id, 8 bytes |
| full-en file | 3.87 GiB | 2.58 GiB |
| Largest mapped id | 2,147,483,647 | Limited only by file size |
| Raw id → mapped id | Copies the raw-id column (2.8 GB) into memory on first use | Binary search directly on the mapped file, no copy |

**Changes, all in Python:**

- **The tokenizer writes the new format directly.** In `build_doc_id_lookup`, the record writer becomes the raw
  ids themselves, after a header. It already checks that they are unique and sorted.
- **`doc_id_lookup.py`** defines the new layout. `raw_ids(mapped)` indexes the array; `mapped_ids(raw)` runs
  `np.searchsorted` on the mapped file itself. `Searcher` only calls `raw_ids`, which keeps its signature.
- **A new file name and a header:** `doc_ids.bin`, set by `[files] lookup` in `project-config.toml`. The old and
  new formats can have sizes divisible by both 8 and 12, so the size alone cannot tell them apart. As built
  (lookup format version 2; format 1 is the old headerless file):

  | Bytes | Field |
  |---|---|
  | 0–3 | magic `STDI` |
  | 4–7 | version, `uint32`, 2 |
  | 8–11 | element size, `uint32`, 8 |
  | 12–15 | reserved, 0 |
  | 16–23 | count, `uint64` |
  | 24 onward | count `int64` raw ids, strictly increasing |

- **`LookupWriter`** in `doc_id_lookup.py` writes it: it checks that the ids are strictly increasing, across
  batches too, and that their number matches the count. It writes under a temporary name and renames only on
  success, so a failed build never leaves a lookup that looks valid, and never replaces a good one.
- **No converter.** Existing lookups are regenerated by rerunning the tokenizer (§3.7). The lookup and the token
  stream then come from the same run, so they agree by construction.

PageRank also relies on this layout: its per-document scores are stored by mapped id, which is the position in
this file.

## 5. Verification

### 5.1 The test suite, before any real rebuild

Everything below passes on fixture indexes before §3.7 starts.

- **Existing tests,** ported to version 3: `ctest`, including the ThreadSanitizer run of
  `QueryEngineConcurrencyTest`, and `uv run pytest`.
- **Writers:**
  - a small index built end to end with `build_index`, then searched, with known results;
  - terms come out in byte order, including non-ASCII terms;
  - the sentinel record, and `first_block` across terms;
  - a document with no tokens has length 0;
  - a document longer than 65,535 tokens fails the build;
  - a term out of order fails the build.
- **Readers and the engine:**
  - an unknown term, the first and last term in sorted order, and the term with the most blocks;
  - a folder without `metadata.bin`, a wrong format version, a wrong header, a wrong element size, or a
    truncated file each fail at load with a clear error;
  - searches return the same results as an exhaustive search on the fixture.
- **The lookup:**
  - the tokenizer writes the new format, and `DocIdLookup` round-trips every id;
  - the old format is rejected with a clear error;
  - an unknown raw id raises `KeyError`, as today.
- **The verifier** reports a correct fixture as valid, and catches each deliberately broken fixture.

### 5.2 The verifier

A separate check of a finished index, run after every build and after every copy to another machine, such as
the OptiPlex. It checks:

- every file's size matches its header and the counts in `metadata.bin`;
- terms are strictly increasing in byte order;
- `first_block` never decreases, and the sentinel equals the total block count;
- within each term, block doc ids increase, and all are below `N`;
- every address lies within its posting file's size;
- each `term_ub` is at least every block bound of its term;
- the document-length count equals `N`.

**As built** (phase 6): `startorch verify-index --profile <name>`, backed by `startorch_cpp.verify_index`
([`index_verifier.h`](../cpp/include/startorch/lexical/index_verifier.h)) and
[`verify.py`](../python/src/startorch/lexical/verify.py). It exits with 1 if any check fails. It never raises for a
broken index: each check counts its failing terms and describes the first 10. One sequential pass over the term and
block arrays; the posting files' contents are not read. Beyond the list above, it also checks:
- term strings are contiguous and non-empty;
- the first term starts at block 0, and each term's block count fits its document count and `block_size` (the
  cursor relies on this to know where a block ends);
- every block's first document has a nonzero length;
- **postings tile each posting file exactly:** each term starts where the previous term in its file ended, from
  byte 0 to the file's end, so stray or missing bytes are caught, not only addresses outside the file;
- every bound is finite and not negative;
- **the doc-id lookup** (Python side) opens and holds at least `N` documents, which catches a lookup copied from
  another build.

### 5.3 After each rebuild

- The verifier passes.
- `uv run pytest` passes against the rebuilt msmarco index.
- **MS MARCO quality:** MRR@10 stays at about 0.19248, and Recall@1000 at about 0.8778. The scoring arithmetic
  does not change, so any real drop points to a bug.
- A handful of full-en queries return sensible results through the site.
- **Measure, on the OptiPlex itself:**
  - `RssAnon` (heap) and `RssFile` (mapped files) from `/proc/self/status`, after the load and after a query set;
  - load time;
  - first-query (cold) and repeated (warm) latency. To get a cold cache without rebooting, evict the files with
    `vmtouch -e`, or run `echo 3 > /proc/sys/vm/drop_caches` as root.

A strict old-versus-new comparison is not required.

### 5.4 Baseline: format 2, measured 2026-11-26

Measured on the workstation (Core Ultra 7 255HX, 30 GB, NVMe) at commit `eda0cda`, before any change, with the
one-off script `python/.tmp/lexical_baseline/engine_profile.py`. Raw results are next to it, in `format2/`. Rerun
the same script after the rebuild for the format 3 numbers.

**Method.** Each query set runs in its own process: evict the index files from the page cache
(`posix_fadvise`), load the `Searcher`, tokenize the queries, evict again, then one cold pass at k=10, three warm
passes at k=10 and three at k=100. Latency is the C++ search time; warm figures are the median of the three
passes. msmarco uses the first 1,000 dev queries; each full-en set uses its first 200 queries.

**Loading full-en** (five samples): 14.2 to 15.0 s; heap (`RssAnon`) 6.65 GiB afterwards; peak (`VmHWM`)
8.74 GiB. msmarco: 0.5 s, 0.35 GiB.

| Query set | Cold k=10 p50 / p95 | Warm k=10 p50 / p95 / p99 | Warm k=100 p50 / p95 / p99 | Posting pages mapped at the end |
|---|---|---|---|---|
| msmarco, dev | 2.45 / 18.2 ms | 1.91 / 16.8 / 35.8 ms | 3.77 / 27.2 / 53.1 ms | 0.76 GiB |
| full-en, short random | 3.16 / 6.2 ms | 0.00 / 0.0 / 0.2 ms | 0.01 / 0.1 / 0.2 ms | 0.18 GiB |
| full-en, random | 4.96 / 11.8 ms | 0.01 / 0.2 / 0.4 ms | 0.01 / 0.2 / 1.1 ms | 0.57 GiB |
| full-en, rare | 3.52 / 10.0 ms | 0.00 / 0.0 / 0.0 ms | 0.01 / 0.0 / 0.0 ms | 0.25 GiB |
| full-en, common | 7.82 / 19.3 ms | 0.92 / 6.2 / 14.6 ms | 1.88 / 8.4 / 20.0 ms | 1.03 GiB |
| full-en, very common | 778 / 1,881 ms | 766 / 1,819 / 2,425 ms | 843 / 2,007 / 3,001 ms | 15.5 GiB |

What the numbers say:
- **The random and rare sets are lookup-bound.** Their terms mostly appear in one document, so a warm search
  takes microseconds, and a cold one costs 3 to 5 ms of page faults. These are the sets most sensitive to
  Change A, which moves term lookup from a heap hash table to memory-mapped files.
- **The very common set is posting-bound.** It needs 0.77 s at p50 and up to 3.9 s, and its 200 queries map
  15.5 GiB of posting pages, about as much as the OptiPlex's whole RAM. Change A does not change the posting
  files, so this set should barely move. It also shows why the memory cap needs measuring (§7): a workload of very
  common terms cannot keep its working set in RAM on a 16 GB machine.
- **Cold searches today are cheap,** because the term map and lengths are already in the heap; only posting and
  lookup pages fault in. After Change A, the term dictionary, block arrays and lengths fault in too.

### 5.5 Results: format 3, measured 2026-11-27

The same script, method, machine and queries as §5.4, at commit `f5476e2`. Raw results are in `format3/`, next to the
baseline. One run of each, on different days, so small differences may be noise. **Every top 10 is identical to
format 2's (2,000 queries).**

**Loading full-en:** 17 to 32 ms (was 14.2 to 15.0 s). Heap (`RssAnon`, whole process) is 0.06 to 0.10 GiB after the
load (was 6.65 GiB), and 0.14 to 0.17 GiB after every pass. msmarco: 35 ms, 0.05 GiB.

| Query set | Cold k=10 p50 / p95 | Warm k=10 p50 / p95 / p99 | Warm k=100 p50 / p95 / p99 | Mapped pages at the end (`RssFile`) |
|---|---|---|---|---|
| msmarco, dev | 2.41 / 17.8 ms | 1.86 / 15.2 / 31.2 ms | 3.57 / 23.0 / 42.9 ms | 0.85 GiB |
| full-en, short random | 4.85 / 35.9 ms | 0.01 / 0.0 / 0.2 ms | 0.01 / 0.1 / 0.3 ms | 0.96 GiB |
| full-en, random | 5.71 / 30.4 ms | 0.03 / 0.2 / 0.6 ms | 0.04 / 0.3 / 1.5 ms | 1.82 GiB |
| full-en, rare | 8.48 / 39.9 ms | 0.02 / 0.0 / 0.0 ms | 0.02 / 0.0 / 0.0 ms | 0.91 GiB |
| full-en, common | 9.58 / 38.1 ms | 0.83 / 4.7 / 12.4 ms | 1.58 / 6.7 / 16.3 ms | 2.06 GiB |
| full-en, very common | 577 / 1,296 ms | 530 / 1,232 / 1,803 ms | 569 / 1,360 / 2,143 ms | 17.1 GiB |

What changed:
- **Warm searches are as fast or faster where they take real time.** At k=10, the median is 9% lower on the common
  set and 31% lower on the very common set (its slowest query went from 3.9 s to 2.6 s). We expected the very common
  set to barely change. A likely reason is the smaller length table (16-bit instead of 32-bit), which is read for
  every scored document, but this has not been tested separately.
- **Warm lookups cost a little more.** The rare set's median went from 4 to 20 µs: a binary search in mapped files is
  slower than a hash table in the heap. At this size, it does not matter to users.
- **Cold full-en searches are slower, mainly in the tail,** except on the very common set. This is the main
  trade-off. At k=10, p95 went from 6 to 36 ms on the short random set, 12 to 30 ms on random, 10 to 40 ms on rare,
  and 19 to 38 ms on common. The slowest cold common query went from 89 to 301 ms. A cold search must now also read
  the dictionary, block arrays and lengths from disk. This is on NVMe; on a slower drive, the cost will be higher.
- **Read-ahead may be adding to this.** After all passes, the OS had cached 2.5 to 3.1 GiB more index data than with
  format 2 on the three lookup-bound sets, but the process had mapped only 0.7 to 1.3 GiB more. Kernel read-ahead
  is a possible cause. Testing `MADV_RANDOM` on the dictionary and block files is planned for when the OptiPlex arrives (§8.1).

### 5.6 Memory limits, measured 2026-11-28

How much memory full-en needs before searches slow down. Each run used a new process in its own cgroup, with a fixed
`MemoryMax` and no swap, so cached index pages count toward the limit, as in Docker. The method is the same as §5.4.
The script is `python/.tmp/lexical_baseline/run_caps.sh`, with results in `caps/`. Each limit was tested once, on the
workstation's NVMe drive. The random and common sets use 200 queries. The very common set uses only 20, to keep the
test short. All 19 runs finished with no out-of-memory kills, and their top 10s match the unlimited runs.

| Limit | Random, warm k=10 p50 / p95 | Common, warm k=10 p50 / p95 | Very common (20), warm k=10 p50 / p95 |
|---|---|---|---|
| None | 0.02 / 0.1 ms | 0.80 / 4.6 ms | 700 / 1,161 ms |
| 12 GiB | not run | not run | 691 / 1,151 ms |
| 8 GiB | not run | not run | 708 / 1,173 ms |
| **6 GiB** | **0.02 / 0.1 ms** | **0.79 / 4.7 ms** | **717 / 1,239 ms** |
| 4 GiB | 0.02 / 0.2 ms | 9.81 / 26.4 ms | 683 / 1,136 ms |
| 3 GiB | 15.4 / 30.6 ms | 37.1 / 63.2 ms | 996 / 1,539 ms |
| 2 GiB | 27.1 / 57.3 ms | 32.5 / 54.9 ms | 1,094 / 1,758 ms |
| 1 GiB | 27.3 / 87.3 ms | 58.7 / 107.3 ms | not run |

- **6 GiB is the smallest tested limit with no clear slowdown in warm searches** on these sets. Cold searches are
  a little slower (random p50 is 8.9 ms, compared with 6.3 ms). At 4 GiB, the common set slows down in the k=10
  passes, but is back to normal in the k=100 passes that follow. At 3 GiB and below, every set is slower.
- **Too little memory slowed searches but did not crash them.** The heap stayed under 0.2 GiB. The kernel drops
  cached index pages and reads them again when needed.
- **The sets need more cache than the pages they map.** Without a limit, the common set maps 2.1 GiB but leaves
  8.9 GiB of index files cached; random maps 1.8 GiB and leaves 8.1 GiB. This also points to read-ahead, but does not
  prove it. If `MADV_RANDOM` reduces it, a lower limit may be enough.
- **What this does not cover:** the API server, searches running at the same time, the OptiPlex's drive, and a wider
  mix of queries. The 20 very common queries map only 3.5 GiB, but all 200 map 17 GiB (§5.5). No limit on a 16 GB
  machine can keep all of that in memory.

## 6. Trade-offs

- **The first query after a start is slower.** Its dictionary and block pages come from disk. Later queries get
  faster as more pages are cached. On a SATA drive this costs more than on NVMe. Measured on NVMe: the cold p95
  at k=10 on full-en is about 2 to 6 times higher than in format 2, except on the very common set (§5.5).
- **Cold pages under pressure.** When other projects need memory, the kernel may drop dictionary pages, and the
  next lookup reads them again. That is the intended behavior: a slower query instead of an out-of-memory kill.
- **Container memory accounting.** Mapped file pages count toward the container's `mem_limit`, but they are
  reclaimable. After this change, the limit only has to cover the small heap plus a working set, so it can drop
  well below today's 10g.
- **64-bit costs disk, not RAM.** It adds about 1.1 GiB of files compared with 32-bit fields, and doubles the
  bytes a query reads from the doc-id and address arrays. For the most common term, that is still about 42 MB.
- **Every index must be rebuilt,** tokenizer included. full-en takes about 68 minutes on the workstation.
- **Rollback needs the copy.** The new engine cannot read the old format. The copy in `posting/full-en-cached/`
  plus the previous commit is the way back.

## 7. Implementation plan

Agreed 2026-11-26. All work is on the `lexical-opt` branch. Claude implements each phase; the user reviews and
commits it before the next phase starts.

**Every phase ends with:** `ctest` and `uv run pytest` green, the `.so` rebuilt, and a short summary of what
changed, for the user to review and commit.

**Baseline before phase 1:** `ctest` 198/198, `uv run pytest` 94 passed (2026-11-26).

**Progress.**
- **Phase 1: implemented 2026-11-26, awaiting review.** `ctest` 200/200, `uv run pytest` 151 passed (57 new
  fixture tests). Format 2 is unchanged, and the msmarco `index` tests still pass against `/data`. Committed as
  `596b95f`.
- **Phase 2: implemented 2026-11-26, awaiting review.** `uv run pytest` 146 passed and 20 skipped: the msmarco
  `index` tests skip until msmarco is rebuilt, because its lookup is now `doc_ids.bin`. `ctest` 200/200, with
  no C++ change. Committed as `cf2a1a7`.
- **Phase 3: implemented 2026-11-26, awaiting review.** `ctest` 216/216 (16 new), `uv run pytest` 147 passed, 20
  skipped.
  - **Both formats are written during phases 3 and 4.** The build writes the six format 3 files next to format 2's
    `block_meta.bin` and `doc_len_list.bin`, because the engine reads format 2 until phase 4. `metadata.bin` is
    already version 3; the engine reads it and checks its `N` against the format 2 lengths. Phase 5 deletes the
    format 2 writers.
  - **The order check found invalid test fixtures.** `query_engine_tests.cpp` wrote partial blocks with terms out
    of order, which real SPIMI output never has and the merge cannot handle. Its helper now sorts them.
  - Committed as `94a0b33`.
- **Phase 4: implemented 2026-11-26, awaiting review.** `ctest` 241/241 (25 new), `uv run pytest` 147 passed, 20
  skipped. The concurrency and reader tests are clean under ThreadSanitizer.
  - **`IndexReader`** (`index_reader.h/.cpp`) maps the six data files and the posting files. At load it checks
    every header and count against `metadata.bin`, and the sentinel; `find_term` checks the one record it returns
    (block range, posting file, addresses, string range). The engine reads format 3 only, and `read_term_df_mapping`
    moved here (now a stable sort: equal-df terms stay in byte order, so the output is reproducible).
  - **The last posting file can be empty:** the merge starts a new file after writing a term, so a split right
    after the last term leaves an empty file. The reader allows it, and rejects any term that points into it. The
    split logic is unchanged, because changing it would change the posting files.
  - **Checked on real data, without touching `/data`:** MS MARCO built as format 3 into `python/.tmp/phase4_check/`
    from the existing token stream (42 s). All 1,000 dev queries return the same top 10 as the format 2 baseline
    (§5.4), in the same order. It loads in 30 ms (format 2: 0.5 s), and after the queries the whole process holds
    0.09 GiB of heap. Both posting files are byte-identical to `/data`'s, which the rollback copy relies on.
  - Committed as `16dc4ce`.
- **Phase 5: implemented 2026-11-26, awaiting review.** `ctest` 235/235, `uv run pytest` 147 passed, 20 skipped.
  Format 2 is gone: the build writes only format 3, and nothing reads format 2.
  - **Deleted:** `write_block_meta_file`, `read_block_meta_file`, `load_index` and `IndexMeta`, the
    `merge_inverted_blocks` wrappers (they loaded lengths from format 2 files), `construct_doc_len_list` (the
    separate pass), `DocLenCounter::write`, the `doc_len_list.bin`/`doc_len_meta.bin` readers and writers, the
    `BLOCK_META`, `DOC_LEN_LIST` and `DOC_LEN_META` names (and their bindings and stub entries), and `io_bench`'s
    `doclen` and `blockmeta` modes.
  - **`term_meta_mapping` is gone.** The merge reuses one `TermMeta` for every term and hands it to `IndexWriter`
    the moment the term is written, so the build no longer holds every term's metadata until the end.
  - **`DocLenCounter`** now lives alone in the header-only `doc_len_counter.h` (renamed from
    `construct_doc_len_list.h`; the `.cpp` was deleted).
  - **Tests:** the merge tests call `merge_partial_blocks` with lengths in memory and read terms back through
    `IndexReader`. The format 2 comparison became `IndexFilesMatchAnIndependentMergeOfThePartialBlocks`, which
    parses the raw files and checks them against a merge done in the test (postings, block bounds recomputed with
    `calc_BM25`, addresses, lengths). `BuildIndexTest.WritesExactlyTheIndexFiles` checks the folder holds exactly
    the format 3 files. The length-counting regressions moved to `doc_len_counter_tests.cpp`, counting through the
    SPIMI pass, plus a new test where the memory limit cuts the stream mid-document.
  - **Checked on real data:** MS MARCO rebuilt into `python/.tmp` from its existing token stream (41 s, peak RSS
    1.28 GiB): all 10 index files byte-identical to the phase 4 build, and no format 2 file written.
  - Committed by the user.
- **Phase 6: implemented 2026-11-26, awaiting review.** `ctest` 255/255 (20 new), `uv run pytest` 157 passed, 20
  skipped (10 new). The verifier and reader tests are clean under AddressSanitizer and UndefinedBehaviorSanitizer.
  - **What it checks:** §5.2, plus the additions listed there under "As built".
  - **`IndexReader` gained read-only accessors** for the whole arrays (`term_bytes`, `sentinel`,
    `every_block_doc_id`, `every_block_addr`, `every_block_ub`) and `posting_file_size`; searches still use the
    per-term ones.
  - **Tests:** a valid index built by `build_index` passes, as does one whose last posting file is empty; then one
    copy broken per check, each patched on disk, asserting that only that check fails and by how much. A garbage
    test overwrites every record with `0xFF` bytes and checks the verifier reports it without crashing. Python tests
    cover the binding, the lookup check, the summary and the command's exit code on copies of the fixture index.
  - **Checked on real data:** the format 3 MS MARCO index in `python/.tmp/phase4_check/` passes every check in
    0.1 s (3.0M blocks).
  - Committed as `00fc442`.
- **Phase 7: in progress (2026-11-27).**
  - **Done:** `retrieval_engine.md` §2.2.2 and `algorithm_design.md` describe format 3, and the README's tree is
    current. The rebuild runbook is §3.7, with three read-only helpers in `python/.tmp/`: `rebuild/same_lookup.py`
    checks that a new lookup lists the old raw ids in the same order, `rebuild/diff_postings.py` compares the old
    and new posting files and names the term and block of each difference, and `lexical_baseline/compare_top10.py`
    compares the top-10s that the baseline script saved, full-en included.
  - **Done after the rebuild (2026-11-28):** the format 3 results (§5.5), the memory-limit tests (§5.6), and the
    figures in the README and `deployment.md`. `bmw_technical_report.md` describes the format 2 benchmark and is left
    to its author.
  - **Deferred until the OptiPlex arrives (user's decision, 2026-11-28):** the `MADV_RANDOM` test and the per-machine
    memory limit (§8.1), along with measuring and deploying there. `compose.yaml` stays at 12g: the live demo still
    runs format 2, which needs 8.7 GiB to load.
  - **msmarco, math-en and full-en rebuilt by the user (2026-11-27);** results in §3.7, steps 2 to 5, and in §5.5.
  - **Stale-file audit (2026-11-27),** after a question about leftover posting files. Fixed before full-en:
    - `build_index` removed none of an earlier index's files, so a rebuild with fewer posting files left the extra
      ones behind, unnoticed by the verifier and the searches, and an interrupted rebuild kept the old
      `metadata.bin` next to half-written files. It now removes `metadata.bin`/`.txt` first, then the posting files
      and the six data files, and only after checking that the token stream exists.
    - `PostingBuilder.build()` now removes the metadata before the tokenizer replaces the lookup. Otherwise a build
      failing after that point left the old index loadable with a new lookup, which after a corpus change maps
      doc ids to the wrong documents.
    - SPIMI read every `.bin` in the token folder, and the merge every `.bin` in the partial folder, while the
      build deleted only `token_*`/`block_*`. Each now reads only its own prefix. `build_index` also refuses a
      partial folder that is the index folder, where `block_*.bin` would match the three block files.
    - Tests: six in `BuildIndexTest` (five of them fail on the old code), and `test_build_posting.py` (two, the
      first fails without the Python change). `ctest` 261/261, `uv run pytest` 179 passed.
    - Noted, not fixed: `gen-works-subset` and `ingest` keep files a re-run does not write
      (`data_pipeline.md`, "Known issues"). Partial blocks stay after a successful build (53 GB on full-en).

| Phase | What | Main files | Tests added or changed |
|---|---|---|---|
| **1. Types and an end-to-end fixture** | `index_types.h`; widen `doc_count`, `df_t`, `min_df`, `get_doc_count()` and the `int` block indexes. No format change. A tiny corpus that the tests run through the tokenizer, `build_index`, `Searcher` and the API, in a temporary folder. | `index_types.h` (new), `merge_inverted_blocks.h`, `query_engine.h/.cpp`, `python/tests/` | Existing tests unchanged. A test with `N` above 2³² to prove nothing wraps. Fixture-based versions of what the `index` tests cover. A clearer skip message for the `index` tests. |
| **2. Lookup (Change B)** | The new lookup format with a header; the tokenizer writes it; `DocIdLookup` reads it; a new file name in `project-config.toml` | `doc_id_lookup.py`, `tokenizer.py`, `project-config.toml` | Rewrite `test_doc_id_lookup.py`; the old format is rejected; update the golden path in `test_package.py` |
| **3. Writers** | `index_format.h` (magic numbers, file headers, the 40-byte term record, `static_assert`s); an index writer object; the merge streams terms to it; `DocLenCounter` writes `doc_len.bin`; metadata version 3 with the counts | `index_format.h`, `index_writer.h/.cpp` (new), `merge_inverted_blocks.cpp`, `construct_doc_len_list.cpp`, `build_index.cpp`, `file_names.h` | New `index_writer_tests.cpp`: byte order, the sentinel, `first_block`, the 65,535 length limit, an out-of-order term |
| **4. Readers and the engine** | Map the six files and validate them against their headers and `metadata.bin`; binary-search term lookup; `PostingPointer` on spans; port `QueryEngine` and `read_term_df_mapping` | `index_reader.h/.cpp` (new), `query_engine.h/.cpp`, `bindings.cpp`, `startorch_cpp.pyi` | Port `query_engine_tests.cpp`; load failures (no `metadata.bin`, wrong version, header, element size, truncated file); BMW against exhaustive on fixtures; the concurrency test |
| **5. Clean-up** | Port the merge wrapper; delete the old readers and writers and their constants | `merge_inverted_blocks.*`, `construct_doc_len_list.*`, tests | Port `merge_inverted_blocks_tests.cpp` and `construct_doc_len_list_tests.cpp` |
| **6. Verifier** | `verify_index` in C++ (fast over 94M blocks), bound to Python, plus `startorch verify-index --profile` | `index_verifier.cpp` (new), `bindings.cpp`, `cli.py` | One valid fixture, and one broken fixture per check (§5.2) |
| **7. Hand-over** | Update the docs, then the rebuild steps for the user to run (§3.7): the rollback copy, msmarco and its MRR@10, math-en, full-en, the verifier on each | `lexical_opt.md`, `CLAUDE.md` | The `index` tests and MRR@10 after the msmarco rebuild |

**The `index` tests and the fixture.** The `index` tests read the msmarco index under `/data`, and skip when its
metadata or lookup file is missing. From phase 2 on, the lookup file name changes, so they skip until the user
rebuilds msmarco. The fixture from phase 1 covers the same code paths on a tiny index built during the test run,
so that coverage never drops. The skip message says why the tests are skipped.

**About 40% of the work is porting tests.** `merge_inverted_blocks_tests.cpp` and `query_engine_tests.cpp`
reference the old structures about 100 times between them, so phases 4 and 5 are the largest.

**After the rebuild:** deploy by copying the new index folder, then lower `mem_limit` in `compose.yaml`.

**Note: setting the memory cap.** At its `mem_limit`, a container's kernel drops the least recently used clean
file pages and re-reads them from disk when needed. It can never drop heap: without swap, heap over the limit
means an out-of-memory kill. Today the heap (6.7 GiB, 8.7 GiB peak) leaves little room to control. After Change A
nearly all of the engine's memory is file-backed, so the cap becomes a real quota.
- **Measure, don't guess.** Rerun the baseline bench (`python/.tmp/lexical_baseline/engine_profile.py`) and read
  the warm working set: `RssFile` and the cached bytes after the warm passes. On the OptiPlex, try a few limits,
  for example 3, 4 and 6 GiB, and set it a little above the point where warm latency jumps. On the workstation, the
  first slowdown was at 4 GiB, and 6 GiB had no clear effect on warm searches (§5.6).
- **`memswap_limit` equal to `mem_limit`,** as now, so the heap never goes to swap.
- **`mem_reservation`** of 1 to 2 GiB (cgroup v2's `memory.low`), so the kernel reclaims from Startorch last when
  other projects on the box need memory.

## 8. Open questions

### 8.1 When the OptiPlex arrives

Deferred on 2026-11-28, because the results depend on its drive and memory. Nothing has been changed for either
item. Do them in this order, because the first may change the limit we need.

1. **Test `MADV_RANDOM`.** It turns off read-ahead for a mapped file. It does not need a rebuild.
   - **Why:** format 3's cold searches are usually slower (§5.5), and far more of the index is cached than mapped. For
     example, the common set maps 2.1 GiB but leaves 8.9 GiB cached (§5.6). Read-ahead is a possible cause, not
     confirmed.
   - **How:** apply it only to the dictionary and block files at first, because posting files may benefit from
     read-ahead. Run `engine_profile.py` and `run_caps.sh` with and without it, on the same machine. Compare cold
     and warm latency, cached data, and the lowest memory limit that does not slow warm searches. Keep it only if it
     helps overall.
2. **Set the memory limit for each machine.** In `compose.yaml`, use these two lines so that each machine
   can set `MEM_LIMIT` in its `.env`:

   ```yaml
   mem_limit: ${MEM_LIMIT:-12g}
   memswap_limit: ${MEM_LIMIT:-12g}
   ```

   - **Keep 12g as the default** while any machine runs format 2, which peaks at 8.7 GiB while loading.
   - **Start with `MEM_LIMIT=6g` on the OptiPlex.** It was the lowest limit tested on the workstation that had no
     clear effect on warm searches (§5.6). Choose the final value on the OptiPlex, with the API running and up to 4
     searches at once. Also consider `mem_reservation` (§7, "Note: setting the memory cap").

### 8.2 Other questions

- **Binary search or an on-disk hash** for term lookup. Decide by measuring cold lookups on the OptiPlex (§3.4).
- **Inline single-block terms.** 98.5% of terms have one block. Storing that block inside the term record would
  save one page fault per such term. It also makes the record larger and the code less uniform. Measure first.
- **Drop terms that appear in only one document** (17.2M, 69.6% of terms). That would shrink the dictionary by
  more than two thirds, but it changes results for queries that use those terms, so the change is no longer
  lossless. Not part of this plan.
- **The optional `build-index` command** (§3.7): add it when an index-only rebuild is first needed.
