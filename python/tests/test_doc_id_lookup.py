"""The doc-id lookup file: its layout, the writer's guarantees, and the reader's checks."""

import numpy as np
import pytest

from startorch.lexical.doc_id_lookup import (
    HEADER, LOOKUP_FORMAT_VERSION, MAGIC, RAW_ID, DocIdLookup, LookupWriter,
)

RAW = np.array([3, 17, 42, 1000, 2**40], dtype=np.int64)


def write_lookup(path, raw_ids, batches=3):
    """Writes raw_ids as a lookup, split into several batches like the tokenizer does."""
    with LookupWriter(path, len(raw_ids)) as writer:
        for part in np.array_split(raw_ids, batches):
            writer.write(part)


@pytest.fixture
def lookup_path(tmp_path):
    path = tmp_path / "doc_ids.bin"
    write_lookup(path, RAW)
    return path


@pytest.fixture
def lookup(lookup_path):
    return DocIdLookup(lookup_path)


# --- Layout -----------------------------------------------------------------

def test_layout_is_a_header_then_the_sorted_raw_ids(lookup_path):
    # Pinned exactly: other programs (C++ PageRank, for one) will read this file.
    data = lookup_path.read_bytes()
    assert HEADER.size == 24
    assert HEADER.unpack(data[:HEADER.size]) == (MAGIC, LOOKUP_FORMAT_VERSION, 8, 0, len(RAW))
    assert np.frombuffer(data[HEADER.size:], dtype="<i8").tolist() == RAW.tolist()
    assert len(data) == HEADER.size + len(RAW) * RAW_ID.itemsize


# --- Reading ----------------------------------------------------------------

def test_round_trips_raw_and_mapped_ids(lookup):
    assert len(lookup) == len(RAW)
    assert lookup.raw_ids([4, 0, 2]).tolist() == [2**40, 3, 42]
    assert lookup.mapped_ids([42, 3, 2**40]).tolist() == [2, 0, 4]


def test_unknown_raw_id_raises_key_error(lookup):
    with pytest.raises(KeyError):
        lookup.mapped_ids([5])


@pytest.mark.parametrize("mapped", [[len(RAW)], [-1], [0, len(RAW) + 7]])
def test_mapped_id_outside_the_lookup_raises_index_error(lookup, mapped):
    # -1 must not quietly mean "the last document", as numpy indexing would.
    with pytest.raises(IndexError):
        lookup.raw_ids(mapped)


def test_empty_lookup_has_a_header_and_no_ids(tmp_path):
    path = tmp_path / "empty.bin"
    write_lookup(path, np.array([], dtype=np.int64), batches=1)
    lookup = DocIdLookup(path)
    assert len(lookup) == 0
    assert lookup.raw_ids([]).tolist() == []


def test_rejects_the_old_format(tmp_path):
    # Format 1: headerless 12-byte records, raw id then a 32-bit mapped id.
    old = np.empty(len(RAW), dtype=[("raw_id", "<i8"), ("mapped_id", "<i4")])
    old["raw_id"], old["mapped_id"] = RAW, np.arange(len(RAW))
    path = tmp_path / "doc_id_lookup.bin"
    path.write_bytes(old.tobytes())
    with pytest.raises(ValueError, match="Rebuild"):
        DocIdLookup(path)


def test_rejects_an_empty_file(tmp_path):
    path = tmp_path / "empty.bin"
    path.write_bytes(b"")
    with pytest.raises(ValueError):
        DocIdLookup(path)


def test_rejects_another_format_version(lookup_path):
    data = bytearray(lookup_path.read_bytes())
    data[:HEADER.size] = HEADER.pack(MAGIC, LOOKUP_FORMAT_VERSION + 1, RAW_ID.itemsize, 0, len(RAW))
    lookup_path.write_bytes(bytes(data))
    with pytest.raises(ValueError, match="format"):
        DocIdLookup(lookup_path)


def test_rejects_a_truncated_file(lookup_path):
    lookup_path.write_bytes(lookup_path.read_bytes()[:-3])
    with pytest.raises(ValueError, match="truncated"):
        DocIdLookup(lookup_path)


# --- Writing ----------------------------------------------------------------

@pytest.mark.parametrize("batches", [
    [np.array([3, 2])],                           # out of order within a batch
    [np.array([3, 17]), np.array([17, 42])],      # repeated across batches
    [np.array([3, 17]), np.array([10, 42])],      # out of order across batches
    [np.array([3, 3])],                           # repeated within a batch
])
def test_writer_rejects_ids_that_are_not_strictly_increasing(tmp_path, batches):
    path = tmp_path / "doc_ids.bin"
    with pytest.raises(RuntimeError, match="strictly increasing"):
        with LookupWriter(path, sum(len(b) for b in batches)) as writer:
            for batch in batches:
                writer.write(batch)
    assert list(tmp_path.iterdir()) == [], "neither the lookup nor its temporary file is left behind"


def test_writer_rejects_more_ids_than_promised(tmp_path):
    with pytest.raises(RuntimeError, match="more"):
        with LookupWriter(tmp_path / "doc_ids.bin", 2) as writer:
            writer.write(RAW)
    assert list(tmp_path.iterdir()) == []


def test_writer_rejects_fewer_ids_than_promised(tmp_path):
    with pytest.raises(RuntimeError, match="promised"):
        with LookupWriter(tmp_path / "doc_ids.bin", len(RAW) + 1) as writer:
            writer.write(RAW)
    assert list(tmp_path.iterdir()) == []


def test_failed_write_keeps_the_previous_lookup(lookup_path):
    before = lookup_path.read_bytes()
    with pytest.raises(RuntimeError):
        with LookupWriter(lookup_path, 2) as writer:
            writer.write(np.array([9, 1]))
    assert lookup_path.read_bytes() == before
    assert DocIdLookup(lookup_path).raw_ids([0]).tolist() == [3]


def test_writer_creates_missing_folders(tmp_path):
    path = tmp_path / "index" / "lookup" / "doc_ids.bin"
    write_lookup(path, RAW)
    assert len(DocIdLookup(path)) == len(RAW)
