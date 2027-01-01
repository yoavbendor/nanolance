"""How a vector index build sizes itself on a small table, against pylance.

pylance 12 refuses a build whose table has too few vectors: fewer than the partitions asked for, or than an
IVF_PQ codebook's 2^num_bits codes; and it refuses ``train=False``. pylance 15 (vector.rs
``supported_num_partitions``, create.rs ``should_train_index``) trains fewer partitions instead, and records
the index untrained (a definition in the manifest, no files) when it cannot train it at all. nanolance does
as the installed pylance does, under the profile the tests run with: the same error, or an index of the
same rows, fragments, partition count, details and dataset version.
"""

from __future__ import annotations

import shutil

import numpy as np
import pyarrow as pa
import pytest

import nanolance.lance as nl
from tests.support import require_pylance

CASES = [
    (100, {"index_type": "IVF_FLAT", "num_partitions": 200}),
    (100, {"index_type": "IVF_PQ", "num_partitions": 2, "num_sub_vectors": 4}),
    (1000, {"index_type": "IVF_PQ", "num_partitions": 8, "num_sub_vectors": 4}),
    (600, {"index_type": "IVF_SQ", "num_partitions": 900}),
    (1000, {"index_type": "IVF_PQ", "num_partitions": 10, "num_sub_vectors": 8, "train": False}),
    (0, {"index_type": "IVF_RQ", "num_partitions": 2}),
    (300, {"index_type": "IVF_HNSW_PQ", "num_partitions": 4, "num_sub_vectors": 4, "metric": "cosine"}),
]


def _table(n: int) -> pa.Table:
    values = np.random.default_rng(n).standard_normal((n, 16)).astype(np.float32)
    return pa.table({"id": pa.array(range(n), pa.int64()),
                     "vec": pa.FixedSizeListArray.from_arrays(pa.array(values.ravel(), pa.float32()), 16)})


def _outcome(lance, lib, path: str, n: int, build: dict):
    """The build's error (type and message, without pylance's source location), or what it made."""
    try:
        lib.write_dataset(_table(n), path).create_index("vec", **build)
    except Exception as e:  # compared with pylance's below: a difference fails the test
        return type(e).__name__, str(e).split(", /")[0]
    [index] = nl.dataset(path).describe_indices()
    stats = lance.dataset(path).stats.index_stats("vec_idx")["indices"]
    partitions = stats[0].get("num_partitions") if stats and stats[0] else None
    details = {k: v for k, v in index.details.items() if k != "runtime_hints"}
    return (index.num_rows_indexed, sorted(index.segments[0].fragment_ids), partitions, details,
            lance.dataset(path).version)


@pytest.mark.parametrize("n,build", CASES, ids=lambda c: str(c) if isinstance(c, int) else
                         "-".join(str(v) for v in c.values()))
def test_small_table_builds_as_pylance(tmp_path, n, build):
    lance = require_pylance()
    want = _outcome(lance, lance, str(tmp_path / "p.lance"), n, build)
    got = _outcome(lance, nl, str(tmp_path / "n.lance"), n, build)
    assert got == want


def test_untrained_index_trains_on_optimize_by_either_engine(tmp_path):
    """An index nanolance records untrained (Lance 15's train=False) is one pylance 15 reads, searches and trains,
    and that nanolance trains the same way: the same partitions and segments from either engine's optimize."""
    lance = require_pylance()
    if int(lance.__version__.split(".")[0]) < 15:
        with pytest.raises(NotImplementedError, match="train=False"):
            nl.write_dataset(_table(300), str(tmp_path / "d.lance")).create_index(
                "vec", index_type="IVF_PQ", num_partitions=2, num_sub_vectors=4, train=False)
        return
    seed = str(tmp_path / "seed.lance")
    nl.write_dataset(_table(300), seed).create_index("vec", index_type="IVF_PQ", num_partitions=2,
                                                      num_sub_vectors=4, train=False)
    key = _table(1).column("vec")[0].values.to_numpy()
    nearest = {"column": "vec", "q": key, "k": 5}
    assert lance.dataset(seed).to_table(nearest=nearest, columns=["id"]) == \
        nl.dataset(seed).to_table(nearest=nearest, columns=["id"])
    nl.write_dataset(_table(600), seed, mode="append")
    results = []
    for name, lib in (("theirs", lance), ("ours", nl)):
        path = str(tmp_path / name)
        shutil.copytree(seed, path)
        lib.dataset(path).optimize.optimize_indices()
        [index] = lance.dataset(path).describe_indices()
        stats = lance.dataset(path).stats.index_stats("vec_idx")
        results.append((sorted(sorted(s.fragment_ids) for s in index.segments), stats["num_unindexed_rows"],
                        stats["indices"][0]["num_partitions"]))
    assert results[1] == results[0]
    assert results[0][1] == 0
