"""merge_insert must not write what the caller did not ask for.

Each test here once failed on nanolance and passed on lancedb 0.39.0 / pylance 12.0.0 (the expected values are
theirs, recorded by running the same calls):

- a source without a key column was accepted: the lancedb wrapper filled the key with nulls, inserted rows with
  null keys and committed a new version;
- the lancedb wrapper filled the columns a source left out with nulls, so a partial upsert wiped them;
- list and struct keys were compared as raw bytes of their parent array, so distinct keys matched each other;
- a partial-schema merge that lost a commit race was re-run from the latest version with the values it had read
  from the old one, writing them back over the concurrent change;
- LanceDB's FTS options reached create_scalar_index under LanceDB's names, which it refused;
- a query's full-text search state shadowed the method that sets it;
- optimize(cleanup_older_than=timedelta(0)) kept a week of versions.
"""

from __future__ import annotations

import asyncio
import datetime
from datetime import timedelta
import threading

import pyarrow as pa
import pytest

import nanolance.lance as lance
import nanolance.lancedb as lancedb
from nanolance.lancedb.index import FTS


def _table(tmp_path, data, name="t"):
    return lancedb.connect(tmp_path / "db").create_table(name, data)


def _rows(t):
    return sorted(t.to_arrow().to_pylist(), key=lambda r: str(r))


# ---------------------------------------------------------------------------------------------- missing keys

SOURCES_WITHOUT_KEY = {
    "rows": [{"text": "c"}],
    "dict": {"text": "c"},
    "table": pa.table({"text": ["c"]}),
    "batches": [pa.record_batch({"text": ["c"]})],
}


@pytest.mark.parametrize("kind", sorted(SOURCES_WITHOUT_KEY))
def test_lancedb_refuses_a_source_without_the_key(tmp_path, kind):
    t = _table(tmp_path, pa.table({"id": [1, 2], "text": ["a", "b"]}))
    before = (t.version, _rows(t))
    with pytest.raises(ValueError, match="no key column 'id'"):
        (t.merge_insert("id").when_matched_update_all().when_not_matched_insert_all()
         .when_not_matched_by_source_delete().execute(SOURCES_WITHOUT_KEY[kind]))
    assert (t.version, _rows(t)) == before


def test_lancedb_refuses_a_row_without_the_key_late_in_the_source(tmp_path):
    t = _table(tmp_path, pa.table({"id": [1, 2], "text": ["a", "b"]}))
    before = (t.version, _rows(t))
    rows = [{"id": 1, "text": "x"}] * 50 + [{"text": "no key"}]
    with pytest.raises(ValueError, match="a source row has no key column 'id'"):
        t.merge_insert("id").when_matched_update_all().when_not_matched_insert_all().execute(rows)
    assert (t.version, _rows(t)) == before


def test_lancedb_refuses_a_source_without_one_of_two_keys(tmp_path):
    t = _table(tmp_path, pa.table({"a": [1], "b": [2], "v": ["x"]}))
    with pytest.raises(ValueError, match="no key column 'b'"):
        t.merge_insert(["a", "b"]).when_matched_update_all().execute([{"a": 1, "v": "y"}])
    assert (t.version, _rows(t)) == (1, [{"a": 1, "b": 2, "v": "x"}])


def test_lancedb_async_refuses_a_source_without_the_key(tmp_path):
    async def main():
        db = await lancedb.connect_async(tmp_path / "db")
        t = await db.create_table("t", pa.table({"id": [1, 2], "text": ["a", "b"]}))
        with pytest.raises(ValueError, match="no key column 'id'"):
            await t.merge_insert("id").when_matched_update_all().execute([{"text": "c"}])
        return await t.version(), await t.count_rows()

    assert asyncio.run(main()) == (1, 2)


def test_lance_refuses_a_source_without_the_key(tmp_path):
    lance.write_dataset(pa.table({"id": [1, 2], "text": ["a", "b"]}), tmp_path / "d")
    ds = lance.dataset(tmp_path / "d")
    with pytest.raises(ValueError, match="no key column 'id'"):
        (ds.merge_insert("id").when_matched_update_all().when_not_matched_insert_all()
         .when_not_matched_by_source_delete().execute(pa.table({"text": ["c"]})))
    ds = lance.dataset(tmp_path / "d")
    assert (ds.version, ds.to_table().to_pylist()) == (1, [{"id": 1, "text": "a"}, {"id": 2, "text": "b"}])


