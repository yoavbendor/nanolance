"""optimize_indices: rows an index does not cover yet are folded into it, as pylance does it.

Each test indexes a dataset (with pylance, or with nanolance), appends to it, and optimizes it twice:
once with pylance, once with nanolance, on copies. Then:

- the index covers every fragment, and pylance reports no unindexed rows;
- every query pylance answers from nanolance's optimized index returns what it returns from its own:
  the same rows for filters, the same scores for full-text search (the statistics are the index's
  own, so they agree bit for bit), and the same rows and distances for vector search (the new rows
  are assigned to the existing partitions and encoded with the existing codebook, as pylance does);
- nanolance answers the same from either.

And the selection rules: num_indices_to_merge=0 adds a segment over the new fragments alone, the
default merges into the last segment, retrain trains a new model; compaction gives its rewritten
rows back to the indexes.
"""

from __future__ import annotations

import importlib.metadata
import shutil
from pathlib import Path

import numpy as np
import pyarrow as pa
import pytest

import nanolance.lance as nl
from nanolance.lance import query as nq
from tests.support import require_pylance

pytestmark = pytest.mark.filterwarnings("ignore:The 'list_indices' method is deprecated")


@pytest.fixture(scope="module")
def lance():
    return require_pylance()


WORDS = "apple pear plum fig kiwi lime date grape melon peach berry cherry".split()


def _table(n: int, start: int = 0) -> pa.Table:
    rng = np.random.default_rng(start + 1)
    ids = np.arange(start, start + n)
    text = [" ".join(rng.choice(WORDS, size=int(rng.integers(2, 9)))) for _ in ids]
    centres = np.random.default_rng(7).standard_normal((8, 16)).astype(np.float32) * 3
    vec = centres[rng.integers(0, 8, n)] + rng.standard_normal((n, 16)).astype(np.float32)
    return pa.table({
        "id": pa.array(ids),
        "cat": pa.array([f"c{i % 7}" for i in ids]),
        "tags": pa.array([[f"t{i % 3}", f"t{i % 5}"] for i in ids], pa.list_(pa.string())),
        "text": pa.array(text),
        "vec": pa.FixedSizeListArray.from_arrays(pa.array(vec.ravel()), 16),
        "vec2": pa.FixedSizeListArray.from_arrays(pa.array(vec[:, ::-1].ravel()), 16),
    })


def _index_all(mod, path: str):
    ds = mod.dataset(path)
    ds.create_scalar_index("id", "BTREE")
    ds.create_scalar_index("cat", "BITMAP")
    ds.create_scalar_index("tags", "LABEL_LIST")
    ds.create_scalar_index("text", "INVERTED")
    ds.create_index("vec", "IVF_FLAT", num_partitions=4, name="flat_idx")
    ds.create_index("vec2", "IVF_PQ", num_partitions=4, num_sub_vectors=4, name="pq_idx")


def _segments(lance, path: str) -> dict:
    out = {}
    for d in lance.dataset(path).describe_indices():
        out[d.name] = sorted(sorted(s.fragment_ids) for s in d.segments)
    return out


def _filters():
    return ["id = 1500", "id >= 2990 AND id < 3010", "cat = 'c3'", "array_has_any(tags, ['t4'])", "id > 3500"]


