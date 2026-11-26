# Lexical engine optimization

Two changes to the lexical side, planned together:

- **A. Index metadata out of the heap.** The query engine stops parsing its term metadata and document lengths
  into the heap. It serves them straight from flat, memory-mapped files instead, with 64-bit ids, counts and
  addresses.
- **B. The doc-id lookup without a signed 32-bit column.** The lookup drops its `mapped_id` column, which is the
  nearest overflow limit in the system.

Status: proposed, not started. Written 2026-11-24, updated 2026-11-26. All counts below were measured on the
full-en index (345,897,793 documents). Sizes marked "estimate" are not measured yet.

**Why now.** Startorch is moving to a self-hosted Dell OptiPlex 7060 Micro: 16 GB of RAM, shared with other
projects. Today the engine holds 6.7 GiB of heap for as long as it runs, and peaks at 8.7 GiB while loading. On
a shared 16 GB machine that leaves about 7 GiB for everything else, including the page cache that the 44 GiB of
posting files depend on.

---

## 1. Summary

| | Now (measured) | After (estimate) |
|---|---|---|
| Heap held while serving | 6.7 GiB | well under 1 GiB |
| Peak while loading | 8.7 GiB | about the same as serving |
| Load time | 14 to 16 s | about 1 s: files are mapped, not parsed |
| Term and block metadata | 5.3 GiB of heap | 2.87 GiB of files, paged in on demand |
| Document lengths | 1.29 GiB of heap | 0.64 GiB file, paged in on demand |
| Doc-id lookup | 3.87 GiB file, signed 32-bit `mapped_id` | 2.58 GiB file, no `mapped_id` column |
| Posting files (44.4 GiB) | memory-mapped | unchanged |
| Search results | — | identical, down to the float score |

The posting files do not change. So change A is a converter plus engine changes, not a full index rebuild.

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

A term's block count is the next record's `first_block` minus its own, so it is not stored. Add one sentinel
record at the end to make that work for the last term.

**Blocks as three arrays, not one array of structs.**
- **No padding.** A struct of two 8-byte values and a `float` pads to 24 bytes. Three arrays use 20 bytes per
  block, which saves 0.35 GiB.
- **Better locality.** Finding the next block searches only the doc-id array, and the block-max check reads only
  the bounds. Each touches only the bytes it needs, so a page holds more of the values a query actually reads.

**Document lengths** (`doc_len.bin`): one length per document id, 0 for the 196,626 documents with no tokens.

**Each file gets a small header:** a magic number, the format version, the element size, and the element count.
The engine checks each file's size against its header at load. This catches a truncated copy, which matters now
that the index is copied between machines. The element size also catches a mismatch if a type in
`index_types.h` changes without the files being converted.

Today the same data takes 6.6 GiB of heap. These 3.51 GiB are files, read into RAM only as queries touch them.
For the most common term, the block data a query can touch is about 42 MB.

### 3.3 Two values that must not change

The BM25 scores stay identical only if these match today's values exactly:

- **`N`, the document count for IDF.** Today it is `doc_len_list.size()`, which is the largest document id with
  a length entry, plus 1: **345,897,793**. Store it explicitly in the metadata. Don't recompute it from a file
  size or a count of non-empty documents; both give different numbers.
- **`avgdl`** is already stored in the metadata, and stays as it is.

### 3.4 Term lookup

**Binary search** over the sorted term records: about 25 comparisons for 24.7M terms. The first few levels are
shared by every query, so they stay cached. A cold lookup costs a handful of page faults, which is a few hundred
microseconds on an NVMe drive.

Options, if cold lookups turn out slow on the OptiPlex:

- Keep a sparse index in RAM, for example every 64th term (about 386,000 entries), and binary search only
  within the 64 records it points to.
- Use an on-disk hash table instead of sorting. It is faster to look up but more code to write and to check.

Start with plain binary search and measure.

### 3.5 Engine changes

- **`QueryEngine`** owns the six mappings (with `SafeFileMmap`) and keeps `std::span` views over them. The
  `unordered_map` and both vectors go away.
- **A lookup function** returns a pointer to the term's record, or `nullptr` for an unknown term. It only reads,
  so it is safe to call from several threads, like the rest of the query path.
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

### 3.6 Building version 3 files

1. **A converter** reads today's `block_meta.bin` and `doc_len_list.bin`, and writes the six new files. It sorts
   the 24.7M terms in RAM, which is fine on the workstation. Run it on every existing index: msmarco, math-en and
   full-en.
2. **Later, the merge writes version 3 directly,** and the old reader can go.