def test_an_empty_typed_source_still_syncs(tmp_path):
    # A source with the key column and no rows is a real (empty) source: a sync deletes every row, as lancedb's does.
    t = _table(tmp_path, pa.table({"id": [1, 2], "text": ["a", "b"]}))
    (t.merge_insert("id").when_matched_update_all().when_not_matched_insert_all()
     .when_not_matched_by_source_delete()
     .execute(pa.table({"id": pa.array([], pa.int64()), "text": pa.array([], pa.utf8())})))
    assert t.to_arrow().num_rows == 0


def test_an_explicit_null_key_is_a_value_not_a_missing_key(tmp_path):
    t = _table(tmp_path, pa.table({"id": [1, 2], "text": ["a", "b"]}))
    (t.merge_insert("id").when_matched_update_all().when_not_matched_insert_all()
     .when_not_matched_by_source_delete().execute(pa.table({"id": pa.array([None], pa.int64()), "text": ["c"]})))
    assert t.to_arrow().to_pylist() == [{"id": None, "text": "c"}]


# ------------------------------------------------------------------------------------- partial-schema sources


def test_lancedb_partial_merge_keeps_the_columns_it_leaves_out(tmp_path):
    vec = pa.list_(pa.float32(), 2)
    t = _table(tmp_path, pa.table({"id": [1], "text": ["a"], "vector": pa.array([[1, 0]], vec)}))
    t.merge_insert("id").when_matched_update_all().execute([{"id": 1, "text": "b"}])
    assert t.to_arrow().to_pylist() == [{"id": 1, "text": "b", "vector": [1.0, 0.0]}]
    t.merge_insert("id").when_matched_update_all().execute(pa.table({"id": [1], "text": ["c"]}))
    assert t.to_arrow().to_pylist() == [{"id": 1, "text": "c", "vector": [1.0, 0.0]}]


def test_lancedb_partial_merge_explicit_null_clears(tmp_path):
    t = _table(tmp_path, pa.table({"id": [1], "text": ["a"], "n": [5]}))
    t.merge_insert("id").when_matched_update_all().execute(pa.table({"id": [1], "n": pa.array([None], pa.int64())}))
    assert t.to_arrow().to_pylist() == [{"id": 1, "text": "a", "n": None}]


def test_lancedb_partial_merge_rows_take_the_first_rows_columns(tmp_path):
    # As lancedb reads a list of dicts: the columns are the first row's; another row's missing value is null.
    t = _table(tmp_path, pa.table({"id": [1, 2], "text": ["a", "b"], "n": [5, 6]}))
    t.merge_insert("id").when_matched_update_all().execute([{"id": 1, "text": "x"}, {"id": 2, "n": 9}])
    assert _rows(t) == [{"id": 1, "text": "x", "n": 5}, {"id": 2, "text": None, "n": 6}]


def test_lancedb_partial_insert_nulls_the_rest_but_not_required_columns(tmp_path):
    t = _table(tmp_path, pa.table({"id": [1], "text": ["a"], "n": [5]}))
    t.merge_insert("id").when_matched_update_all().when_not_matched_insert_all().execute([{"id": 3, "text": "x"}])
    assert _rows(t) == [{"id": 1, "text": "a", "n": 5}, {"id": 3, "text": "x", "n": None}]
    schema = pa.schema([pa.field("id", pa.int64(), False), pa.field("req", pa.utf8(), False), ("n", pa.int64())])
    r = _table(tmp_path, pa.table({"id": [1], "req": ["r"], "n": [5]}, schema=schema), name="r")
    with pytest.raises(Exception, match="req"):
        r.merge_insert("id").when_matched_update_all().when_not_matched_insert_all().execute(
            pa.table({"id": [1, 2], "n": [7, 8]}))
    assert (r.version, r.to_arrow().to_pylist()) == (1, [{"id": 1, "req": "r", "n": 5}])


# ------------------------------------------------------------------------------------------------ key types


def _two_rows_merged(tmp_path, keys, key_type):
    lance.write_dataset(pa.table({"key": pa.array(keys[:1], key_type), "v": ["first"]}), tmp_path / "d")
    (lance.dataset(tmp_path / "d").merge_insert("key").when_matched_update_all().when_not_matched_insert_all()
     .execute(pa.table({"key": pa.array(keys[1:], key_type), "v": ["second"]})))
    return lance.dataset(tmp_path / "d").to_table().to_pylist()