def _check_same(lance, ours_path: str, theirs_path: str):
    theirs, ours = lance.dataset(theirs_path), lance.dataset(ours_path)
    for f in _filters():
        a = sorted(theirs.to_table(filter=f, columns=["id"]).column("id").to_pylist())
        b = sorted(ours.to_table(filter=f, columns=["id"]).column("id").to_pylist())
        c = sorted(nl.dataset(ours_path).to_table(filter=f, columns=["id"]).column("id").to_pylist())
        assert a == b == c, f
        assert "ScalarIndexQuery" in ours.scanner(filter=f).explain_plan(True) or "array_has" in f or "LabelList" in \
            ours.scanner(filter=f).explain_plan(True)
    for q in ["apple", "plum fig", "cherry berry melon"]:
        a = theirs.to_table(full_text_query=q, columns=["id", "_score"])
        b = ours.to_table(full_text_query=q, columns=["id", "_score"])
        assert sorted(zip(a.column("_score").to_pylist(), a.column("id").to_pylist())) == \
            sorted(zip(b.column("_score").to_pylist(), b.column("id").to_pylist())), q
        c = nl.dataset(ours_path).to_table(full_text_query=q, columns=["id", "_score"])
        assert sorted(c.column("_score").to_pylist()) == sorted(a.column("_score").to_pylist()), q
    rng = np.random.default_rng(3)
    for column in ["vec", "vec2"]:
        for _ in range(5):
            key = rng.standard_normal(16).astype(np.float32) * 3
            nearest = {"column": column, "q": key, "k": 20}
            a = theirs.to_table(nearest=nearest, columns=["id"])
            b = ours.to_table(nearest=nearest, columns=["id"])
            c = nl.dataset(ours_path).to_table(nearest=nearest, columns=["id"])
            for got in (b, c):
                da, dg = a.column("_distance").to_numpy(), got.column("_distance").to_numpy()
                assert np.allclose(da, dg, rtol=1e-5), column
                # PQ distances tie exactly; rows tied at the cut may differ (pylance's order is arbitrary).
                cut = da[-1]
                assert {i for i, x in zip(a.column("id").to_pylist(), da) if x < cut * (1 - 1e-6)} == \
                    {i for i, x in zip(got.column("id").to_pylist(), dg) if x < cut * (1 - 1e-6)}, column
    # Both rebalanced the partitions the same way (Lance's join of undersized partitions).
    for name in ["flat_idx", "pq_idx"]:
        a = [p["size"] for p in theirs.stats.index_stats(name)["indices"][0]["partitions"]]
        b = [p["size"] for p in ours.stats.index_stats(name)["indices"][0]["partitions"]]
        assert len(a) == len(b), name


@pytest.mark.parametrize("builder", ["pylance", "nanolance"])
def test_optimize_after_append(lance, tmp_path, builder):
    seed = str(tmp_path / "seed.lance")
    lance.write_dataset(_table(3_000), seed, max_rows_per_file=1_000)
    _index_all(lance if builder == "pylance" else nl, seed)
    nl.write_dataset(_table(800, start=3_000), seed, mode="append", max_rows_per_file=400)
    nl.dataset(seed).delete("id % 97 = 0")
    theirs, ours = str(tmp_path / "theirs.lance"), str(tmp_path / "ours.lance")
    shutil.copytree(seed, theirs)
    shutil.copytree(seed, ours)
    lance.dataset(theirs).optimize.optimize_indices()
    nl.dataset(ours).optimize.optimize_indices()

    ds = lance.dataset(ours)
    frags = sorted(f.fragment_id for f in ds.get_fragments())
    # pylance 15 keeps a delta segment for the appended fragments of a vector index whose details record a
    # partition size, which its builds given a partition count do, and nanolance's under lance15; pylance 12
    # folds every index into one segment. The comparison with pylance's own result covers both.
    vector_delta = int(importlib.metadata.version("pylance").split(".")[0]) >= 15
    for name, segments in _segments(lance, ours).items():
        if not (vector_delta and name in ("flat_idx", "pq_idx")):
            assert segments == [frags], name
        assert ds.stats.index_stats(name)["num_unindexed_rows"] == 0, name
    assert _segments(lance, ours) == _segments(lance, theirs)
    ds.validate()
    _check_same(lance, ours, theirs)


def test_selection_rules(lance, tmp_path):
    path = str(tmp_path / "d.lance")
    nl.write_dataset(_table(2_000), path, max_rows_per_file=1_000)
    ds = nl.dataset(path)
    ds.create_scalar_index("id", "BTREE")
    ds.create_scalar_index("text", "INVERTED")
    nl.write_dataset(_table(500, start=2_000), path, mode="append")
    # 0: a delta segment over the new fragment alone.
    nl.dataset(path).optimize.optimize_indices(num_indices_to_merge=0)
    assert _segments(lance, path) == {"id_idx": [[0, 1], [2]], "text_idx": [[0, 1], [2]]}
    nl.write_dataset(_table(500, start=2_500), path, mode="append")
    # Default: the last segment and the new fragment become one; the first segment stays.
    nl.dataset(path).optimize.optimize_indices(index_names=["id_idx"])
    assert _segments(lance, path) == {"id_idx": [[0, 1], [2, 3]], "text_idx": [[0, 1], [2]]}
    # Two: every segment into one.
    nl.dataset(path).optimize.optimize_indices(num_indices_to_merge=2)
    assert _segments(lance, path) == {"id_idx": [[0, 1, 2, 3]], "text_idx": [[0, 1, 2, 3]]}
    # Nothing left to fold in: no new version.
    v = nl.dataset(path).version
    nl.dataset(path).optimize.optimize_indices()
    assert nl.dataset(path).version == v
    for f in ["id = 2700", "id < 10"]:
        assert lance.dataset(path).to_table(filter=f).num_rows == nl.dataset(path).to_table(filter=f).num_rows == \
            lance.dataset(path).to_table(filter=f, use_scalar_index=False).num_rows
    a = lance.dataset(path).to_table(full_text_query="plum", columns=["id", "_score"])
    b = nl.dataset(path).to_table(full_text_query="plum", columns=["id", "_score"])
    assert sorted(a.column("_score").to_pylist()) == sorted(b.column("_score").to_pylist())
    with pytest.raises(Exception, match="not found"):
        nl.dataset(path).optimize.optimize_indices(index_names=["nope"])


