"""The doc-id lookup file: dense mapped id <-> raw id (OpenAlex id, or MS MARCO pid).

Layout (lookup format version 2), little-endian:

    header, 24 bytes:
        magic          4 bytes, b"STDI"
        version        uint32, LOOKUP_FORMAT_VERSION
        element_size   uint32, 8: one int64 raw id
        reserved       uint32, 0
        count          uint64, the number of documents
    body:
        count int64 raw ids, strictly increasing

A document's mapped id is its raw id's position in the body, so the file is a
sorted array and stores no mapped ids at all. Format version 1 (before
2026-11-26) had no header and stored 12-byte records ending in a signed 32-bit
mapped id, which capped the corpus at 2,147,483,647 documents. It is rejected.

This module holds the only definition of the layout: the tokenizer writes the
file with LookupWriter, and everything else reads it with DocIdLookup.

Attributes:
    MAGIC: The first four bytes of every lookup file.
    LOOKUP_FORMAT_VERSION: The format version this code writes and reads.
    HEADER: The header's struct layout.
    RAW_ID: The numpy dtype of one raw id in the body.
"""

import os
import struct

import numpy as np

from pathlib import Path

MAGIC = b"STDI"
LOOKUP_FORMAT_VERSION = 2
HEADER = struct.Struct("<4sIIIQ")
RAW_ID = np.dtype("<i8")


def map_raw_ids(sorted_raw_ids: np.ndarray, raw_ids: np.ndarray) -> np.ndarray:
    """Maps raw ids to mapped ids by binary search over the sorted raw ids.

    Args:
        sorted_raw_ids: Every raw id in the lookup, ascending, so each position
            is that raw id's mapped id.
        raw_ids: The raw ids to map, in any order.

    Returns:
        Each raw id's mapped id, aligned with raw_ids.

    Raises:
        KeyError: If any raw id is not in the lookup.
    """
    mapped = np.searchsorted(sorted_raw_ids, raw_ids)
    found = mapped < len(sorted_raw_ids)
    if not (found.all() and np.array_equal(sorted_raw_ids[mapped], raw_ids)):
        missing = np.asarray(raw_ids)[~found | (sorted_raw_ids[np.minimum(mapped, len(sorted_raw_ids) - 1)] != raw_ids)]
        raise KeyError(f"{len(missing)} raw ids are not in the doc_id lookup, e.g. {missing[:5].tolist()}.")
    return mapped


class LookupWriter:
    """Writes a lookup file, one ascending batch of raw ids at a time.

    The file is written under a temporary name next to path, and renamed into
    place only when close() has seen exactly count strictly increasing ids. A
    failed or interrupted build therefore never leaves a lookup that looks
    valid, and never replaces a good one. Use it as a context manager: leaving
    the block normally closes it, and an exception discards the temporary file.

    Attributes:
        path: Where the finished lookup goes.
        count: How many raw ids the lookup must hold.
    """

    def __init__(self, path: Path, count: int):
        """Starts a lookup of count raw ids at path, creating its folder if needed.

        Args:
            path: Where the finished lookup goes.
            count: How many raw ids will be written.
        """
        self.path = Path(path)
        self.count = count
        self._tmp = self.path.with_name(self.path.name + ".tmp")
        self.path.parent.mkdir(parents=True, exist_ok=True)
        self._file = open(self._tmp, "wb")
        self._file.write(HEADER.pack(MAGIC, LOOKUP_FORMAT_VERSION, RAW_ID.itemsize, 0, count))
        self._written = 0
        self._last: int | None = None

    def write(self, raw_ids: np.ndarray) -> None:
        """Appends a batch of raw ids.

        Args:
            raw_ids: Raw ids, strictly increasing, and greater than every id
                already written.

        Raises:
            RuntimeError: If the ids are not strictly increasing, which also
                rules out duplicates, or there are more than count of them.
        """
        raw = np.ascontiguousarray(raw_ids, dtype=RAW_ID)
        if len(raw) == 0:
            return
        if np.any(raw[1:] <= raw[:-1]) or (self._last is not None and raw[0] <= self._last):
            raise RuntimeError(f"Raw ids for {self.path} are not strictly increasing, so they are unsorted or repeated.")
        if self._written + len(raw) > self.count:
            raise RuntimeError(f"Lookup {self.path} was promised {self.count} raw ids, but got more.")
        self._file.write(raw.tobytes())
        self._written += len(raw)
        self._last = int(raw[-1])

    def close(self) -> None:
        """Finishes the file and renames it into place.

        Raises:
            RuntimeError: If fewer than count raw ids were written. The
                temporary file is removed, and path is left as it was.
        """
        self._file.close()
        if self._written != self.count:
            self._tmp.unlink(missing_ok=True)
            raise RuntimeError(f"Lookup {self.path} got {self._written} raw ids, but was promised {self.count}.")
        os.replace(self._tmp, self.path)

    def abort(self) -> None:
        """Discards the temporary file, leaving path as it was."""
        self._file.close()
        self._tmp.unlink(missing_ok=True)

    def __enter__(self) -> "LookupWriter":
        return self

    def __exit__(self, exc_type, exc, tb) -> None:
        if exc_type is None:
            self.close()
        else:
            self.abort()


