"""A legacy blob column (``lance-encoding:blob`` on a binary field) written at file version 2.2, against pylance.

pylance 12 refuses it. Lance 15 stores it as Blob v2 instead, the bytes inline with the default thresholds,
at any depth (top level, in a struct, in a list), on every write path: create, insert, merge_insert,
add_columns and a fragment written then committed (lance-table-runtime ``promote_legacy_blob_schema``).
nanolance does so under the lance15 profile. Compared: the stored type and metadata, the rows, the blob
bytes pylance reads back, and nanolance reading the same table.

Under pylance 12, four cases are known to differ and are reported as expected failures (``_lance12_gap``):
pylance 12's add_columns and fragment writes store a legacy blob at 2.2 where nanolance refuses it, and its
refusal names a nested field's full path (``b.x``) where nanolance names the field (``x``). They are an open
item in ``notes/LANCE_CATCHUP_PLAN.md``.
"""

from __future__ import annotations

import re

import pyarrow as pa
import pytest

import nanolance.lance as nl
from tests.support import require_pylance


def _legacy(name: str, typ=pa.large_binary()) -> pa.Field:
    return pa.field(name, typ, metadata={"lance-encoding:blob": "true", "other": "v"})


BIG = b"y" * 100_000  # past the 64 KiB inline threshold: a packed blob
SHAPES = {
    "top": pa.table({"id": pa.array([1, 2, 3], pa.int32()), "b": pa.array([b"x" * 10, None, BIG], pa.large_binary())},
                    schema=pa.schema([pa.field("id", pa.int32()), _legacy("b")])),
    "binary": pa.table({"b": pa.array([b"ab", None], pa.binary())}, schema=pa.schema([_legacy("b", pa.binary())])),
    "struct": pa.table({"b": pa.array([{"x": b"ab", "y": 1}, None, {"x": None, "y": 3}],
                                      pa.struct([_legacy("x"), pa.field("y", pa.int32())]))}),
    "list": pa.table({"b": pa.array([[b"ab", None], None, [], [BIG]], pa.list_(_legacy("item")))}),
}
LEGACY = pa.schema([pa.field("id", pa.int32()), _legacy("b")])
SOURCE = pa.table({"id": pa.array([3, 4], pa.int32()), "b": pa.array([b"p", b"q" * 70_000], pa.large_binary())},
                  schema=LEGACY)


def _write(lib, path: str, how: str) -> None:
    if how in SHAPES:
        lib.write_dataset(SHAPES[how], path)
    elif how == "insert":
        lib.write_dataset(SOURCE.slice(0, 1), path)
        lib.dataset(path).insert(SOURCE.slice(1))
    elif how == "merge_insert":
        lib.write_dataset(SOURCE.slice(0, 1), path)
        lib.dataset(path).merge_insert("id").when_matched_update_all().when_not_matched_insert_all().execute(SOURCE)
    elif how == "add_columns":
        lib.write_dataset(pa.table({"id": pa.array([1, 2, 3], pa.int32())}), path)
        column = pa.table({"b": pa.array([b"a", None, b"c"], pa.large_binary())}, schema=pa.schema([_legacy("b")]))
        lib.dataset(path).add_columns(column)
    else:
        fragment = lib.LanceFragment.create(path, SOURCE)
        lib.LanceDataset.commit(path, lib.LanceOperation.Overwrite(SOURCE.schema, [fragment]))


def _outcome(lance, lib, path: str, how: str):
    try:
        _write(lib, path, how)
    except Exception as exc:  # compared with pylance's outcome: a difference fails the test
        return type(exc).__name__, re.sub(re.escape(path.lstrip("/")), "T", str(exc).split(", /")[0])
    ds = lance.dataset(path)
    field = ds.schema.field("b")
    blobs = None
    if getattr(field.type, "extension_name", None) == "lance.blob.v2":
        blobs = [None if f is None else f.readall() for f in ds.take_blobs("b", indices=list(range(ds.count_rows())))]
    table = ds.to_table()
    return str(field.type), field.metadata, ds.data_storage_version, table.num_rows, blobs, \
        nl.dataset(path).to_table().equals(table)


def _lance12_gap(how: str) -> bool:
    return how in ("add_columns", "fragment", "struct", "list")


@pytest.mark.parametrize("how", [*SHAPES, "insert", "merge_insert", "add_columns", "fragment"])
def test_legacy_blob_write_as_pylance(tmp_path, how):
    lance = require_pylance()
    want = _outcome(lance, lance, str(tmp_path / "p"), how)
    got = _outcome(lance, nl, str(tmp_path / "n"), how)
    if int(lance.__version__.split(".")[0]) < 15 and _lance12_gap(how):
        assert got != want, "this lance12 gap is fixed: take it out of _lance12_gap"
        pytest.xfail(f"known lance12 difference (notes/LANCE_CATCHUP_PLAN.md): pylance {want!r}, nanolance {got!r}")
    assert got == want