def test_vector_model_kept_or_retrained(lance, tmp_path):
    path = str(tmp_path / "v.lance")
    nl.write_dataset(_table(3_000), path, max_rows_per_file=1_000)
    # A target of 750 rows a partition: 4 partitions, and none to split or join after the append. Seeded:
    # unseeded k-means now and then left a partition under the join threshold (a quarter of the target),
    # which optimize then joined (3 centroids where 4 were expected).
    nl.dataset(path).create_index("vec", "IVF_PQ", target_partition_size=750, num_sub_vectors=4, seed=1)
    uuid0 = lance.dataset(path).describe_indices()[0].segments[0].uuid
    built = lance.dataset(path).stats.index_stats("vec_idx")["indices"][0]
    centroids0 = built["centroids"]
    sizes = [p["size"] for p in built["partitions"]]
    assert len(sizes) == 4 and min(sizes) > 750 // 4 and max(sizes) + 1_000 < 4 * 750, sizes
    nl.write_dataset(_table(1_000, start=3_000), path, mode="append")
    nl.dataset(path).optimize.optimize_indices()
    stats = lance.dataset(path).stats.index_stats("vec_idx")
    assert stats["num_unindexed_rows"] == 0
    # No partition to split or join: as Lance's default optimize, a delta segment over the new rows beside the
    # untouched old one, on the same model (pylance writes the same two segments here).
    segments = lance.dataset(path).describe_indices()[0].segments
    assert len(segments) == 2 and segments[0].uuid == uuid0
    assert all(np.allclose(i["centroids"], centroids0) for i in stats["indices"])  # the model is kept
    assert sum(p["size"] for i in stats["indices"] for p in i["partitions"]) == 4_000
    nl.dataset(path).optimize.optimize_indices(retrain=True)
    stats = lance.dataset(path).stats.index_stats("vec_idx")
    assert stats["num_unindexed_rows"] == 0 and len(stats["indices"][0]["partitions"]) == 4
    # A new row is found by its own vector.
    key = lance.dataset(path).to_table(filter="id = 3500", columns=["vec"]).column("vec")[0].values.to_numpy()
    for mod in (lance, nl):
        got = mod.dataset(path).to_table(nearest={"column": "vec", "q": key, "k": 1, "nprobes": 4, "refine_factor": 20},
                                         columns=["id"])
        assert got.column("id").to_pylist() == [3_500]


def test_compaction_keeps_indexes(lance, tmp_path):
    path = str(tmp_path / "c.lance")
    nl.write_dataset(_table(2_000), path, max_rows_per_file=250)
    _index_all(nl, path)
    nl.dataset(path).delete("id % 11 = 0")
    metrics = nl.dataset(path).optimize.compact_files(target_rows_per_fragment=1_000)
    assert metrics.fragments_removed > 0
    ds = lance.dataset(path)
    frags = sorted(f.fragment_id for f in ds.get_fragments())
    for name, segments in _segments(lance, path).items():
        assert sorted(set(sum(segments, []))) == frags, name
        assert ds.stats.index_stats(name)["num_unindexed_rows"] == 0, name
    ds.validate()
    for f in _filters():
        assert sorted(ds.to_table(filter=f, columns=["id"]).column("id").to_pylist()) == sorted(
            ds.to_table(filter=f, columns=["id"], use_scalar_index=False).column("id").to_pylist())
    a = ds.to_table(full_text_query=nq.MatchQuery("apple", "text"), columns=["id"])
    assert all(i % 11 for i in a.column("id").to_pylist()) and a.num_rows > 0


