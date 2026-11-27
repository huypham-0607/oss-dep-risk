"""verify-index on the fixture index: valid as built, and caught when broken.

The C++ tests break each check one at a time; these cover the Python side: the
binding, the lookup check, the summary and the command's exit code. Broken
indexes are copies of the session fixture, which must stay intact.
"""

import argparse
import dataclasses
import shutil

import numpy as np
import pytest

from startorch import startorch_cpp, verify_profile
from startorch.cli import cmd_verify_index
from startorch.lexical.doc_id_lookup import LookupWriter

CHECK_NAMES = ["files", "term strings", "term order", "block ranges", "block doc ids", "postings", "upper bounds", "lookup"]


@pytest.fixture
def index_copy(fixture_index, tmp_path):
    """A private copy of the fixture's index and lookup, safe to break."""
    posting = tmp_path / "posting"
    lookup = tmp_path / "lookup" / fixture_index.lookup_file.name
    shutil.copytree(fixture_index.posting_dir, posting)
    lookup.parent.mkdir()
    shutil.copy(fixture_index.lookup_file, lookup)
    return dataclasses.replace(fixture_index, posting_dir=posting, lookup_file=lookup)


def test_fixture_index_is_valid(fixture_index):
    result = verify_profile(fixture_index)
    assert result.ok, result.summary()
    assert [check.name for check in result.checks] == CHECK_NAMES
    assert result.report.term_count > 0 and result.report.n_docs > 0
    assert result.summary().endswith("The index is valid.")


def test_binding_reports_every_check(fixture_index):
    report = startorch_cpp.verify_index(fixture_index.meta_path)
    assert report.loaded and report.ok
    assert [check.name for check in report.checks] == CHECK_NAMES[:-1]
    assert all(check.ok and check.failures == 0 and check.examples == [] for check in report.checks)
    assert report.meta_path == fixture_index.meta_path


def test_broken_file_stops_at_the_load(index_copy):
    ubs = index_copy.posting_dir / startorch_cpp.file_names.BLOCK_UBS
    with open(ubs, "r+b") as f:
        f.truncate(ubs.stat().st_size - 4)

    result = verify_profile(index_copy)
    assert not result.ok
    assert not result.report.loaded
    assert [check.name for check in result.checks] == ["files"], "nothing else can be checked"
    summary = result.summary()
    assert "FAILED  files" in summary and startorch_cpp.file_names.BLOCK_UBS in summary
    assert "nothing else was checked" in summary


def test_broken_bound_is_reported_with_an_example(index_copy):
    # The first term record's term_ub (offset 32 in the 40-byte record, after
    # the 16-byte file header) set to -1.
    with open(index_copy.posting_dir / startorch_cpp.file_names.TERM_INDEX, "r+b") as f:
        f.seek(16 + 32)
        f.write(np.float32(-1.0).tobytes())

    result = verify_profile(index_copy)
    assert not result.ok
    failed = [check for check in result.checks if not check.ok]
    assert [check.name for check in failed] == ["upper bounds"]
    assert failed[0].failures == 1 and "term #0" in failed[0].examples[0]
    assert "The index has problems: 1 of 8 checks failed." in result.summary()


def test_lookup_shorter_than_n_fails(index_copy):
    n_docs = verify_profile(index_copy).report.n_docs
    with LookupWriter(index_copy.lookup_file, n_docs - 1) as w:
        w.write(np.arange(n_docs - 1, dtype=np.int64))

    result = verify_profile(index_copy)
    assert [check.name for check in result.checks if not check.ok] == ["lookup"]
    assert "another build" in result.checks[-1].examples[0]


def test_missing_lookup_fails(index_copy):
    index_copy.lookup_file.unlink()
    result = verify_profile(index_copy)
    assert [check.name for check in result.checks if not check.ok] == ["lookup"]


def test_command_exits_nonzero_only_when_something_fails(index_copy, monkeypatch, capsys):
    monkeypatch.setattr("startorch.cli.profile", lambda name: index_copy)
    cmd_verify_index(argparse.Namespace(profile="fixture"))
    assert "The index is valid." in capsys.readouterr().out

    index_copy.lookup_file.unlink()
    with pytest.raises(SystemExit) as exit_info:
        cmd_verify_index(argparse.Namespace(profile="fixture"))
    assert exit_info.value.code == 1
    assert "FAILED  lookup" in capsys.readouterr().out