NESTED_KEYS = {
    "list": ([[1], [2]], pa.list_(pa.int64())),
    "large_list": ([[1, 2], [1, 3]], pa.large_list(pa.int32())),
    "list_lengths": ([[1, 2], [1]], pa.list_(pa.int64())),
    "list_null_item": ([[1, None], [1, 0]], pa.list_(pa.int64())),
    "fixed_size_list": ([[1, 2], [2, 1]], pa.list_(pa.int64(), 2)),
    "struct": ([{"k": 1}, {"k": 2}], pa.struct([("k", pa.int64())])),
    "struct_null_child": ([{"k": None, "s": "a"}, {"k": 0, "s": "a"}], pa.struct([("k", pa.int64()), ("s", pa.utf8())])),
    "list_of_strings": ([["ab", "c"], ["a", "bc"]], pa.list_(pa.utf8())),
}


@pytest.mark.parametrize("kind", sorted(NESTED_KEYS))
def test_distinct_nested_keys_do_not_match(tmp_path, kind):
    keys, key_type = NESTED_KEYS[kind]
    got = _two_rows_merged(tmp_path, keys, key_type)
    assert sorted(got, key=str) == sorted([{"key": keys[0], "v": "first"}, {"key": keys[1], "v": "second"}], key=str)


@pytest.mark.parametrize("kind", sorted(NESTED_KEYS))
def test_equal_nested_keys_match(tmp_path, kind):
    keys, key_type = NESTED_KEYS[kind]
    got = _two_rows_merged(tmp_path, [keys[0], keys[0]], key_type)
    assert got == [{"key": keys[0], "v": "second"}]


UNSUPPORTED_KEYS = {
    "dictionary": pa.array(["a", "b"]).dictionary_encode(),
    "map": pa.array([[("a", 1)], [("b", 2)]], pa.map_(pa.utf8(), pa.int64())),
    "list_of_dictionary": pa.ListArray.from_arrays(pa.array([0, 1, 2], pa.int32()),
                                                   pa.array(["a", "b"]).dictionary_encode()),
}


@pytest.mark.parametrize("delete_only", [False, True])
@pytest.mark.parametrize("kind", sorted(UNSUPPORTED_KEYS))
def test_an_unsupported_key_type_is_refused_before_anything_is_written(tmp_path, kind, delete_only):
    keys = UNSUPPORTED_KEYS[kind]
    lance.write_dataset(pa.table({"key": keys, "v": ["a", "b"]}), tmp_path / "d")
    builder = lance.dataset(tmp_path / "d").merge_insert("key")
    builder = (builder.when_not_matched_by_source_delete() if delete_only
               else builder.when_matched_update_all().when_not_matched_insert_all())
    with pytest.raises(Exception, match="cannot match on"):
        builder.execute(pa.table({"key": keys.slice(0, 1), "v": ["x"]}))
    assert lance.dataset(tmp_path / "d").version == 1


# -------------------------------------------------------------------------------------- concurrent partial writes


def test_a_stale_partial_merge_keeps_the_concurrent_change(tmp_path):
    # A and B open version 1; B sets y; A then upserts x alone. Lance re-runs A's merge from B's version, so y
    # keeps B's value; replaying the y A read from version 1 would undo it.
    lance.write_dataset(pa.table({"id": [1], "x": [0], "y": ["old"]}), tmp_path / "d")
    a = lance.dataset(tmp_path / "d")
    b = lance.dataset(tmp_path / "d")
    b.merge_insert("id").when_matched_update_all().execute(pa.table({"id": [1], "y": ["new"]}))
    a.merge_insert("id").when_matched_update_all().execute(pa.table({"id": [1], "x": [99]}))
    assert lance.dataset(tmp_path / "d").to_table().to_pylist() == [{"id": 1, "x": 99, "y": "new"}]


