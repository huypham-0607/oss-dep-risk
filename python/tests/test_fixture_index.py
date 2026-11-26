"""The whole lexical pipeline on the fixture index: tokenize, build, load, search.

The fixture index is built by the current code into a temporary folder (see
conftest.py), so these tests run anywhere and always match the current index
format. They cover what the `index` tests cover on the msmarco index, except the
GIL-release timings, which need a search slow enough to measure.
"""

from concurrent.futures import ThreadPoolExecutor

import pytest

from startorch import DocIdLookup, startorch_cpp

QUERIES = [
    "river",
    "river delta",
    "ocean forest mountain",
    "glacier canyon harbor meadow",
    "volcano lagoon reef tundra swamp",
    "river river delta",                # a repeated term counts twice, in the engine and the reference
    "zeppelin",
    "zeppelin river",
    # Every corpus word at once: the longest query, with the most cursors.
    "river delta ocean forest mountain valley desert island glacier canyon "
    "harbor meadow prairie volcano lagoon tundra swamp reef plateau basin",
]


def test_index_spans_several_posting_files_and_blocks(fixture_index, fixture_corpus_spec):
    assert len(list(fixture_index.posting_dir.glob("posting_*.bin"))) > 1
    dfs = dict(startorch_cpp.read_term_df_mapping(fixture_index.meta_path))
    assert max(dfs.values()) > 3 * fixture_corpus_spec.build["block_size"], "some term should span several blocks"
    assert len(dfs) == len(fixture_corpus_spec.words) + 3, "every fixture word, plus zeppelin, airship and history"


def test_build_writes_index_format_3_files_and_metadata(fixture_index, fixture_corpus_spec):
    names = startorch_cpp.file_names
    for name in (names.TERM_STRINGS, names.TERM_INDEX, names.BLOCK_DOC_IDS, names.BLOCK_ADDRS, names.BLOCK_UBS, names.DOC_LEN):
        assert (fixture_index.posting_dir / name).is_file(), name

    meta = dict(line.split("=", 1) for line in (fixture_index.posting_dir / names.METADATA_TXT).read_text().split())
    assert meta["format_version"] == "3"
    assert int(meta["term_count"]) == len(startorch_cpp.read_term_df_mapping(fixture_index.meta_path))
    # N stops at the last document with tokens: the corpus's largest raw id has none.
    raw_ids = sorted(fixture_corpus_spec.docs)
    last_with_tokens = max(i for i, raw_id in enumerate(raw_ids) if raw_id not in fixture_corpus_spec.empty_ids)
    assert int(meta["n_docs"]) == last_with_tokens + 1 == len(raw_ids) - 1
    assert int(meta["posting_file_count"]) == len(list(fixture_index.posting_dir.glob("posting_*.bin")))


def test_lookup_maps_mapped_ids_to_sorted_raw_ids(fixture_index, fixture_corpus_spec):
    raw_ids = sorted(fixture_corpus_spec.docs)
    lookup = DocIdLookup(fixture_index.lookup_file)
    assert len(lookup) == len(raw_ids)
    assert lookup.raw_ids(range(len(raw_ids))).tolist() == raw_ids
    assert lookup.mapped_ids(raw_ids).tolist() == list(range(len(raw_ids)))


@pytest.mark.parametrize("query", QUERIES)
def test_scores_match_an_independent_bm25(fixture_searcher, fixture_bm25, query):
    expected = fixture_bm25(query)
    hits = dict(fixture_searcher.search(query, 1000).hits)
    assert hits.keys() == expected.keys()
    for raw_id, score in hits.items():
        assert score == pytest.approx(expected[raw_id], rel=1e-5), raw_id


@pytest.mark.parametrize("query", QUERIES)
@pytest.mark.parametrize("k", [1, 3, 10])
def test_block_max_wand_matches_exhaustive(fixture_searcher, query, k):
    # The two paths sum a document's term scores in different orders, so scores
    # can differ in the last float bits.
    pruned = dict(fixture_searcher.search(query, k).hits)
    exhaustive = dict(fixture_searcher.search(query, k, exhaustive=True).hits)
    assert pruned.keys() == exhaustive.keys()
    assert all(abs(pruned[d] - exhaustive[d]) < 1e-4 for d in pruned)


@pytest.mark.parametrize("query", QUERIES)
def test_hits_are_best_first_and_capped_at_k(fixture_searcher, fixture_bm25, query):
    hits = fixture_searcher.search(query, 5).hits
    assert len(hits) == min(5, len(fixture_bm25(query)))
    scores = [score for _, score in hits]
    assert scores == sorted(scores, reverse=True)


def test_rare_word_finds_its_only_document(fixture_searcher, fixture_corpus_spec):
    assert [raw_id for raw_id, _ in fixture_searcher.search("zeppelin", 10).hits] == [fixture_corpus_spec.rare_id]


def test_documents_without_tokens_are_never_returned(fixture_searcher, fixture_corpus_spec):
    for query in QUERIES:
        returned = {raw_id for raw_id, _ in fixture_searcher.search(query, 1000).hits}
        assert not returned & set(fixture_corpus_spec.empty_ids)


def test_stopword_only_and_unknown_queries_have_no_hits(fixture_searcher):
    for query in ["the", "the and of", "!!!", "zzqxjvw", ""]:
        assert fixture_searcher.search(query, 10).hits == []


def test_shared_searcher_is_thread_safe(fixture_searcher):
    queries = QUERIES * 10
    expected = [fixture_searcher.search(q, 100).hits for q in queries]
    with ThreadPoolExecutor(8) as pool:
        for _ in range(3):
            assert list(pool.map(lambda q: fixture_searcher.search(q, 100).hits, queries)) == expected
