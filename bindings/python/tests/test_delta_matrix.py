"""`LanceDataset.delta` against pylance, over every way of naming a range and every way of reading it.

Two tables, with and without stable row ids, each made by overwrite, append, update and delete
(versions 1 to 4). For sixteen ways of calling ``delta()`` (version 0, ranges forward, backward and empty,
``compared_against`` before, at and past the latest version, mixed and half-given arguments), each of
``list_transactions``, ``get_inserted_rows``, ``get_updated_rows`` and ``get_deleted_row_ids`` gives the same
result as pylance's, or the same error.

Lance 15 resolves the range when it is read (dataset/delta.rs): version 0 is the empty snapshot, and row
changes need stable row ids at each nonzero end. nanolance does so under the lance15 profile.

Under pylance 12, 22 of the 128 cases are known to differ and are reported as expected failures (``_lance12_gap``):
``compared_against=0``, a version past the latest, and a reversed range's deleted row ids. They are an
open item in ``notes/LANCE_CATCHUP_PLAN.md``.
"""

from __future__ import annotations

import itertools
import re

import pyarrow as pa
import pytest

import nanolance.lance as nl
from tests.support import require_pylance

CALLS = [{"begin_version": 0, "end_version": 0}, {"begin_version": 0, "end_version": 2},
         {"begin_version": 0, "end_version": 4}, {"begin_version": 1, "end_version": 4},
         {"begin_version": 2, "end_version": 3}, {"begin_version": 3, "end_version": 1},
         {"begin_version": 4, "end_version": 4}, {"compared_against": 1}, {"compared_against": 0},
         {"compared_against": 4}, {"compared_against": 6}, {"compared_against": 1, "begin_version": 1},
         {"compared_against": 1, "end_version": 3}, {"begin_version": 0}, {"end_version": 0},
         {"begin_version": 2, "end_version": 9}]
READS = ["list_transactions", "get_inserted_rows", "get_updated_rows", "get_deleted_row_ids"]


def _lance12_gap(call: dict, read: str) -> bool:
    if call.get("compared_against") == 0:
        return True
    past_latest = call.get("compared_against") == 6 or call.get("end_version") == 9
    return (past_latest and read != "list_transactions") or (
        call == {"begin_version": 3, "end_version": 1} and read == "get_deleted_row_ids")


def _history(lib, path: str, stable: bool) -> None:
    table = pa.table({"id": pa.array([1, 2, 3], pa.int32()), "v": ["a", "b", "c"]})
    lib.write_dataset(table, path, **({"enable_stable_row_ids": True} if stable else {}))
    lib.write_dataset(pa.table({"id": pa.array([4, 5], pa.int32()), "v": ["d", "e"]}), path, mode="append")
    lib.dataset(path).update({"v": "'z'"}, where="id = 2")
    lib.dataset(path).delete("id = 4")


def _outcome(lib, path: str, call: dict, read: str):
    """The read's result as plain values (transaction kinds, or columns, types and row ids), or its error
    (class and message, without Rust's source location or the temporary directory's name)."""
    try:
        result = getattr(lib.dataset(path).delta(**call), read)()
        if read == "list_transactions":
            return [type(t.operation).__name__ for t in result]
        table = result.read_all()  # pylance raises some errors here, while the stream is read
    except Exception as exc:  # compared with pylance's outcome: a difference fails the test
        return type(exc).__name__, re.sub(re.escape(path.lstrip("/")), "T", str(exc).split(", /")[0])
    return table.column_names, [str(t) for t in table.schema.types], sorted(table.column("_rowid").to_pylist())


@pytest.fixture(scope="module", params=[False, True], ids=["row_addresses", "stable_row_ids"])
def tables(request, tmp_path_factory):
    lance = require_pylance()
    root = tmp_path_factory.mktemp("delta")
    paths = {}
    for name, lib in (("pylance", lance), ("nanolance", nl)):
        paths[name] = str(root / name)
        _history(lib, paths[name], request.param)
    return lance, paths


@pytest.mark.parametrize("call,read", list(itertools.product(CALLS, READS)),
                         ids=lambda c: "-".join(f"{k}={v}" for k, v in c.items()) if isinstance(c, dict) else c)
def test_delta_equals_pylance(tables, call, read):
    lance, paths = tables
    want = _outcome(lance, paths["pylance"], call, read)
    got = _outcome(nl, paths["nanolance"], call, read)
    if int(lance.__version__.split(".")[0]) < 15 and _lance12_gap(call, read):
        assert got != want, "this lance12 gap is fixed: take it out of _lance12_gap"
        pytest.xfail(f"known lance12 difference (notes/LANCE_CATCHUP_PLAN.md): pylance {want!r}, nanolance {got!r}")
    assert got == want