def test_concurrent_partial_merges_of_different_columns_both_land(tmp_path):
    n = 4
    lance.write_dataset(pa.table({"id": [1], **{f"c{i}": [0] for i in range(n)}}), tmp_path / "d")
    handles = [lance.dataset(tmp_path / "d") for _ in range(n)]
    errors = []

    def write(i):
        try:
            (handles[i].merge_insert("id").when_matched_update_all()
             .execute(pa.table({"id": [1], f"c{i}": [i + 1]})))
        except Exception as e:  # reported below: a failure is a failure
            errors.append(e)

    threads = [threading.Thread(target=write, args=(i,)) for i in range(n)]
    for th in threads:
        th.start()
    for th in threads:
        th.join()
    assert errors == []
    assert lance.dataset(tmp_path / "d").to_table().to_pylist() == [{"id": 1, **{f"c{i}": i + 1 for i in range(n)}}]


# ------------------------------------------------------------------------------------------- FTS and retention


def test_lancedb_fts_index_with_default_options_and_query(tmp_path):
    t = _table(tmp_path, pa.table({"id": [1, 2], "text": ["hello world", "goodbye"]}))
    t.create_fts_index("text")
    assert [i.index_type for i in t.list_indices()] == ["FTS"]
    assert [r["id"] for r in t.search("hello", query_type="fts").select(["id"]).to_list()] == [1]


def test_lancedb_async_full_text_query(tmp_path):
    async def main():
        db = await lancedb.connect_async(tmp_path / "db")
        t = await db.create_table("t", pa.table({"id": [1, 2], "text": ["hello world", "goodbye"]}))
        await t.create_index("text", config=FTS())
        return await t.query().nearest_to_text("goodbye").select(["id"]).to_list()

    assert [r["id"] for r in asyncio.run(main())] == [2]


def test_optimize_with_zero_retention_removes_old_versions(tmp_path):
    t = _table(tmp_path, pa.table({"id": [1]}))
    t.add(pa.table({"id": [2]}))
    t.add(pa.table({"id": [3]}))
    t.optimize(cleanup_older_than=datetime.timedelta(0))
    assert len(t.list_versions()) == 1
    assert sorted(r["id"] for r in t.to_arrow().to_pylist()) == [1, 2, 3]


# ------------------------------------------------------------------- partial merges matching several rows
# A source row whose key is on several dataset rows updates each of them, and each keeps its own values in the
# columns the source leaves out. Expected values: pylance 12.0.0 / lancedb 0.39.0 on the same calls.

ONE_TO_MANY = pa.table({"id": [1, 1, 2, 3], "x": [0, 0, 0, 0], "y": ["p", "q", "r", "s"]})


def _otm_dataset(tmp_path, **kwargs):
    lance.write_dataset(ONE_TO_MANY, tmp_path / "d", **kwargs)
    return tmp_path / "d"


def _otm_rows(path):
    return sorted(lance.dataset(path).to_table().to_pylist(), key=lambda r: (r["id"], str(r["y"])))


def _stats(out):
    return tuple(int(out[k]) for k in ("num_inserted_rows", "num_updated_rows", "num_deleted_rows"))


UNTOUCHED = [{"id": 2, "x": 0, "y": "r"}, {"id": 3, "x": 0, "y": "s"}]
BOTH_UPDATED = [{"id": 1, "x": 5, "y": "p"}, {"id": 1, "x": 5, "y": "q"}]


@pytest.mark.parametrize("mode", ["auto", "rewrite_columns"])
def test_a_partial_source_row_updates_every_row_of_its_key(tmp_path, mode):
    d = _otm_dataset(tmp_path)
    out = (lance.dataset(d).merge_insert("id").when_matched_update_all().write_mode(mode)
           .execute(pa.table({"id": [1], "x": [5]})))
    assert (_stats(out), _otm_rows(d)) == ((0, 2, 0), BOTH_UPDATED + UNTOUCHED)


def test_a_partial_one_to_many_merge_with_inserts_and_a_sync(tmp_path):
    d = _otm_dataset(tmp_path)
    out = (lance.dataset(d).merge_insert("id").when_matched_update_all().when_not_matched_insert_all()
           .execute(pa.table({"id": [1, 9], "x": [5, 6]})))
    assert (_stats(out), _otm_rows(d)) == ((1, 2, 0), BOTH_UPDATED + UNTOUCHED + [{"id": 9, "x": 6, "y": None}])
    e = _otm_dataset(tmp_path / "e")
    out = (lance.dataset(e).merge_insert("id").when_matched_update_all().when_not_matched_insert_all()
           .when_not_matched_by_source_delete().execute(pa.table({"id": [1, 9], "x": [5, 6]})))
    assert (_stats(out), _otm_rows(e)) == ((1, 2, 2), BOTH_UPDATED + [{"id": 9, "x": 6, "y": None}])