class DocIdLookup:
    """Read-only, memory-mapped view of a lookup file.

    Both directions read the mapped file directly: raw_ids(mapped) indexes the
    array, and mapped_ids(raw) binary-searches it. Neither copies it.

    Attributes:
        path: The lookup file this view reads.
    """

    def __init__(self, path: Path):
        """Opens a lookup file and checks its header against its size.

        Args:
            path: Path to a lookup file.

        Raises:
            FileNotFoundError: If the file does not exist.
            ValueError: If the file is not a lookup in format
                LOOKUP_FORMAT_VERSION, or is truncated.
        """
        self.path = Path(path)
        size = self.path.stat().st_size
        with open(self.path, "rb") as f:
            header = f.read(HEADER.size)

        if len(header) < HEADER.size or header[:len(MAGIC)] != MAGIC:
            raise ValueError(
                f"{self.path} is not a doc-id lookup in format {LOOKUP_FORMAT_VERSION}. It was probably written "
                f"before 2026-11-26 (format 1: 12-byte records with a 32-bit mapped id, and no header). "
                f"Rebuild the index with `startorch build-posting --profile <name>`."
            )
        _, version, element_size, _, count = HEADER.unpack(header)
        if version != LOOKUP_FORMAT_VERSION:
            raise ValueError(
                f"{self.path} has lookup format {version}, but this code reads format {LOOKUP_FORMAT_VERSION}. "
                f"Rebuild the index."
            )
        if element_size != RAW_ID.itemsize:
            raise ValueError(f"{self.path} stores {element_size}-byte raw ids; this code reads {RAW_ID.itemsize}-byte ones.")
        expected = HEADER.size + count * RAW_ID.itemsize
        if size != expected:
            raise ValueError(
                f"{self.path} is {size} bytes, but its header promises {count} raw ids ({expected} bytes). "
                f"The file is truncated or corrupt."
            )

        if count:
            self._raw_ids = np.memmap(self.path, dtype=RAW_ID, mode="r", offset=HEADER.size, shape=(count,))
        else:
            self._raw_ids = np.empty(0, dtype=RAW_ID)

    def __len__(self) -> int:
        """Returns the number of documents in the lookup."""
        return len(self._raw_ids)

    def raw_ids(self, mapped_ids) -> np.ndarray:
        """Maps dense mapped ids back to raw ids.

        Args:
            mapped_ids: Mapped ids, as any integer array-like.

        Returns:
            The raw id for each mapped id, aligned with the input.

        Raises:
            IndexError: If a mapped id is outside [0, len(self)). Negative ids
                are rejected too, rather than counting from the end.
        """
        mapped = np.asarray(mapped_ids, dtype=np.int64)
        if mapped.size and (mapped.min() < 0 or mapped.max() >= len(self._raw_ids)):
            raise IndexError(f"Mapped ids must be in [0, {len(self._raw_ids)}).")
        return np.asarray(self._raw_ids[mapped])

    def mapped_ids(self, raw_ids) -> np.ndarray:
        """Maps raw ids to dense mapped ids, by binary search over the mapped file.

        Args:
            raw_ids: Raw ids, as any integer array-like.

        Returns:
            The mapped id for each raw id, aligned with the input.

        Raises:
            KeyError: If any raw id is not in the lookup.
        """
        return map_raw_ids(self._raw_ids, np.asarray(raw_ids, dtype=np.int64))
