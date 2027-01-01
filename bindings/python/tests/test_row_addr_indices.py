"""Scalar indexes of a stable-row-id dataset whose entries are row addresses (Lance 15).

From Lance 15, a BTree or Bitmap segment at index_version 1 (LabelList 2, NGram 1) stores physical row addresses
even where the dataset has stable row ids, and the writer sets flag ROW_ADDR_INDICES (1 << 18) to keep older
writers off. Ids and addresses agree until a compaction moves rows, so reading such an index as ids goes
wrong only after one: nanolance once answered ``id = 150`` with nothing there.

Each test runs under whatever pylance is installed: pylance 12 builds row-id segments (version 0) and sets no
flag, and the same answers must hold.
"""

from __future__ import annotations

import pyarrow as pa
import pytest

import nanolance.lance as nl
from tests.support import require_pylance

ROW_ADDR_INDICES = 1 << 18
FILTERS = ("id = 150", "id < 20", "id >= 380", "c = 'c1'", "c IN ('c0', 'c2')", "id = 150 AND c = 'c2'")


@pytest.fixture(scope="module")
def lance():
    return require_pylance()


def _rows(start: int, n: int) -> pa.Table:
    return pa.table({"id": pa.array(range(start, start + n), pa.int64()),
                     "c": pa.array([f"c{i % 3}" for i in range(start, start + n)])})


def _raw_writer_flags(path: str) -> int:
    """Manifest field 10 of the newest version, read from the bytes (no API exposes it)."""
    import glob
    import struct

    newest = sorted(glob.glob(path + "/_versions/*.manifest"))[0]  # V2 names: the newest sorts first
    data = open(newest, "rb").read()
    pos = struct.unpack("<Q", data[-16:-8])[0]
    length = struct.unpack("<I", data[pos:pos + 4])[0]
    body, i = data[pos + 4:pos + 4 + length], 0

    def varint():
        nonlocal i
        value = shift = 0
        while True:
            b = body[i]
            i += 1
            value |= (b & 0x7F) << shift
            shift += 7
            if b < 0x80:
                return value

    flags = 0
    while i < len(body):
        key = varint()
        field, wire = key >> 3, key & 7
        if wire == 0:
            value = varint()
            if field == 10:
                flags = value
        elif wire == 2:
            size = varint()  # read first: `i += varint()` would add to the position before the length
            i += size
        elif wire == 1:
            i += 8
        elif wire == 5:
            i += 4
    return flags


def _ids(table: pa.Table) -> list:
    return sorted(table.column("id").to_pylist())


def _pylance_indexed_and_compacted(lance, path: str) -> None:
    for i in range(4):
        lance.write_dataset(_rows(i * 100, 100), path, mode="append", enable_stable_row_ids=True)
    ds = lance.dataset(path)
    ds.create_scalar_index("id", "BTREE")
    ds.create_scalar_index("c", "BITMAP")
    ds.delete("id % 7 = 0")
    ds.optimize.compact_files(target_rows_per_fragment=1000)  # moves every row: ids stay, addresses change


def _check(lance, path: str) -> None:
    """Both engines, through the indexes, answer as a scan does."""
    ours, theirs = nl.dataset(path), lance.dataset(path)
    for f in FILTERS:
        scanned = _ids(theirs.to_table(filter=f, columns=["id"], use_scalar_index=False))
        assert _ids(ours.to_table(filter=f, columns=["id"])) == scanned, f
        assert ours.count_rows(filter=f) == len(scanned), f
        assert _ids(theirs.to_table(filter=f, columns=["id"])) == scanned, f


def test_nanolance_reads_row_address_indexes_after_a_pylance_compaction(lance, tmp_path):
    path = str(tmp_path / "ds.lance")
    _pylance_indexed_and_compacted(lance, path)
    _check(lance, path)


def test_nanolance_writes_a_dataset_with_row_address_indexes(lance, tmp_path):
    path = str(tmp_path / "ds.lance")
    _pylance_indexed_and_compacted(lance, path)
    fenced = _raw_writer_flags(path) & ROW_ADDR_INDICES  # pylance 15 sets it, pylance 12 does not
    nl.write_dataset(_rows(1000, 50), path, mode="append")
    nl.dataset(path).delete("id % 11 = 0")
    nl.dataset(path).update({"c": "'c9'"}, where="id < 30")
    assert _raw_writer_flags(path) & ROW_ADDR_INDICES == fenced  # kept while such an index is kept
    _check(lance, path)
    nl.dataset(path).optimize.compact_files(target_rows_per_fragment=10_000)  # nanolance moves every row
    _check(lance, path)


def test_a_nanolance_rebuild_of_a_row_address_index_holds_row_ids(lance, tmp_path):
    """nanolance builds row-id segments; a rebuild does not take the address-domain version it replaced, and
    the flag goes once no address-domain index is left."""
    path = str(tmp_path / "ds.lance")
    _pylance_indexed_and_compacted(lance, path)
    nl.write_dataset(_rows(1000, 50), path, mode="append")
    nl.dataset(path).optimize.optimize_indices()
    _check(lance, path)
    nl.dataset(path).optimize.compact_files(target_rows_per_fragment=10_000)
    nl.dataset(path).optimize.optimize_indices()
    _check(lance, path)
    lance.dataset(path).optimize.compact_files(target_rows_per_fragment=10_000)  # and pylance's own moves
    _check(lance, path)