def test_a_partial_one_to_many_condition_is_checked_per_dataset_row(tmp_path):
    d = _otm_dataset(tmp_path)
    out = (lance.dataset(d).merge_insert("id").when_matched_update_all("target.y = 'q'")
           .execute(pa.table({"id": [1], "x": [5]})))
    assert (_stats(out), _otm_rows(d)) == ((0, 1, 0), [{"id": 1, "x": 0, "y": "p"}, {"id": 1, "x": 5, "y": "q"}]
                                           + UNTOUCHED)


def test_a_partial_one_to_many_merge_keeps_stable_row_ids(tmp_path):
    d = _otm_dataset(tmp_path, enable_stable_row_ids=True)
    out = (lance.dataset(d).merge_insert("id").when_matched_update_all()
           .execute(pa.table({"id": [1, 2], "x": [5, 7]})))
    assert _stats(out) == (0, 3, 0)
    assert _otm_rows(d) == BOTH_UPDATED + [{"id": 2, "x": 7, "y": "r"}, {"id": 3, "x": 0, "y": "s"}]
    assert lance.dataset(d).to_table(with_row_id=True).column("_rowid").to_pylist() == [3, 0, 1, 2]


def test_two_partial_source_rows_on_one_dataset_row_are_still_ambiguous(tmp_path):
    d = _otm_dataset(tmp_path)
    with pytest.raises(OSError, match="Ambiguous merge inserts are prohibited"):
        lance.dataset(d).merge_insert("id").when_matched_update_all().execute(pa.table({"id": [1, 1], "x": [5, 6]}))
    assert lance.dataset(d).version == 1


def test_lancedb_partial_one_to_many_merge(tmp_path):
    t = _table(tmp_path, ONE_TO_MANY)
    r = (t.merge_insert("id").when_matched_update_all().when_not_matched_insert_all()
         .execute([{"id": 1, "x": 5}, {"id": 9, "x": 6}]))
    assert (r.num_updated_rows, r.num_inserted_rows) == (2, 1)
    assert sorted(t.to_arrow().to_pylist(), key=lambda r: (r["id"], str(r["y"]))) == (
        BOTH_UPDATED + UNTOUCHED + [{"id": 9, "x": 6, "y": None}])


# ------------------------------------------------------------------- conflict_retries, retry_timeout, timeout
# They were accepted and ignored. Expected behaviour and messages: pylance 12.0.0 / lancedb 0.39.0.

def _lost_race(tmp_path, partial):
    """A dataset, a handle on its first version, and a merge committed meanwhile: a merge through the handle
    conflicts with it (both change row id 2)."""
    d = tmp_path / "race"
    lance.write_dataset(pa.table({"id": [1, 2], "x": [0, 0], "y": ["a", "b"]}), d)
    stale = lance.dataset(d)
    lance.dataset(d).merge_insert("id").when_matched_update_all().execute(pa.table({"id": [2], "x": [7], "y": ["c"]}))
    source = pa.table({"id": [2], "x": [9]}) if partial else pa.table({"id": [2], "x": [9], "y": ["z"]})
    return d, stale, source


@pytest.mark.parametrize("partial", [False, True])
def test_conflict_retries_zero_fails_on_the_first_conflict(tmp_path, partial):
    d, stale, source = _lost_race(tmp_path, partial)
    with pytest.raises(OSError, match=r"^Too many concurrent writers\. Attempted 0 retries\."):
        stale.merge_insert("id").when_matched_update_all().conflict_retries(0).execute(source)
    assert lance.dataset(d).version == 2


@pytest.mark.parametrize("partial", [False, True])
def test_one_conflict_retry_makes_the_merge_again_from_the_latest_version(tmp_path, partial):
    d, stale, source = _lost_race(tmp_path, partial)
    stale.merge_insert("id").when_matched_update_all().conflict_retries(1).execute(source)
    y = "c" if partial else "z"  # a partial merge keeps the concurrent writer's y
    assert sorted(lance.dataset(d).to_table().to_pylist(), key=lambda r: r["id"]) == [
        {"id": 1, "x": 0, "y": "a"}, {"id": 2, "x": 9, "y": y}]


