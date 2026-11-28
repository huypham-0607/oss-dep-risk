"""PostingBuilder over an existing index: the old index stops loading first, and a rebuild leaves no leftovers.

Each test works on a copy of the session fixture's index, which must stay intact.
"""

import dataclasses
import shutil

import pytest

from startorch import PostingBuilder, startorch_cpp, verify_profile

FILES = startorch_cpp.file_names


@pytest.fixture
def built_copy(fixture_index, tmp_path):
    """A profile whose folders are private copies of the fixture's built index, safe to rebuild."""
    root = tmp_path / "index"
    shutil.copytree(fixture_index.index_root, root, ignore=shutil.ignore_patterns("spill"))
    moved = {
        name: root / getattr(fixture_index, name).relative_to(fixture_index.index_root)
        for name in ("lookup_file", "token_dir", "posting_dir", "partial_dir")
    }
    return dataclasses.replace(fixture_index, index_root=root, spill_dir=tmp_path / "spill", **moved)


def test_failed_build_leaves_the_old_index_unloadable(built_copy, monkeypatch):
    """A build that fails in the tokenizer must not leave the old index loadable next to a new lookup."""
    assert verify_profile(built_copy).ok

    def fail(*args, **kwargs):
        raise RuntimeError("tokenizer failed")
    monkeypatch.setattr("startorch.lexical.build_posting.Tokenizer.get_token", fail)

    with pytest.raises(RuntimeError, match="tokenizer failed"):
        PostingBuilder(built_copy).build()
    assert not (built_copy.posting_dir / FILES.METADATA_BIN).exists()
    assert not (built_copy.posting_dir / FILES.METADATA_TXT).exists()
    result = verify_profile(built_copy)
    assert not result.report.loaded and not result.ok


def test_rebuild_over_an_existing_index_equals_the_original(built_copy, fixture_index):
    """Same corpus, same index: every file byte-identical, posting files included, and nothing left over."""
    leftover = built_copy.posting_dir / FILES.posting_file_name(99)
    leftover.write_bytes(b"an earlier build's posting file")

    PostingBuilder(built_copy).build()

    assert not leftover.exists()
    assert verify_profile(built_copy).ok
    original = {p.name: p.read_bytes() for p in fixture_index.posting_dir.iterdir() if p.is_file()}
    rebuilt = {p.name: p.read_bytes() for p in built_copy.posting_dir.iterdir() if p.is_file()}
    assert rebuilt.keys() == original.keys()
    assert [name for name in original if rebuilt[name] != original[name]] == []
