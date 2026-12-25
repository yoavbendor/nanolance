# SPDX-License-Identifier: Apache-2.0
"""merge_insert when a key is not unique, against pylance: one source row matching several dataset rows
updates (or deletes) every one of them, a copy of the source row replacing each; a dataset row that more than
one source row would update or delete is refused as ambiguous. nanolance once updated only the last match,
and wrote every source row of a repeated key -- which, under stable row ids, left a table neither engine
could read."""

import pyarrow as pa
import pytest

from tests.support import require_pylance

import nanolance.lance as nl


def _table():
    return pa.table({"id": pa.array(range(6), pa.int64()), "k": pa.array([i % 3 for i in range(6)], pa.int32()),
                     "v": pa.array([float(i) for i in range(6)])})


def _source(ids, ks, vs, chunk=None):
    t = pa.table({"id": pa.array(ids, pa.int64()), "k": pa.array(ks, pa.int32()), "v": pa.array(vs)})
    return pa.Table.from_batches(t.to_batches(max_chunksize=chunk)) if chunk else t


ONE_TO_MANY = ([40], [1], [2.5])  # k=1 is rows 1 and 4; v=2.5 beats row 1's 1.0, not row 4's 4.0
MANY_TO_ONE = ([40, 41], [1, 1], [0.5, 9.0])  # under update_if only 41 beats rows 1 and 4
MANY_BOTH = ([40, 41], [1, 1], [8.0, 9.0])  # under update_if both beat both rows


def _merge(module, path, source, mode, insert, by_source):
    builder = module.dataset(path).merge_insert("k")
    if mode == "update_all":
        builder = builder.when_matched_update_all()
    elif mode == "update_if":
        builder = builder.when_matched_update_all("source.v > target.v")
    elif mode == "delete":
        builder = builder.when_matched_delete()
    elif mode == "fail":
        builder = builder.when_matched_fail()
    if insert:
        builder = builder.when_not_matched_insert_all()
    if by_source:
        builder = builder.when_not_matched_by_source_delete()
    try:
        return dict(builder.execute(source))
    except Exception as e:  # the error's kind is part of the result compared
        return type(e).__name__ + (": ambiguous" if "Ambiguous merge inserts are prohibited" in str(e) else "")


def _both(tmp_path, source, mode, insert=True, by_source=False, stable=False, fragments=1):
    lance = require_pylance()
    results = {}
    for name, module in (("lance", lance), ("nanolance", nl)):
        path = str(tmp_path / name)
        lance.write_dataset(_table(), path, enable_stable_row_ids=stable, max_rows_per_file=6 // fragments)
        stats = _merge(module, path, source, mode, insert, by_source)
        rows = {engine: sorted(m.dataset(path).to_table(with_row_id=stable).to_pylist(), key=str)
                for engine, m in (("lance", lance), ("nanolance", nl))}
        assert rows["lance"] == rows["nanolance"], f"the engines read {name}'s table differently"
        results[name] = (stats, rows["lance"])
    assert results["nanolance"] == results["lance"]
    return results["nanolance"]


@pytest.mark.parametrize("stable", [False, True])
@pytest.mark.parametrize("fragments", [1, 2])
@pytest.mark.parametrize("mode", ["nothing", "update_all", "update_if", "delete", "fail"])
def test_one_source_row_matching_several(tmp_path, mode, fragments, stable):
    stats, rows = _both(tmp_path, _source(*ONE_TO_MANY), mode, insert=mode != "delete", stable=stable,
                        fragments=fragments)
    if mode == "update_all":
        assert stats["num_updated_rows"] == 2
        assert [r["id"] for r in rows].count(40) == 2
    if mode == "update_all" and stable:  # each copy keeps the row id of the row it replaced
        assert sorted(r["_rowid"] for r in rows if r["id"] == 40) == [1, 4]


@pytest.mark.parametrize("stable", [False, True])
@pytest.mark.parametrize("chunk", [None, 1])  # the two source rows in one batch, or in two
@pytest.mark.parametrize("mode", ["update_all", "delete"])
def test_several_source_rows_on_one_row_is_ambiguous(tmp_path, mode, chunk, stable):
    stats, rows = _both(tmp_path, _source(*MANY_TO_ONE, chunk=chunk), mode, insert=False, stable=stable)
    assert stats == "OSError: ambiguous"
    assert sorted(r["id"] for r in rows) == list(range(6))  # nothing committed


@pytest.mark.parametrize("stable", [False, True])
def test_update_if_is_ambiguous_only_when_both_rows_apply(tmp_path, stable):
    stats, _ = _both(tmp_path / "one", _source(*MANY_TO_ONE), "update_if", insert=False, stable=stable)
    assert stats["num_updated_rows"] == 2  # 41 replaces rows 1 and 4; 40 meets the condition for neither
    stats, _ = _both(tmp_path / "both", _source(*MANY_BOTH), "update_if", insert=False, stable=stable)
    assert stats == "OSError: ambiguous"


def test_several_source_rows_that_change_nothing_are_not_ambiguous(tmp_path):
    stats, _ = _both(tmp_path, _source(*MANY_TO_ONE), "nothing", insert=True)
    assert stats == {"num_inserted_rows": 0, "num_updated_rows": 0, "num_deleted_rows": 0}


def test_delete_from_keys_alone_matching_several(tmp_path):
    """A delete's source may hold only the keys; one key deleting several rows."""
    lance = require_pylance()
    for name, module in (("lance", lance), ("nanolance", nl)):
        path = str(tmp_path / name)
        lance.write_dataset(_table(), path)
        stats = module.dataset(path).merge_insert("k").when_matched_delete().execute(
            pa.table({"k": pa.array([1], pa.int32())}))
        assert dict(stats) == {"num_inserted_rows": 0, "num_updated_rows": 0, "num_deleted_rows": 2}, name
        assert sorted(nl.dataset(path).to_table().column("id").to_pylist()) == [0, 2, 3, 5]


@pytest.mark.parametrize("keys", [
    pa.array([7, 7], pa.int64()), pa.array([7, 7], pa.uint64()), pa.array([1.5, 1.5]), pa.array(["a", "a"]),
    pa.array([b"x\x01", b"x\x01"]), pa.array([b"ab", b"ab"], pa.binary(2)), pa.array([-400, -400], pa.date32()),
    pa.array([-86400001, -86400001], pa.date64()), pa.array([True, True]),
], ids=lambda a: str(a.type))
def test_ambiguous_names_the_key_as_lance_does(tmp_path, keys):
    lance = require_pylance()
    messages = []
    for name, module in (("lance", lance), ("nanolance", nl)):
        path = str(tmp_path / name)
        lance.write_dataset(pa.table({"key": keys.slice(0, 1), "j": [1], "v": [0]}), path)
        with pytest.raises(OSError, match="Ambiguous merge inserts are prohibited") as raised:
            module.dataset(path).merge_insert(["key", "j"]).when_matched_update_all().execute(
                pa.table({"key": keys, "j": [1, 1], "v": [1, 2]}))
        messages.append(str(raised.value).split(" on (", 1)[1].split(")", 1)[0])
    assert messages[1] == messages[0]
