"""Shared fixtures for the Python test suite.

Run from python/:

    uv run pytest

Tests marked `index` read the msmarco index under /data (never write to it) and
are skipped when it has not been built, so the rest of the suite runs anywhere.

The fixture index covers the same code paths without /data: a tiny corpus is
tokenized and built by the real pipeline into a temporary folder, once per test
session. Index format changes leave the /data index unreadable until it is
rebuilt; the fixture index is always built by the current code.
"""

import math
import random
from collections import Counter
from dataclasses import dataclass
from pathlib import Path

import pytest

from startorch import PostingBuilder, Profile, Searcher, load_config, profile, read_query_file

MSMARCO = profile("msmarco")
HAS_MSMARCO_INDEX = MSMARCO.meta_path.is_file() and MSMARCO.lookup_file.is_file()


def pytest_collection_modifyitems(config, items):
    """Skips every `index` test when the msmarco index is not built."""
    if HAS_MSMARCO_INDEX:
        return
    skip = pytest.mark.skip(reason=(
        f"the msmarco index is missing or not built in the current format "
        f"(metadata {MSMARCO.meta_path}, lookup {MSMARCO.lookup_file}). Rebuild it with "
        f"`startorch build-posting --profile msmarco`. The fixture-index tests cover the same code paths."
    ))
    for item in items:
        if "index" in item.keywords:
            item.add_marker(skip)


@pytest.fixture(scope="session", autouse=True)
def serve_msmarco():
    """Pins the API to the msmarco profile, whatever STARTORCH_PROFILE says in the shell."""
    from startorch.api import api
    saved = api.PROFILE
    api.PROFILE = "msmarco"
    yield
    api.PROFILE = saved


@pytest.fixture(scope="session")
def searcher():
    """One loaded msmarco Searcher, shared by every test that needs it."""
    s = Searcher(MSMARCO)
    yield s
    s.close()


@pytest.fixture(scope="session")
def msmarco_queries():
    """The first 200 MS MARCO dev queries, as text."""
    return [text for _, text in read_query_file(MSMARCO.query_dir / "queries.dev.small.tsv", 200)]


@pytest.fixture
def anyio_backend():
    """Runs @pytest.mark.anyio tests on asyncio only (trio is not installed)."""
    return "asyncio"


# --- The fixture index -------------------------------------------------------

# Small blocks and posting files, so a term spans several blocks and the index
# spans several posting files, as on the real corpus.
FIXTURE_BUILD = {"k1": 1.2, "b": 0.75, "block_size": 2, "split_size": 64}

FIXTURE_WORDS = [
    "river", "delta", "ocean", "forest", "mountain", "valley", "desert", "island", "glacier", "canyon",
    "harbor", "meadow", "prairie", "volcano", "lagoon", "tundra", "swamp", "reef", "plateau", "basin",
]

# Ids of the documents with no tokens: stopwords only.
FIXTURE_EMPTY_IDS = (2001, 9999)
FIXTURE_RARE_ID = 5000


def fixture_corpus() -> dict[int, str]:
    """Returns the fixture corpus: raw id -> text, the same on every call.

    Raw ids are sparse (100, 107, 114, ...), so mapped ids differ from raw ids.
    Two documents contain only stopwords and get no tokens. One of them has the
    largest raw id, so N (the largest mapped id with tokens, plus 1) is smaller
    than the document count, as on full-en.
    """
    rng = random.Random(7)
    docs = {100 + 7 * i: " ".join(rng.choices(FIXTURE_WORDS, k=rng.randint(3, 12))) for i in range(60)}
    docs[FIXTURE_RARE_ID] = "zeppelin airship history"
    docs[FIXTURE_EMPTY_IDS[0]] = "the and of"
    docs[FIXTURE_EMPTY_IDS[1]] = "of the"
    return docs