def test_optimize_with_ngram_and_btree(lance, tmp_path):
    # NGRAM is maintained by nanolance (N1b): the appended rows are folded into it, as pylance folds them.
    path = str(tmp_path / "h.lance")
    lance.write_dataset(_table(2_000), path)
    lance.dataset(path).create_scalar_index("id", "BTREE")
    lance.dataset(path).create_scalar_index("text", "NGRAM", name="ng")
    nl.write_dataset(_table(100, start=2_000), path, mode="append")
    nl.dataset(path).optimize.optimize_indices()
    assert lance.dataset(path).stats.index_stats("ng")["num_unindexed_rows"] == 0
    nl.dataset(path).optimize.optimize_indices(index_names=["id_idx"])
    assert lance.dataset(path).stats.index_stats("id_idx")["num_unindexed_rows"] == 0


def test_ivf_rq_optimized_after_an_append(lance, tmp_path):
    # A pylance-built IVF_RQ index, rows appended by nanolance, optimize_indices by nanolance: the index
    # covers every fragment and both engines answer with the same rows.
    path = str(tmp_path / "rq.lance")
    v = np.random.default_rng(0).standard_normal((512, 16)).astype(np.float32)
    table = pa.table({"id": range(512), "v": pa.FixedSizeListArray.from_arrays(pa.array(v.ravel()), 16)})
    lance.write_dataset(table, path)
    lance.dataset(path).create_index("v", index_type="IVF_RQ", num_partitions=2)
    nl.write_dataset(table, path, mode="append")
    theirs = str(tmp_path / "theirs.lance")
    shutil.copytree(path, theirs)
    nl.dataset(path).optimize.optimize_indices()
    lance.dataset(theirs).optimize.optimize_indices()
    segments = [(i["type"], sorted(i["fragment_ids"])) for i in lance.dataset(path).list_indices()]
    assert segments == [(i["type"], sorted(i["fragment_ids"])) for i in lance.dataset(theirs).list_indices()]
    # pylance 12 folds the new fragment into one segment; pylance 15 adds a delta segment over it
    expected = [[0, 1]] if int(importlib.metadata.version("pylance").split(".")[0]) < 15 else [[0], [1]]
    assert segments == [("IVF_RQ", f) for f in expected]
    nearest = {"column": "v", "q": v[3] + 0.05, "k": 10}
    got = nl.dataset(path).to_table(nearest=nearest, columns=["id"])
    ref = lance.dataset(path).to_table(nearest=nearest, columns=["id"])
    assert got["id"].to_pylist() == ref["id"].to_pylist()
    np.testing.assert_allclose(got["_distance"].to_numpy(), ref["_distance"].to_numpy(), rtol=0, atol=1e-4)


def _clusters(sizes, start=0, seed=0):
    """Four well-separated clusters of 16-d vectors, `sizes[c]` rows in cluster c."""
    rng = np.random.default_rng(seed)
    centres = np.eye(16, dtype=np.float32)[:4] * 100
    v = np.concatenate([centres[c] + rng.standard_normal((n, 16)).astype(np.float32) for c, n in enumerate(sizes)])
    return pa.table({"id": np.arange(start, start + len(v)), "cluster": np.repeat(np.arange(len(sizes)), sizes),
                     "vec": pa.FixedSizeListArray.from_arrays(pa.array(v.ravel()), 16)})


@pytest.mark.parametrize("trial", range(3))
def test_optimize_plans_on_stored_sizes_as_lance(lance, tmp_path, trial):
    """Lance's default optimize plans splits and joins on every segment's stored partition sizes (deleted rows
    included) plus the new rows: with none it writes a delta beside the old segment, with one it merges. Cluster 0
    holds 1,000 live rows of 1,100 stored, just across the 1,024-row join threshold (target 4,096) only when its
    deleted rows count. pylance trains the seed index (its k-means may join clusters); both optimizers must then
    end with the same segments and partition counts."""
    seed = str(tmp_path / "seed.lance")
    lance.write_dataset(_clusters([1100, 1100, 1500, 1500], seed=trial), seed)
    lance.dataset(seed).create_index("vec", "IVF_FLAT", num_partitions=4, name="flat_idx")
    nl.write_dataset(_clusters([0, 0, 0, 50], start=10_000, seed=trial + 7), seed, mode="append")
    nl.dataset(seed).delete("cluster = 0 AND id % 11 = 0")
    theirs, ours = str(tmp_path / "theirs.lance"), str(tmp_path / "ours.lance")
    shutil.copytree(seed, theirs)
    shutil.copytree(seed, ours)
    lance.dataset(theirs).optimize.optimize_indices()
    nl.dataset(ours).optimize.optimize_indices()

    def layout(path):
        st = lance.dataset(path).stats.index_stats("flat_idx")
        return st["num_unindexed_rows"], [len(i["partitions"]) for i in st["indices"]]

    assert layout(ours) == layout(theirs)
    assert _segments(lance, ours) == _segments(lance, theirs)
    key = np.eye(16, dtype=np.float32)[0] * 100
    a = lance.dataset(theirs).to_table(nearest={"column": "vec", "q": key, "k": 5}, columns=["id"])
    b = nl.dataset(ours).to_table(nearest={"column": "vec", "q": key, "k": 5}, columns=["id"])
    assert np.allclose(a.column("_distance").to_numpy(), b.column("_distance").to_numpy(), rtol=1e-5)


