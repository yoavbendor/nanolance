"""Covering fields: the columns an index carries values for, as Lance 15 records them.

Lance 15 accepts an index whose covering fields are not a trailing slice of its fields, and records it
under reader and writer flags 7 and 13 (FLAG_COVERED_INDEX_METADATA, FLAG_INDEPENDENT_COVERING_FIELDS):
each index's ``fields`` then holds only its keys, and ``covering_fields`` is a separate list. nanolance
reads such a dataset: it picks an index for a column only when the index has that one field, which is its
key under either layout. Bit 13 needs bits 7 and 13 in both words, or the manifest is corrupt.

nanolance writes these datasets as Lance 15 does (manifest_build.rs): each commit derives flags 7 and 13 from
the indices it keeps, never inheriting them, and stores each index in the layout they name. An index
depends on its keyed and its carried columns (a carried column dropped drops it; an update of one takes
the fragments out of it). No builder writes carried values, so under the lance15 profile compaction leaves
a covered index as it was and optimize skips it (or refuses it by name), as Lance 15 does.

The datasets pylance 15 wrote are in the compat corpus (``pylance-15.0.0/covering_index*``), so these run
under every pylance: against pylance 15 itself where it is installed, otherwise against what it wrote.
"""

from __future__ import annotations

import contextlib
import shutil
from pathlib import Path

import pytest

import pyarrow as pa

import nanolance
import nanolance.lance as nl
from tests.test_feature_flags import READ_REFUSED, both_engines, flagged, lance_major, latest_manifest, refusal

CORPUS = Path(__file__).parent / "compat_corpus" / "pylance-15.0.0"
COVERING = (1 << 7) | (1 << 13)
PAIR_CORRUPT = ("Encountered corrupt file manifest: Independent covering fields require their bit and the "
                "covered index metadata bit in both reader and writer feature flags")


@pytest.fixture(scope="module")
def lance():
    from tests.support import require_pylance

    return require_pylance()


@contextlib.contextmanager
def _profile(name: str):
    """nanolance behaves as `name` ("lance12", "lance15") inside; the suite's profile again after."""
    before = nanolance.get_compat()
    nanolance.set_compat(name)
    try:
        yield
    finally:
        nanolance.set_compat(before)


def _copy(name: str, tmp_path) -> str:
    path = str(tmp_path / name)
    shutil.copytree(CORPUS / name, path)
    return path


def _ids(ds, where: str, **kw) -> list:
    return sorted(ds.to_table(filter=where, columns=["id"], **kw).column("id").to_pylist())


@pytest.mark.parametrize("name", ["covering_index.lance", "covering_index_suffix.lance"])
def test_nanolance_reads_pylance_15s_covering_index(lance, tmp_path, name):
    """Both layouts: every row, and each filter's rows with the index and without it. The index keyed on cat
    answers a cat filter in either layout, as pylance 15's does; it does not answer one on id, which it only
    carries."""
    path = _copy(name, tmp_path)
    ds = nl.dataset(path)
    assert ds.count_rows() == 600
    assert [i["name"] for i in ds.list_indices()] == ["cat_idx"]
    for where in ("cat = 'c3'", "cat in ('c1', 'c4')", "id = 5", "id < 40"):
        assert _ids(ds, where) == _ids(ds, where, use_scalar_index=False), where
    key_plan = ds.scanner(filter="cat = 'c3'", columns=["id"]).explain_plan()
    carried_plan = ds.scanner(filter="id = 5", columns=["id"]).explain_plan()
    # Independent: fields = [cat]. Suffix: fields = [cat, id] with id carried. Keyed on cat either way, so the
    # index is selected by its key (Lance's indexed_fields), not by its stored fields.
    assert "ScalarIndexQuery" in key_plan and "cat_idx" in key_plan, key_plan
    assert "ScalarIndexQuery" not in carried_plan, carried_plan
    if lance_major() >= 15:
        py = lance.dataset(path)
        for where in ("cat = 'c3'", "id = 5"):
            assert _ids(ds, where) == _ids(py, where), where
            py_plan = py.scanner(filter=where, columns=["id"]).explain_plan()
            nl_plan = ds.scanner(filter=where, columns=["id"]).explain_plan()
            assert ("ScalarIndexQuery" in nl_plan) == ("ScalarIndexQuery" in py_plan), (where, nl_plan, py_plan)