@pytest.mark.parametrize("partial", [False, True])
def test_a_zero_retry_timeout_stops_after_the_first_attempt(tmp_path, partial):
    _, stale, source = _lost_race(tmp_path, partial)
    with pytest.raises(OSError, match=r"^Too many concurrent writers\. Attempted 1 times, but failed on "
                                      r"retry_timeout of 0\.000 seconds\."):
        stale.merge_insert("id").when_matched_update_all().retry_timeout(timedelta(0)).execute(source)


def test_conflict_retries_refuses_a_negative_count(tmp_path):
    lance.write_dataset(pa.table({"id": [1]}), tmp_path / "d")
    with pytest.raises(OverflowError):
        lance.dataset(tmp_path / "d").merge_insert("id").conflict_retries(-1)


@pytest.mark.parametrize("limit", [timedelta(0), timedelta(microseconds=1)])
def test_lancedb_merge_timeout_covers_the_first_attempt(tmp_path, limit):
    t = _table(tmp_path, pa.table({"id": list(range(1000)), "x": [0] * 1000}))
    with pytest.raises(RuntimeError, match="merge insert timed out"):
        t.merge_insert("id").when_matched_update_all().execute(pa.table({"id": [1], "x": [5]}), timeout=limit)
    assert t.version == 1
    r = t.merge_insert("id").when_matched_update_all().execute(pa.table({"id": [1], "x": [5]}),
                                                               timeout=timedelta(seconds=30))
    assert (r.num_updated_rows, r.num_attempts, t.version) == (1, 1, 2)


def test_use_index_is_recorded_and_the_merge_is_the_same(tmp_path):
    lance.write_dataset(pa.table({"id": [1, 2], "x": [0, 0]}), tmp_path / "d")
    ds = lance.dataset(tmp_path / "d")
    ds.create_scalar_index("id", "BTREE")
    builder = ds.merge_insert("id").when_matched_update_all().use_index(False)
    assert "use_index=False" in builder.explain_plan(verbose=True)
    assert builder.execute(pa.table({"id": [2], "x": [5]}))["num_updated_rows"] == 1
    assert lance.dataset(tmp_path / "d").to_table().to_pylist() == [{"id": 1, "x": 0}, {"id": 2, "x": 5}]


# ------------------------------------------------------------------- integer keys: the value prefilter
# A merge on one integer-valued key column tests each dataset row's value before it builds the key string. It
# must never pass over a row a source key matches, whatever the integer type.

INTEGER_KEYS = [
    ("int8", pa.array([-128, -1, 0, 127], pa.int8())),
    ("uint8", pa.array([0, 1, 200, 255], pa.uint8())),
    ("int32", pa.array([-(2 ** 31), -5, 5, 2 ** 31 - 1], pa.int32())),
    ("uint64", pa.array([0, 2 ** 63 - 1, 2 ** 63, 2 ** 64 - 1], pa.uint64())),
    ("int64", pa.array([-(2 ** 63), -1, 1, 2 ** 63 - 1], pa.int64())),
    ("timestamp", pa.array([0, 1, 1_700_000_000_000_000, -5], pa.timestamp("us"))),
    ("date32", pa.array([0, 1, 19_000, -3], pa.date32())),
]


@pytest.mark.parametrize("name,keys", INTEGER_KEYS, ids=[k for k, _ in INTEGER_KEYS])
def test_an_integer_key_merge_matches_every_key_of_its_type(tmp_path, name, keys):
    lance.write_dataset(pa.table({"k": keys, "v": [0, 0, 0, 0]}), tmp_path / "d", max_rows_per_file=2)
    # the source updates keys 0, 2 and 3 (two batches) and inserts a null key, which matches nothing
    source = pa.Table.from_batches([
        pa.record_batch({"k": keys.take([3]), "v": [3]}),
        pa.record_batch({"k": pa.concat_arrays([keys.take([0, 2]), pa.nulls(1, keys.type)]), "v": [1, 2, 9]}),
    ])
    out = (lance.dataset(tmp_path / "d").merge_insert("k").when_matched_update_all().when_not_matched_insert_all()
           .execute(source))
    assert (out["num_updated_rows"], out["num_inserted_rows"]) == (3, 1)
    got = {r["k"]: r["v"] for r in lance.dataset(tmp_path / "d").to_table().to_pylist() if r["k"] is not None}
    assert got == dict(zip(keys.to_pylist(), [1, 0, 2, 3]))