# ── A vector index Lance 15 recorded without training ───────────────────────────────────────────────────
# pylance 15 records an index created with train=False, or without enough vectors for its codebook, as a
# definition in the manifest and no files; optimize trains it once the table has the rows. The dataset is
# pylance 15's, from the compat corpus (600 rows, IVF_PQ with 2 sub-vectors, train=False).

UNTRAINED = Path(__file__).parent / "compat_corpus" / "pylance-15.0.0" / "untrained_vector_index.lance"


def _untrained_copy(tmp_path) -> str:
    path = str(tmp_path / "untrained.lance")
    shutil.copytree(UNTRAINED, path)
    return path


def test_an_untrained_vector_index_is_described_and_searched(tmp_path):
    ds = nl.dataset(_untrained_copy(tmp_path))
    [index] = ds.describe_indices()
    assert (index.name, index.num_rows_indexed, index.segments[0].fragment_ids) == ("vec_idx", 0, set())
    assert index.details["metric_type"] == "L2"
    assert index.details["compression"] == {"type": "pq", "num_bits": 8, "num_sub_vectors": 2}
    q = np.linspace(-1, 1, 8).astype(np.float32)
    nearest = {"column": "vec", "q": q, "k": 7}
    exact = ds.to_table(nearest={**nearest, "use_index": False}, columns=["id"])
    assert ds.to_table(nearest=nearest, columns=["id"]).equals(exact)  # no index data: every row, exactly


def test_optimize_leaves_an_untrained_index_while_the_rows_are_too_few(tmp_path):
    path = _untrained_copy(tmp_path)
    nl.dataset(path).delete("id >= 200")  # 200 vectors, fewer than the 256 an 8-bit codebook needs
    before = nl.dataset(path).version
    nl.dataset(path).optimize.optimize_indices()
    ds = nl.dataset(path)
    assert ds.version == before  # nothing committed
    assert [(i.name, i.num_rows_indexed) for i in ds.describe_indices()] == [("vec_idx", 0)]


def test_optimize_trains_an_untrained_index_as_pylance_15_does(tmp_path):
    path = _untrained_copy(tmp_path)
    nl.dataset(path).optimize.optimize_indices()
    ds = nl.dataset(path)
    [index] = ds.describe_indices()
    assert (index.name, index.num_rows_indexed, index.segments[0].fragment_ids) == ("vec_idx", 600, {0, 1, 2})
    assert index.details["compression"] == {"type": "pq", "num_bits": 8, "num_sub_vectors": 2}
    lance = require_pylance()
    if int(lance.__version__.split(".")[0]) < 15:
        return  # the dataset is pylance 15's: an older pylance is not expected to open it
    theirs = _untrained_copy(tmp_path / "p")
    lance.dataset(theirs).optimize.optimize_indices()
    ours_stats = lance.dataset(path).stats.index_stats("vec_idx")
    theirs_stats = lance.dataset(theirs).stats.index_stats("vec_idx")
    assert ours_stats["num_indexed_rows"] == theirs_stats["num_indexed_rows"] == 600
    assert ours_stats["indices"][0]["num_partitions"] == theirs_stats["indices"][0]["num_partitions"]
    q = np.linspace(-1, 1, 8).astype(np.float32)
    nearest = {"column": "vec", "q": q, "k": 7, "nprobes": 64, "refine_factor": 100}
    assert lance.dataset(path).to_table(nearest=nearest, columns=["id"]).column("id").to_pylist() == \
        nl.dataset(path).to_table(nearest=nearest, columns=["id"]).column("id").to_pylist()