**Write the output to a new index folder.** The current index stays as the rollback. The engine finds posting
files next to `metadata.bin`, so the new folder needs them too: copy them, or use **relative** symlinks.
Absolute symlinks break inside the Docker container, which only sees the mounted folder.

**Version check.** Bump `METADATA_FORMAT_VERSION` from 2 to 3. The engine already refuses a mismatched version
with a clear error.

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

- `doc_id_lookup.py` defines the new layout. `raw_ids(mapped)` indexes the array; `mapped_ids(raw)` runs
  `np.searchsorted` on the mapped file itself.
- The tokenizer writes raw ids only. It already checks that they are unique and sorted.
- **Use a new file name and a header,** for example `doc_ids.bin` with a magic number, version and count. The old
  and new formats can have sizes divisible by both 8 and 12, so the size check alone cannot tell them apart. The
  name comes from `[files] lookup` in `project-config.toml`.
- **A converter** reads the old file, checks that **every** `mapped_id` equals its position (not only a
  sample), and writes the new one.

PageRank also relies on this layout: its per-document scores are stored by mapped id, which is the position in
this file.

## 5. Verification

- **Identical results, not just similar.** On msmarco and math-en, the same queries must return the same
  documents in the same order, with the same float scores. The arithmetic does not change: same `N`, same
  `avgdl`, same lengths, same traversal order. Any difference is a bug.
- **MS MARCO quality:** MRR@10 stays at 0.19248.
- **Existing tests:** `ctest`, including the ThreadSanitizer run of `QueryEngineConcurrencyTest`, and
  `uv run pytest`.
- **New tests, change A:**
  - an unknown term, the first and last term in sorted order, and the term with the most blocks;
  - a document with no tokens has length 0;
  - a truncated file, a wrong header, or a wrong element size fails at load with a clear error;
  - a document longer than 65,535 tokens fails the build.
- **New tests, change B:**
  - the converted lookup maps every raw id to the same mapped id as the old one;
  - the old format is rejected with a clear error;
  - an unknown raw id raises `KeyError`, as today.
- **Measure before and after,** on the OptiPlex itself:
  - `RssAnon` (heap) and `RssFile` (mapped files) from `/proc/self/status`, after the load and after a query set;
  - load time;
  - first-query (cold) and repeated (warm) latency. To get a cold cache without rebooting, evict the files with
    `vmtouch -e`, or run `echo 3 > /proc/sys/vm/drop_caches` as root.

## 6. Trade-offs

- **The first query after a start is slower.** Its dictionary and block pages come from disk. Later queries are
  warm. On a SATA drive this costs more than on NVMe.
- **Cold pages under pressure.** When other projects need memory, the kernel may drop dictionary pages, and the
  next lookup reads them again. That is the intended behavior: a slower query instead of an out-of-memory kill.
- **Container memory accounting.** Mapped file pages count toward the container's `mem_limit`, but they are
  reclaimable. After this change, the limit only has to cover the small heap plus a working set, so it can drop
  well below today's 10g.
- **64-bit costs disk, not RAM.** It adds about 1.1 GiB of files compared with 32-bit fields, and doubles the
  bytes a query reads from the doc-id and address arrays. For the most common term, that is still about 42 MB.
- **A format change.** Every index must be converted before the new engine can read it.
- **The merge still uses a lot of RAM.** It builds the full map while writing the index. That runs on the
  workstation, so it is acceptable.

## 7. Order of work

1. Add `index_types.h`, and widen the engine's narrow types (§3.5). Results must not change.
2. Change B: the new lookup format and its converter. It is small, Python only, and independent of the rest.
3. Write the change A converter, and test it on a small fixture index.
4. Change the engine to read version 3 behind the same `QueryEngine` interface.
5. Verify on math-en and msmarco (§5), then on full-en.
6. Make the merge write version 3 directly, and remove the old reader.
7. Deploy: copy the new index folder, then lower `mem_limit` in `compose.yaml`.

## 8. Open questions

- **Binary search or an on-disk hash** for term lookup. Decide by measuring cold lookups on the OptiPlex (§3.4).
- **Inline single-block terms.** 98.5% of terms have one block. Storing that block inside the term record would
  save one page fault per such term. It also makes the record larger and the code less uniform. Measure first.
- **Drop terms that appear in only one document** (17.2M, 69.6% of terms). That would shrink the dictionary by
  more than two thirds, but it changes results for queries that use those terms, so the change is no longer
  lossless. Not part of this plan.
- **`madvise` hints** (`MADV_RANDOM` for the dictionary and blocks). The default read-ahead may help or hurt.
  Measure before setting them.