def _stored(path: str) -> tuple:
    """The newest manifest as Lance reads it: its reader and writer words, and each index as stored (name,
    fields, covering fields, fragments), sorted by name."""
    import struct

    from nanolance.lance._transactions import _fields, _index

    data = Path(latest_manifest(path)).read_bytes()
    pos = struct.unpack("<Q", data[-16:-8])[0]
    (length,) = struct.unpack("<I", data[pos:pos + 4])
    top = {}
    for number, _, value in _fields(data[pos + 4:pos + 4 + length]):
        top.setdefault(number, value)
    indices = []
    if 6 in top:  # the index section: [u32 length][IndexSection]
        (size,) = struct.unpack("<I", data[top[6]:top[6] + 4])
        for number, _, value in _fields(data[top[6] + 4:top[6] + 4 + size]):
            if number == 1:
                index = _index(bytes(value))
                indices.append((index.name, list(index.fields), list(index.covering_fields),
                                sorted(index.fragment_ids or [])))
    return top.get(9, 0), top.get(10, 0), sorted(indices)


OPTIMIZE_REFUSED = ("LanceError(Index): Optimizing index 'cat_idx' is not supported: it declares covering fields [0], "
                    "which no index builder writes or preserves yet")
# Each write on the corpus datasets, as a function of (engine, dataset, path).
WRITES = {
    "append": lambda m, ds, path: m.write_dataset(ds.to_table().slice(0, 5), path, mode="append"),
    "delete": lambda m, ds, path: ds.delete("id < 10"),
    "update_carried": lambda m, ds, path: ds.update({"id": "id + 1000"}, where="id < 10"),
    "update_key": lambda m, ds, path: ds.update({"cat": "'zz'"}, where="id < 10"),
    "optimize_indices": lambda m, ds, path: ds.optimize.optimize_indices(),
    "optimize_named": lambda m, ds, path: ds.optimize.optimize_indices(index_names=["cat_idx"]),
    "compact": lambda m, ds, path: ds.optimize.compact_files(target_rows_per_fragment=100000),
    "replace_index": lambda m, ds, path: ds.create_scalar_index("cat", "BTREE", name="cat_idx", replace=True),
    "other_index": lambda m, ds, path: ds.create_scalar_index("id", "BTREE"),
    "drop_carried": lambda m, ds, path: ds.drop_columns(["id"]),
    "drop_index": lambda m, ds, path: ds.drop_index("cat_idx"),
    "overwrite": lambda m, ds, path: m.write_dataset(ds.to_table(), path, mode="overwrite"),
}
# What pylance 15.0.0 stores after each (reader word; writer word equal), measured on copies of the corpus.
ALL = [0, 1, 2]
INDEPENDENT = [("cat_idx", [2], [0], ALL)]
SUFFIX = [("cat_idx", [2, 0], [0], ALL)]
PYLANCE_15_STORES = {
    "covering_index.lance": {
        "append": (COVERING, INDEPENDENT), "delete": (COVERING | 1, INDEPENDENT),
        "update_carried": (COVERING | 1, INDEPENDENT), "update_key": (COVERING | 1, INDEPENDENT),
        "optimize_indices": (COVERING, INDEPENDENT), "compact": (COVERING, INDEPENDENT),
        "replace_index": (0, [("cat_idx", [2], [], ALL)]),
        "other_index": (COVERING, INDEPENDENT + [("id_idx", [0], [], ALL)]),
        "drop_carried": (0, []), "drop_index": (0, []), "overwrite": (0, []),
    },
    "covering_index_suffix.lance": {
        "append": (1 << 7, SUFFIX), "delete": ((1 << 7) | 1, SUFFIX),
        "update_carried": ((1 << 7) | 1, SUFFIX), "update_key": ((1 << 7) | 1, SUFFIX),
        "optimize_indices": (1 << 7, SUFFIX), "compact": (1 << 7, SUFFIX),
        "replace_index": (0, [("cat_idx", [2], [], ALL)]),
        "other_index": (1 << 7, SUFFIX + [("id_idx", [0], [], ALL)]),
        "drop_carried": (0, []), "drop_index": (0, []), "overwrite": (0, []),
    },
}
# Lance 15's maintenance of a covered index (compaction, optimize); the lance12 profile keeps nanolance's own.
LANCE_15_MAINTENANCE = {"optimize_indices", "optimize_named", "compact"}


