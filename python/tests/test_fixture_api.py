"""The HTTP API serving the fixture index: readiness, search results, input validation.

Unlike test_api.py, this needs no index under /data: the API is pointed at the
fixture index built in a temporary folder (see conftest.py).
"""

import time

import pytest
from fastapi.testclient import TestClient

from startorch.api import api


def wait_ready(client: TestClient, timeout: float = 30.0) -> None:
    """Polls /readyz until the background load finishes."""
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if client.get("/api/readyz").status_code == 200:
            return
        time.sleep(0.02)
    raise AssertionError("the index never became ready")


@pytest.fixture
def client(fixture_index, monkeypatch):
    """A client whose app has loaded the fixture index."""
    monkeypatch.setattr(api, "PROFILE", "fixture")
    monkeypatch.setattr(api, "profile", lambda name: fixture_index)
    with TestClient(api.app) as c:   # runs the lifespan: startup, then shutdown at exit
        wait_ready(c)
        yield c


def test_ready_with_the_fixture_profile(client):
    assert client.get("/api/healthz").json() == {"status": "ok"}
    assert client.get("/api/readyz").json() == {"status": "ready", "profile": "fixture"}


def test_search_returns_the_searchers_hits_as_bare_ids(client, fixture_searcher):
    r = client.get("/api/search", params={"query": "river delta", "k": 5})
    assert r.status_code == 200
    body = r.json()
    assert body["corpus"] == "msmarco" and body["k"] == 5
    expected = fixture_searcher.search("river delta", 5).hits
    assert [h["id"] for h in body["hits"]] == [str(raw_id) for raw_id, _ in expected]
    assert [h["score"] for h in body["hits"]] == pytest.approx([score for _, score in expected])


@pytest.mark.parametrize("params", [
    {"query": "river", "k": 0},
    {"query": "river", "k": api.MAX_K + 1},
    {"query": ""},
    {"query": "a" * (api.MAX_QUERY_LENGTH + 1)},
])
def test_invalid_input_is_rejected(client, params):
    assert client.get("/api/search", params=params).status_code == 422