def fixture_profile(root: Path, collection: Path) -> Profile:
    """Returns an MS MARCO-kind profile whose index lives under root, laid out like a real one."""
    config = load_config()
    folders = config["folders"]
    return Profile(
        name="fixture",
        kind="msmarco",
        filter=None,
        materialize=False,
        subset_dir=None,
        collection=collection,
        index_root=root,
        lookup_file=root / folders["lookup"] / config["files"]["lookup"],
        token_dir=root / folders["token-stream"],
        posting_dir=root / folders["posting"],
        partial_dir=root / folders["partial"],
        query_dir=root,
        result_dir=root,
        spill_dir=root / "spill",
        build_params=dict(FIXTURE_BUILD),
    )


@dataclass(frozen=True)
class FixtureCorpus:
    """What the fixture tests need to know about the fixture corpus.

    Tests get it from the fixture_corpus_spec fixture: test modules cannot
    import conftest without the type checker flagging it.
    """
    docs: dict[int, str]
    words: list[str]
    build: dict
    empty_ids: tuple[int, ...]
    rare_id: int


@pytest.fixture(scope="session")
def fixture_corpus_spec() -> FixtureCorpus:
    """The fixture corpus and the facts tests check against."""
    return FixtureCorpus(
        docs=fixture_corpus(),
        words=list(FIXTURE_WORDS),
        build=dict(FIXTURE_BUILD),
        empty_ids=FIXTURE_EMPTY_IDS,
        rare_id=FIXTURE_RARE_ID,
    )


@pytest.fixture(scope="session")
def fixture_index(tmp_path_factory) -> Profile:
    """Builds the fixture corpus with the real pipeline, once per session, and returns its profile."""
    root = tmp_path_factory.mktemp("fixture_index")
    collection = root / "collection.tsv"
    docs = fixture_corpus()
    rows = list(docs.items())
    random.Random(11).shuffle(rows)   # file order must not matter
    collection.write_text("".join(f"{raw_id}\t{text}\n" for raw_id, text in rows))
    p = fixture_profile(root, collection)
    PostingBuilder(p).build()
    return p


@pytest.fixture(scope="session")
def fixture_searcher(fixture_index):
    """One loaded Searcher over the fixture index."""
    s = Searcher(fixture_index)
    yield s
    s.close()


@pytest.fixture(scope="session")
def fixture_bm25(fixture_searcher):
    """An independent BM25 over the fixture corpus, computed in Python from its tokens.

    Returns a function: query text -> {raw id: score} for every matching document.
    It follows the engine's definitions: N is the largest mapped id with tokens
    plus 1, avgdl is the mean length over documents with tokens, and a repeated
    query term counts once per repetition.
    """
    docs = fixture_corpus()
    tokenize = fixture_searcher.tokenizer.tokenize_query
    tokens = {raw_id: tokenize(text) for raw_id, text in docs.items()}
    mapped = {raw_id: i for i, raw_id in enumerate(sorted(docs))}
    with_tokens = [raw_id for raw_id in docs if tokens[raw_id]]
    n = max(mapped[raw_id] for raw_id in with_tokens) + 1
    avgdl = sum(len(tokens[raw_id]) for raw_id in with_tokens) / len(with_tokens)
    df = Counter(term for raw_id in with_tokens for term in set(tokens[raw_id]))
    tf = {raw_id: Counter(tokens[raw_id]) for raw_id in with_tokens}
    k1, b = FIXTURE_BUILD["k1"], FIXTURE_BUILD["b"]

    def score(query: str) -> dict[int, float]:
        scores: dict[int, float] = {}
        for term in tokenize(query):
            if term not in df:
                continue
            idf = math.log1p((n - df[term] + 0.5) / (df[term] + 0.5))
            for raw_id in with_tokens:
                f = tf[raw_id][term]
                if f:
                    dl = len(tokens[raw_id])
                    scores[raw_id] = scores.get(raw_id, 0.0) + idf * (k1 + 1) * f / (k1 * ((1 - b) + b * dl / avgdl) + f)
        return scores

    return score