def _write(module, name: str, op: str, tmp_path, tag: str):
    """`op` on a copy of corpus dataset `name`: its path and what the manifest then stores, or the error."""
    path = str(tmp_path / f"{tag}-{name}")
    shutil.copytree(CORPUS / name, path)
    try:
        WRITES[op](module, module.dataset(path), path)
    except (OSError, ValueError) as error:
        return path, (type(error).__name__, str(error).split(", /")[0])
    reader, writer, indices = _stored(path)
    assert reader == writer
    return path, (reader, indices)


# The writes whose outcome is the same under either profile, and those that are Lance 15's under lance15.
CASES = [(op, profile) for op in sorted(WRITES) for profile in ("lance12", "lance15")
         if profile == "lance15" or op not in LANCE_15_MAINTENANCE]


@pytest.mark.parametrize(("op", "profile"), CASES, ids=[f"{op}-{profile}" for op, profile in CASES])
@pytest.mark.parametrize("name", ["covering_index.lance", "covering_index_suffix.lance"])
def test_nanolance_writes_pylance_15s_covering_index_as_pylance_15(lance, tmp_path, name, op, profile):
    """Each write on both layouts stores the flags and indices pylance 15 stores, the reads after it are the
    same with the index and without it, and pylance 15 reads what nanolance wrote with the same rows. Writing a
    dataset is a capability, not a profile's behaviour, so both profiles store the same."""
    with _profile(profile):
        path, stored = _write(nl, name, op, tmp_path, "n")
    expected = ("OSError", OPTIMIZE_REFUSED) if op == "optimize_named" else PYLANCE_15_STORES[name][op]
    assert stored == expected
    if op == "optimize_named":
        return
    ds = nl.dataset(path)
    wheres = ["cat = 'c1'", "id < 40"] if "id" in ds.schema.names else ["cat = 'c1'"]
    for where in wheres:
        assert sorted(ds.to_table(filter=where).to_pylist(), key=str) == \
            sorted(ds.to_table(filter=where, use_scalar_index=False).to_pylist(), key=str), where
    if lance_major() >= 15:
        ppath, py_stored = _write(lance, name, op, tmp_path, "p")
        assert py_stored == stored
        for where in wheres:
            assert lance.dataset(path).count_rows(filter=where) == lance.dataset(ppath).count_rows(filter=where)


def test_the_lance12_profile_keeps_its_own_covered_index_maintenance(tmp_path):
    """Under the lance12 profile compaction treats a covered index as nanolance always has (Lance 12 refuses to
    remap one): the rewritten fragments leave its coverage, and its declaration stays."""
    with _profile("lance12"):
        path, stored = _write(nl, "covering_index_suffix.lance", "compact", tmp_path, "n")
        assert stored == (1 << 7, [("cat_idx", [2, 0], [0], [])])
        assert nl.dataset(path).count_rows(filter="cat = 'c1'") == 120


def _declare(module, index_class, uri: str, column: str, name: str, fields: list, covering: list) -> None:
    """A BTREE `name` on `column`, then a CreateIndex that re-declares it with `fields` and `covering`."""
    ds = module.dataset(uri)
    ds.create_scalar_index(column, "BTREE", name=name)
    ds = module.dataset(uri)
    segment = next(i for i in ds.describe_indices() if i.name == name).segments[0]
    index = index_class(uuid=segment.uuid, name=name, fields=fields, dataset_version=ds.version, fragment_ids={0},
                        index_version=0, covering_fields=covering)
    module.LanceDataset.commit(uri, module.LanceOperation.CreateIndex(new_indices=[index], removed_indices=[]),
                               read_version=ds.version)


# Covering declarations committed in turn (name, column, fields, covering; ("drop", name) drops one), and the
# reader word and stored indices pylance 15.0.0 ends with. Field ids: meta 0, x 1, y 2.
TRANSITIONS = {
    "independent-then-suffix-then-drop": ([("A", "meta", [0], [1]), ("B", "y", [2, 1], [1]), ("drop", "A")],
                                          (COVERING, [("B", [2], [1])])),
    "suffix-then-independent": ([("B", "y", [2, 1], [1]), ("A", "meta", [0], [1])],
                                (COVERING, [("A", [0], [1]), ("B", [2], [1])])),
    "key-also-carried": ([("A", "meta", [0], [0]), ("B", "y", [2, 1], [1]), ("drop", "A")],
                         (COVERING, [("B", [2], [1])])),
    "suffix-only": ([("B", "y", [2, 1], [1])], (1 << 7, [("B", [2, 1], [1])])),
    "tail-shaped": ([("A", "meta", [0, 1], [1]), ("C", "y", [2], [1])],
                    (COVERING, [("A", [0], [1]), ("C", [2], [1])])),
    "carried-field-not-in-schema": ([("A", "meta", [0], [99])], (COVERING, [("A", [0], [99])])),
    # B's keys [2, 1] end with its covering field: stored keys-only under 13, it reads back as [2, 1, 1] (Lance's
    # restore_suffix_layout), so once A goes it is stored in the suffix layout with both its keys.
    "keys-end-with-carried": ([("A", "meta", [0], [2]), ("B", "y", [2, 1, 1], [1]), ("drop", "A")],
                              (1 << 7, [("B", [2, 1, 1], [1])])),
}


