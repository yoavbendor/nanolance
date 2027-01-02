"""Backward compatibility: every dataset in the checked-in corpus stays readable and writable.

``compat_corpus/<writer>-<version>/`` holds small datasets written by one engine at one version (pylance
12.0.0, pylance 15.0.0, nanolance 0.2.0, ...; ``tools/compat_corpus.py`` writes them, and a directory is never
rewritten). On every build, for every dataset:

1. nanolance reads it to the rows, indices and row count its writer recorded;
2. nanolance changes a copy (append, delete, update, a partial-schema merge_insert) and reads back exactly
   the rows a pyarrow model of those changes gives;
3. the pylance installed in the test job, when it is at least as new as the dataset's writer, reopens the
   copy nanolance changed, validates it, reads the same rows, answers its indexed queries as a scan does,
   and appends to it; nanolance reads that back.

Step 3 is the mixed-writer sequence that once broke: nanolance copied pylance 15's manifest field 23 (an
offset into the manifest file) into its own manifests, and pylance 15 panicked opening them. CI runs this
file under pylance 12 and under the newest stable pylance, so both directions are covered for both.
"""

from __future__ import annotations

import json
import re
import shutil
from pathlib import Path

import pyarrow as pa
import pyarrow.compute as pc
import pytest

import nanolance.lance as nl
from tests.support import require_pylance

CORPUS = Path(__file__).resolve().parent / "compat_corpus"


def _load_tool():
    import importlib.util

    tool = Path(__file__).resolve().parents[3] / "tools" / "compat_corpus.py"
    if not tool.exists():  # the tests copied away from the repository: the helpers are duplicated below
        return None
    spec = importlib.util.spec_from_file_location("compat_corpus", tool)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def _digest(tbl: pa.Table) -> str:
    import hashlib

    rows = tbl.sort_by("id").to_pylist()
    return hashlib.sha256(json.dumps(rows, sort_keys=True, default=repr).encode()).hexdigest()


def _table(n: int, start: int) -> pa.Table:
    tool = _load_tool()
    if tool is not None:
        return tool.table(n, start)
    import numpy as np

    ids = np.arange(start, start + n)
    rng = np.random.default_rng(start)
    return pa.table({
        "id": pa.array(ids, pa.int64()),
        "f": pa.array([None if i % 7 == 0 else i * 0.5 for i in ids], pa.float64()),
        "cat": pa.array([f"c{i % 5}" for i in ids]),
        "text": pa.array([f"row {i} " + ("apple" if i % 3 == 0 else "pear") for i in ids]),
        "tags": pa.array([[int(i % 4), int(i % 9)] if i % 6 else None for i in ids], pa.list_(pa.int32())),
        "st": pa.array([{"a": int(i), "b": f"b{i % 11}"} for i in ids]),
        "vec": pa.FixedSizeListArray.from_arrays(pa.array(rng.standard_normal(n * 8).astype(np.float32)), 8),
    })


def _version(text: str) -> tuple:
    return tuple(int(p) for p in text.split("+")[0].split("-")[0].split(".")[:3])


def _cases():
    out = []
    for directory in sorted(d for d in CORPUS.iterdir() if d.is_dir()):
        expected = json.loads((directory / "expected.json").read_text())
        for name, facts in sorted(expected["datasets"].items()):
            out.append(pytest.param(directory, name, expected, facts, id=f"{directory.name}/{name}"))
    return out


CASES = _cases()

# Datasets nanolance does not write yet, each refused with Lance's own message rather than changed wrongly.
# An entry comes off when nanolance learns the feature (notes/LANCE_CATCHUP_PLAN.md); the test then fails
# until it does.
WRITE_REFUSED: dict = {
    # ("pylance-15.0.0", "stable_row_ids_indexed") was here until nanolance wrote writer flag ROW_ADDR_INDICES
    # (1 << 18): test_row_addr_indices.py.
    # Independent covering fields (flags 7 and 13): nanolance reads them; it cannot maintain an index's carried
    # columns, so it refuses to write, as Lance asks of a writer without bit 13 (test_covering_fields.py).
    ("pylance-15.0.0", "covering_index"): re.escape(
        "Not supported: This dataset cannot be written by this version of Lance. Please upgrade Lance to write "
        "to this dataset.\n Flags: 8320"),
}


# The reopen test runs where nanolance's changes succeed: the refused datasets are checked, refused and left
# unchanged, by test_nanolance_changes_each_writers_dataset.
REOPEN_CASES = [c for c in CASES if (c.values[0].name, c.values[1]) not in WRITE_REFUSED]


def _index_names(ds) -> list:
    return sorted(i["name"] for i in ds.list_indices())


@pytest.mark.parametrize("directory,name,expected,facts", CASES)
def test_nanolance_reads_what_each_writer_wrote(directory, name, expected, facts):
    ds = nl.dataset(str(directory / f"{name}.lance"))
    rows = ds.to_table()
    assert (rows.num_rows, _digest(rows)) == (facts["rows"], facts["digest"])
    assert ds.count_rows() == facts["rows"]
    assert _index_names(ds) == facts["indices"]
    assert ds.to_table(filter="id = 5").num_rows == 1
    for f in ("f > 100", "f < 3", "f IS NULL", "text = 'row 9 apple'"):  # the zonemap column, and the indexed text column
        assert ds.to_table(filter=f, columns=["id"]).num_rows == ds.to_table(
            filter=f, columns=["id"], use_scalar_index=False).num_rows, f
    assert sorted(ds.to_table(filter="cat = 'c3'", columns=["id"]).column("id").to_pylist()) == sorted(
        rows.filter(pc.equal(rows.column("cat"), "c3")).column("id").to_pylist())


