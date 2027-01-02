#!/usr/bin/env python3
"""Write the backward-compatibility corpus: small datasets of every shape nanolance must keep reading.

    python3 tools/compat_corpus.py --engine lance     --out bindings/python/tests/compat_corpus
    python3 tools/compat_corpus.py --engine nanolance --out bindings/python/tests/compat_corpus

Each run writes one directory named after the engine that wrote it and its version (``pylance-15.0.0``,
``nanolance-0.2.0``), holding one dataset per shape and ``expected.json``: each dataset's rows (as a digest of
its sorted rows), row count, index names and file format version, as the writing engine reads them back.

``bindings/python/tests/test_compat_corpus.py`` checks every checked-in directory on every build: nanolance
reads each dataset to the same digest, modifies a copy (append, delete, update, merge_insert, a new index),
and the pylance installed in that test job reopens the copy and agrees. A new corpus directory is added for
each Lance release nanolance catches up with and for each nanolance release (notes/LANCE_CATCHUP_PLAN.md);
one is never regenerated in place, since it stands for what that writer wrote. ``--add`` writes only the
shapes added to SHAPES since, into the directory of the same writer and version.
"""

from __future__ import annotations

import argparse
import dataclasses
import hashlib
import json
import sys
from pathlib import Path

import numpy as np
import pyarrow as pa

N = 600  # rows per dataset, in three fragments of 200


def table(n: int = N, start: int = 0) -> pa.Table:
    """Every column type the corpus checks: integers, floats with nulls, strings, a list, a struct, a vector."""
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


def digest(tbl: pa.Table) -> str:
    """The rows, sorted by id, as a stable digest (floats by repr)."""
    rows = tbl.sort_by("id").to_pylist()
    return hashlib.sha256(json.dumps(rows, sort_keys=True, default=repr).encode()).hexdigest()


def index_names(ds) -> list:
    try:
        return sorted(i.name for i in ds.describe_indices())
    except AttributeError:
        return sorted(i["name"] for i in ds.list_indices())


# Each shape: (name, write options, steps after the write). A step is (method, args) on the dataset object.
SHAPES = [
    ("plain", {}, [("delete", ("id % 10 = 3",))]),
    ("stable_row_ids", {"enable_stable_row_ids": True},
     [("delete", ("id % 10 = 3",)), ("update", ({"f": "f + 1"}, "id < 50"))]),
    ("scalar_indexes", {}, [
        ("create_scalar_index", ("id", "BTREE")), ("create_scalar_index", ("cat", "BITMAP")),
        ("create_scalar_index", ("text", "INVERTED")), ("create_scalar_index", ("f", "ZONEMAP")),
        ("delete", ("id % 10 = 3",))]),
    ("vector_index", {}, [("create_index", ("vec", "IVF_PQ"), {"num_partitions": 2, "num_sub_vectors": 2})]),
    ("deferred_compaction", {}, [
        ("create_scalar_index", ("id", "BTREE")), ("delete", ("id % 10 = 3",)),
        ("optimize.compact_files", (), {"target_rows_per_fragment": N, "defer_index_remap": True})]),
    ("stable_row_ids_indexed", {"enable_stable_row_ids": True}, [
        ("create_scalar_index", ("id", "BTREE")), ("delete", ("id % 10 = 3",))]),
    # Lance 15 records a vector index it does not train as a definition without files (pylance 12 and
    # nanolance refuse train=False, so their directories have no such dataset).
    ("untrained_vector_index", {}, [
        ("create_index", ("vec", "IVF_PQ"), {"num_partitions": 2, "num_sub_vectors": 2, "train": False})]),
    # Lance 15 accepts a CreateIndex whose covering fields (the columns an index carries) are not a trailing
    # slice of its fields, and records it under reader and writer flags 7 and 13 (independent covering
    # fields: `fields` holds only the keys). pylance 12 and nanolance refuse such a commit.
    ("covering_index", {}, [("declare_covering", ("cat", ["cat"], ["id"]))]),
    # ... and one whose carried fields end its fields: the suffix layout, flag 7 only.
    ("covering_index_suffix", {}, [("declare_covering", ("cat", ["cat", "id"], ["id"]))]),
]


def declare_covering(lance, path: Path, column: str, fields: list, covering: list) -> None:
    """A BTREE on `column`, committed again through CreateIndex with `fields` and `covering` (column names)."""
    lance.dataset(str(path)).create_scalar_index(column, "BTREE", name=f"{column}_idx")
    ds = lance.dataset(str(path))
    ids = {f.name(): f.id() for f in ds.lance_schema.fields()}
    built = ds.read_transaction(ds.version).operation.new_indices[0]  # its details and files, as built
    index = dataclasses.replace(built, fields=[ids[c] for c in fields], covering_fields=[ids[c] for c in covering])
    operation = lance.LanceOperation.CreateIndex(new_indices=[index], removed_indices=[])
    lance.LanceDataset.commit(str(path), operation, read_version=ds.version)


def write_shape(lance, path: Path, options: dict, steps: list) -> dict:
    """One shape's dataset at `path`, and its expected facts as the writer reads them back."""
    lance.write_dataset(table(), str(path), max_rows_per_file=N // 3, **options)
    for step in steps:
        method, args, kwargs = (step + ({},))[:3]
        if method == "declare_covering":
            declare_covering(lance, path, *args)
            continue
        target_object = lance.dataset(str(path))
        for part in method.split("."):
            target_object = getattr(target_object, part)
        target_object(*args, **kwargs)
    ds = lance.dataset(str(path))
    rows = ds.to_table()
    return {
        "rows": rows.num_rows, "digest": digest(rows), "indices": index_names(ds),
        "data_storage_version": getattr(ds, "data_storage_version", None),
        "stable_row_ids": bool(options.get("enable_stable_row_ids")),
    }


def generate(lance, engine: str, version: str, out: Path, add: bool = False) -> Path:
    """Every shape into a new directory; with `add`, only the shapes an existing directory of this writer
    lacks (a shape added to SHAPES later). A shape the writer refuses (NotImplementedError) is left out."""
    target = out / f"{engine}-{version}"
    if target.exists() and not add:
        sys.exit(f"{target} exists: a corpus directory stands for what its writer wrote, and is never rewritten")
    target.mkdir(parents=True, exist_ok=add)
    manifest = target / "expected.json"
    expected = json.loads(manifest.read_text()) if add and manifest.exists() else \
        {"writer": engine, "version": version, "datasets": {}}
    for name, options, steps in SHAPES:
        path = target / f"{name}.lance"
        if name in expected["datasets"] or path.exists():
            continue
        try:
            expected["datasets"][name] = write_shape(lance, path, options, steps)
        except NotImplementedError:
            import shutil

            shutil.rmtree(path, ignore_errors=True)
    manifest.write_text(json.dumps(expected, indent=1, sort_keys=True) + "\n")
    return target


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--engine", choices=["lance", "nanolance"], required=True)
    ap.add_argument("--out", type=Path, required=True)
    ap.add_argument("--add", action="store_true", help="write only the shapes this writer's directory lacks")
    args = ap.parse_args()
    if args.engine == "lance":
        import lance
        engine, version = "pylance", lance.__version__
    else:
        import nanolance
        import nanolance.lance as lance
        engine, version = "nanolance", nanolance.__version__
    print(generate(lance, engine, version, args.out, add=args.add))


if __name__ == "__main__":
    main()