def _transition(module, index_class, uri: str, steps) -> tuple:
    module.write_dataset(pa.table({"meta": ["a", "b", "c"], "x": [1, 2, 3], "y": [4, 5, 6]}), uri)
    for step in steps:
        if step[0] == "drop":
            module.dataset(uri).drop_index(step[1])
        else:
            _declare(module, index_class, uri, step[1], step[0], step[2], step[3])
    reader, writer, indices = _stored(uri)
    assert reader == writer
    return reader, [index[:3] for index in indices]


@pytest.mark.parametrize("case", sorted(TRANSITIONS))
def test_covering_commits_store_the_layout_pylance_15_stores(lance, tmp_path, case):
    """Lance 15's CreateIndex with covering fields (lance15 profile): flags 7 and 13 derived afresh from the
    indices kept, each index stored in the layout they name (keys only under 13). An entry read back keys-only
    keeps needing bit 13 (Lance's restore_suffix_layout), so the bit stays until that entry goes."""
    from nanolance.lance._transactions import Index

    steps, expected = TRANSITIONS[case]
    with _profile("lance15"):  # Lance 12's checks of a covering commit: test_small_items_2.py
        nano = _transition(nl, Index, str(tmp_path / "n.lance"), steps)
    assert nano == expected
    if lance_major() >= 15:
        from tests.support import pylance_name

        assert _transition(lance, pylance_name(lance, "Index"), str(tmp_path / "p.lance"), steps) == nano
    # Lance 15 appends to what nanolance wrote, and reads it back.
    if lance_major() >= 15:
        lance.dataset(str(tmp_path / "n.lance")).insert(pa.table({"meta": ["z"], "x": [9], "y": [9]}))
        assert lance.dataset(str(tmp_path / "n.lance")).count_rows() == 4


def test_a_covering_commit_keeps_its_transaction_in_the_suffix_layout(lance, tmp_path):
    """A transaction file holds the suffix layout only (keys, then the covering fields), whatever the manifest
    stores: pylance 15 reads nanolance's CreateIndex as the keys and covering fields it declared."""
    from nanolance.lance._transactions import Index

    uri = str(tmp_path / "n.lance")
    with _profile("lance15"):
        nl.write_dataset(pa.table({"meta": ["a", "b", "c"], "x": [1, 2, 3]}), uri)
        _declare(nl, Index, uri, "meta", "meta_idx", [0], [0])
    assert _stored(uri)[2] == [("meta_idx", [0], [0], [0])]  # the manifest: keys only, under flag 13
    reader = lance if lance_major() >= 15 else nl  # pylance 12 cannot open it (flag 13)
    created = reader.dataset(uri).read_transaction(reader.dataset(uri).version).operation.new_indices[0]
    assert (list(created.fields), list(created.covering_fields)) == ([0, 0], [0])


def test_flags_7_and_13_open_where_pylance_knows_them(lance, tmp_path):
    """A dataset flagged for independent covering fields and holding no such index: nanolance reads it under
    either profile; pylance 15 reads it, pylance 12 refuses the reader bit it does not know."""
    (nano, npath), (py, ppath) = both_engines(lance, tmp_path, reader=COVERING, writer=COVERING)
    assert nano.dataset(npath).count_rows() == 3
    assert nano.dataset(ppath).to_table().num_rows == 3
    if lance_major() >= 15:
        assert py.dataset(npath).count_rows() == 3
    else:
        assert refusal(lambda: py.dataset(ppath)) == (ValueError, READ_REFUSED.format(COVERING))


@pytest.mark.parametrize(("reader", "writer"), [(COVERING, 1 << 7), (1 << 7, COVERING), (1 << 13, 1 << 13),
                                                (COVERING, 1 << 13)],
                         ids=["writer-lacks-13", "reader-lacks-13", "no-bit-7", "writer-lacks-7"])