@pytest.mark.parametrize("directory,name,expected,facts", CASES)
def test_each_versions_transaction_is_read_without_its_transaction_file(directory, name, expected, facts, tmp_path):
    """The transaction inline in the manifest: field 21 (pylance 12), field 23 (pylance 15). nanolance writes
    only the transaction file, so its own versions have none once the file is gone."""
    path = tmp_path / f"{name}.lance"
    shutil.copytree(directory / f"{name}.lance", path)
    shutil.rmtree(path / "_transactions")
    transactions = nl.dataset(str(path)).get_transactions()
    assert len(transactions) == len(list((path / "_versions").glob("*.manifest")))
    if expected["writer"] == "pylance":
        assert all(t is not None for t in transactions)
        assert type(transactions[-1].operation).__name__ == "Overwrite"
    else:
        assert all(t is None for t in transactions)


def _nanolance_changes(path: str) -> None:
    """Append, delete, update and a partial-schema merge_insert, one version each."""
    nl.write_dataset(_table(30, 10_000), path, mode="append")
    nl.dataset(path).delete("id % 10 = 4")
    nl.dataset(path).update({"f": "f * 2"}, where="id < 20")
    (nl.dataset(path).merge_insert("id").when_matched_update_all().when_not_matched_insert_all()
     .execute(pa.table({"id": pa.array([5, 15, 20_000], pa.int64()), "cat": ["m", "m", "new"]})))


def _model(original: pa.Table) -> pa.Table:
    """What _nanolance_changes leaves, computed with pyarrow alone."""
    t = pa.concat_tables([original, _table(30, 10_000).cast(original.schema)])
    ids = t.column("id")
    t = t.filter(pc.not_equal(pc.subtract(ids, pc.multiply(pc.divide(ids, 10), 10)), 4))  # id % 10 != 4
    low = pc.less(t.column("id"), 20)
    t = t.set_column(t.schema.get_field_index("f"), "f", pc.if_else(low, pc.multiply(t.column("f"), 2), t.column("f")))
    hit = pc.is_in(t.column("id"), pa.array([5, 15], pa.int64()))
    t = t.set_column(t.schema.get_field_index("cat"), "cat", pc.if_else(hit, "m", t.column("cat")))
    inserted = {f.name: pa.nulls(1, f.type) for f in t.schema}
    inserted["id"], inserted["cat"] = pa.array([20_000], pa.int64()), pa.array(["new"])
    return pa.concat_tables([t, pa.table(inserted, schema=t.schema)])


@pytest.mark.parametrize("directory,name,expected,facts", CASES)
def test_nanolance_changes_each_writers_dataset(directory, name, expected, facts, tmp_path):
    path = str(tmp_path / f"{name}.lance")
    shutil.copytree(directory / f"{name}.lance", path)
    refused = WRITE_REFUSED.get((directory.name, name))
    if refused is not None:
        with pytest.raises(OSError, match=refused):
            _nanolance_changes(path)
        assert _digest(nl.dataset(path).to_table()) == facts["digest"]  # left as it was
        return
    original = nl.dataset(path).to_table()
    _nanolance_changes(path)
    ds = nl.dataset(path)
    assert _digest(ds.to_table()) == _digest(_model(original))
    assert set(facts["indices"]) <= set(_index_names(ds))  # every index survives the changes


@pytest.mark.parametrize("directory,name,expected,facts", REOPEN_CASES)
def test_pylance_reopens_what_nanolance_changed(directory, name, expected, facts, tmp_path):
    lance = require_pylance()
    if expected["writer"] == "pylance" and _version(lance.__version__) < _version(expected["version"]):
        pytest.skip(f"pylance {lance.__version__} is older than the dataset's writer ({expected['version']})")
    path = str(tmp_path / f"{name}.lance")
    shutil.copytree(directory / f"{name}.lance", path)
    original = nl.dataset(path).to_table()
    _nanolance_changes(path)
    model = _model(original)

    ds = lance.dataset(path)  # the step that panicked in pylance 15 before field 23 was dropped
    ds.validate()
    assert _digest(ds.to_table()) == _digest(model)
    assert set(facts["indices"]) <= set(_index_names(ds))
    for f in ("id = 5", "id = 20000", "id < 40", "cat = 'c3'", "cat = 'm'", "f > 100"):
        indexed = sorted(ds.to_table(filter=f, columns=["id"]).column("id").to_pylist())
        scanned = sorted(ds.to_table(filter=f, columns=["id"], use_scalar_index=False).column("id").to_pylist())
        assert indexed == scanned, f
    if "text_idx" in facts["indices"]:
        fts = sorted(ds.to_table(full_text_query="apple", columns=["id"]).column("id").to_pylist())
        assert fts == sorted(model.filter(pc.match_substring(model.column("text"), "apple")).column("id").to_pylist())

    # and back: pylance appends, nanolance reads every row
    lance.write_dataset(_table(5, 30_000), path, mode="append")
    back = nl.dataset(path).to_table()
    assert back.num_rows == model.num_rows + 5
    assert _digest(back.filter(pc.less(back.column("id"), 30_000))) == _digest(model)