def test_bit_13_without_its_pair_is_corrupt(lance, tmp_path, reader, writer):
    """Lance 15's validate_paired_feature_flags: bit 13 anywhere needs bits 7 and 13 in both words."""
    path = flagged(nl, str(tmp_path / "n.lance"), reader, writer)
    assert refusal(lambda: nl.dataset(path)) == (ValueError, PAIR_CORRUPT)
    if lance_major() >= 15:
        ppath = flagged(lance, str(tmp_path / "p.lance"), reader, writer)
        assert refusal(lambda: lance.dataset(ppath)) == (ValueError, PAIR_CORRUPT)


def test_the_covering_corpus_is_what_pylance_15_wrote():
    """The flags the corpus records: 7 and 13 for the independent layout, 7 alone for the suffix."""
    from tests.test_feature_flags import latest_manifest

    def words(name: str) -> tuple:
        import struct

        data = Path(latest_manifest(str(CORPUS / name))).read_bytes()
        pos = struct.unpack("<Q", data[-16:-8])[0]
        (length,) = struct.unpack("<I", data[pos:pos + 4])
        body, at, found = data[pos + 4:pos + 4 + length], 0, {}
        while at < len(body):  # a top-level walk of the manifest's fields
            key, at = _varint(body, at)
            wire, number = key & 7, key >> 3
            if wire == 0:
                value, at = _varint(body, at)
                found[number] = value
            elif wire == 2:
                size, at = _varint(body, at)
                at += size
            elif wire == 1:
                at += 8
            else:
                at += 4
        return found.get(9, 0), found.get(10, 0)

    assert words("covering_index.lance") == (COVERING, COVERING)
    assert words("covering_index_suffix.lance") == (1 << 7, 1 << 7)


def _varint(data: bytes, at: int) -> tuple:
    value, shift = 0, 0
    while True:
        byte = data[at]
        at += 1
        value |= (byte & 0x7F) << shift
        shift += 7
        if byte < 0x80:
            return value, at


# Covering commits under the lance12 profile (fields, covering) and what pylance 12.0.0 does with each: the
# stored reader word and index, or its refusal. Field ids: meta 0, x 1, y 2.
LANCE_12_COMMITS = {
    "trailing-one": ([0, 1], [1], (1 << 7, [("meta_idx", [0, 1], [1])])),
    "trailing-two": ([0, 1, 2], [1, 2], (1 << 7, [("meta_idx", [0, 1, 2], [1, 2])])),
    "not-trailing": ([0, 1], [0], "Invalid user input: index 'meta_idx' declares covering fields [0] which are not "
                                  "the trailing entries of [0, 1]; covering fields must come last"),
    "repeated": ([0, 1, 1], [1, 1], "Invalid user input: index 'meta_idx' declares covering field 1 more than once "
                                    "in [1, 1]"),
    "no-key": ([1], [1], "Invalid user input: index 'meta_idx' declares covering fields [1] but its fields are [1]; "
                         "at least one field must remain indexed"),
}


def _lance12_commit(module, index_class, uri: str, fields: list, covering: list):
    module.write_dataset(pa.table({"meta": ["a", "b", "c"], "x": [1, 2, 3], "y": [4, 5, 6]}), uri)
    try:
        _declare(module, index_class, uri, "meta", "meta_idx", fields, covering)
    except OSError as error:
        return str(error).split(", /")[0]
    reader, writer, indices = _stored(uri)
    assert reader == writer
    return reader, [index[:3] for index in indices]


@pytest.mark.parametrize("case", sorted(LANCE_12_COMMITS))
def test_lance12_covering_commits_as_pylance_12(lance, tmp_path, case):
    """The lance12 profile commits what pylance 12 commits, in the suffix layout under flag 7, and refuses what
    it refuses with its message: nothing it commits needs flag 13, which pylance 12 cannot read."""
    from nanolance.lance._transactions import Index

    fields, covering, expected = LANCE_12_COMMITS[case]
    with _profile("lance12"):
        nano = _lance12_commit(nl, Index, str(tmp_path / "n.lance"), fields, covering)
    assert nano == expected
    if lance_major() < 15:
        from tests.support import pylance_name

        assert _lance12_commit(lance, pylance_name(lance, "Index"), str(tmp_path / "p.lance"), fields,
                               covering) == nano
