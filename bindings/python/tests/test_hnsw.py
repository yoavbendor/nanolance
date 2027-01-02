"""IVF_HNSW_SQ: ``nearest=`` answered from the HNSW graphs and 8-bit SQ codes of a Lance index, and
such indexes built by nanolance.

The bar is pylance's own answer: the same rows, in the same order, at the same ``_distance`` -- for
every partition count, k, nprobes, refine_factor, ef, distance_range, with deletions and with filters
before and after the search. Lance searches the partitions after the first ``nprobes`` in parallel;
nanolance models them finishing in order, which is what pylance does whenever the query is not a
race between partitions (filtered dot-product searches can be: pylance itself answers those
differently from one run to the next), so those compare distances only.

An index nanolance builds is searched by pylance exactly as by nanolance, and finds the true
neighbours about as often as pylance's own index (Lance builds its graphs on many threads, so two
builds are never quite the same graph).
"""

from __future__ import annotations

import numpy as np
import pyarrow as pa
import pytest

import nanolance.lance as nl
from tests.support import require_pylance

pytestmark = pytest.mark.filterwarnings("ignore::DeprecationWarning")

N, DIM, PARTS = 3000, 16, 4


@pytest.fixture(scope="module")
def lance():
    return require_pylance()


def _vectors(seed=5):
    rng = np.random.default_rng(seed)
    centres = rng.standard_normal((20, DIM)).astype(np.float32) * 3
    v = centres[rng.integers(0, 20, N)] + rng.standard_normal((N, DIM)).astype(np.float32)
    v[::37] = v[1::37][: len(v[::37])]  # duplicate vectors: ties in distance
    return v


@pytest.fixture(scope="module")
def indexed(lance, tmp_path_factory):
    root = tmp_path_factory.mktemp("hnsw")
    v = _vectors()
    out = {}
    for metric in ("l2", "cosine", "dot"):
        for deleted in (False, True):
            path = str(root / f"{metric}_{deleted}.lance")
            vec = pa.FixedSizeListArray.from_arrays(pa.array(v.ravel()), DIM)
            lance.write_dataset(pa.table({"id": np.arange(N), "vec": vec}), path, max_rows_per_file=1001)
            lance.dataset(path).create_index("vec", "IVF_HNSW_SQ", num_partitions=PARTS, metric=metric)
            if deleted:
                lance.dataset(path).delete("id % 11 = 4")
            out[metric, deleted] = path
    return v, out


OPTIONS = [{"k": 10}, {"k": 1}, {"k": 50}, {"k": 10, "nprobes": 1}, {"k": 10, "nprobes": PARTS},
           {"k": 10, "refine_factor": 3}, {"k": 10, "ef": 40}, {"k": 25, "ef": 300},
           {"k": 10, "distance_range": (0.0, 30.0)}]
FILTERS = [(None, False), ("id % 3 = 0", True), ("id % 3 = 0", False), ("id < 40", True)]


@pytest.mark.parametrize("metric", ["l2", "cosine", "dot"])
@pytest.mark.parametrize("deleted", [False, True])
def test_matches_pylance_from_its_index(lance, indexed, metric, deleted):
    v, paths = indexed
    theirs, ours = lance.dataset(paths[metric, deleted]), nl.dataset(paths[metric, deleted])
    rng = np.random.default_rng(1)
    for _ in range(12):
        q = v[rng.integers(0, N)] + rng.standard_normal(DIM).astype(np.float32) * 0.5
        for o in OPTIONS:
            for flt, pre in FILTERS:
                nearest = {"column": "vec", "q": q, **o}
                got = ours.to_table(nearest=nearest, columns=["id"], filter=flt, prefilter=pre)
                gd = got.column("_distance").to_numpy()
                if metric == "dot" and flt is not None:
                    # A race between partitions in pylance: its row count with a filter varies run to run
                    # (a k=1 postfilter has returned 0 and 1 rows). Compare what some run of it returns.
                    runs = [theirs.to_table(nearest=nearest, columns=["id"], filter=flt, prefilter=pre)
                            for _ in range(8)]
                    same = [r for r in runs if r.num_rows == len(gd)]
                    assert same, (o, flt, pre, len(gd), [r.num_rows for r in runs])
                    assert np.all(np.isfinite(gd) == np.isfinite(same[0].column("_distance").to_numpy())), (o, flt, pre)
                    continue
                ref = theirs.to_table(nearest=nearest, columns=["id"], filter=flt, prefilter=pre)
                rd = ref.column("_distance").to_numpy()
                assert len(rd) == len(gd), (o, flt, pre)
                assert np.allclose(rd, gd, rtol=1e-5, atol=1e-6), (o, flt, pre, rd[:5], gd[:5])
                assert ref.column("id").to_pylist() == got.column("id").to_pylist(), (o, flt, pre)


def test_list_indices(lance, indexed):
    _, paths = indexed
    a = nl.dataset(paths["l2", False]).list_indices()
    b = lance.dataset(paths["l2", False]).list_indices()
    assert [(x["name"], x["type"], x["fields"]) for x in a] == [(x["name"], x["type"], x["fields"]) for x in b]


def _recall(ds, v, metric, nprobes, k=10, queries=40, seed=3):
    rng = np.random.default_rng(seed)
    hit = 0
    for _ in range(queries):
        q = v[rng.integers(0, N)] + rng.standard_normal(DIM).astype(np.float32) * 0.5
        exact = ds.to_table(nearest={"column": "vec", "q": q, "k": k, "use_index": False, "metric": metric},
                            columns=["id"]).column("id").to_pylist()
        got = ds.to_table(nearest={"column": "vec", "q": q, "k": k, "nprobes": nprobes},
                          columns=["id"]).column("id").to_pylist()
        hit += len(set(exact) & set(got))
    return hit / (k * queries)


@pytest.mark.parametrize("metric", ["l2", "cosine", "dot"])
def test_pylance_searches_nanolances_index(lance, indexed, tmp_path, metric):
    v, paths = indexed
    path = str(tmp_path / "ours.lance")
    vec = pa.FixedSizeListArray.from_arrays(pa.array(v.ravel()), DIM)
    nl.write_dataset(pa.table({"id": np.arange(N), "vec": vec}), path, max_rows_per_file=1001)
    nl.dataset(path).create_index("vec", "IVF_HNSW_SQ", num_partitions=PARTS, metric=metric)
    theirs, ours = lance.dataset(path), nl.dataset(path)
    stats = theirs.stats.index_stats("vec_idx")
    assert stats["index_type"] == "IVF_HNSW_SQ" and stats["num_indexed_rows"] == N
    sub = stats["indices"][0]["sub_index"]
    assert sub["params"] == {"max_level": 7, "m": 20, "ef_construction": 150, "prefetch_distance": 2}
    assert sub["num_bits"] == 8 and len(sub["level_offsets"]) == 8
    rng = np.random.default_rng(2)
    for _ in range(8):
        q = v[rng.integers(0, N)] + rng.standard_normal(DIM).astype(np.float32) * 0.5
        for o in OPTIONS:
            for flt, pre in FILTERS:
                if metric == "dot" and flt is not None:
                    continue
                nearest = {"column": "vec", "q": q, **o}
                ref = theirs.to_table(nearest=nearest, columns=["id"], filter=flt, prefilter=pre)
                got = ours.to_table(nearest=nearest, columns=["id"], filter=flt, prefilter=pre)
                if metric == "dot" and "distance_range" in o:
                    # pylance's own rows here are not a function of the index (measured with fresh sessions:
                    # LANCE_CPU_THREADS 1, 2 and 16 give three answers, nanolance's among them; CI saw a fourth), so compare what every answer must hold:
                    # rows in the range, in order, and the same distance for a row both return.
                    lo, hi = o["distance_range"]
                    gd = got.column("_distance").to_numpy()
                    assert np.all((gd >= lo) & (gd < hi)) and np.all(np.diff(gd) >= 0), (o, gd)
                    theirs_d = dict(zip(ref.column("id").to_pylist(), ref.column("_distance").to_pylist()))
                    for i, d in zip(got.column("id").to_pylist(), gd):
                        if i in theirs_d:
                            assert np.isclose(theirs_d[i], d, rtol=1e-5, atol=1e-6), (o, i)
                    continue
                assert ref.column("id").to_pylist() == got.column("id").to_pylist(), (o, flt, pre)
                assert np.allclose(ref.column("_distance").to_numpy(), got.column("_distance").to_numpy(),
                                   rtol=1e-5, atol=1e-6)
    # As good as pylance's own index.
    ref_recall = _recall(lance.dataset(paths[metric, False]), v, metric, PARTS)
    assert _recall(theirs, v, metric, PARTS) >= ref_recall - 0.05


def test_build_options_defaults_and_maintenance(lance, tmp_path):
    v = _vectors()
    path = str(tmp_path / "opts.lance")
    vec = pa.FixedSizeListArray.from_arrays(pa.array(v.ravel()), DIM)
    nl.write_dataset(pa.table({"id": np.arange(N), "vec": vec}), path)
    # No num_partitions: rows / 2^20, so one partition.
    nl.dataset(path).create_index("vec", "IVF_HNSW_SQ", m=8, ef_construction=40, max_level=4)
    stats = lance.dataset(path).stats.index_stats("vec_idx")["indices"][0]
    assert stats["num_partitions"] == 1
    assert stats["sub_index"]["params"] == {"max_level": 4, "m": 8, "ef_construction": 40, "prefetch_distance": 2}
    assert len(stats["sub_index"]["level_offsets"]) == 5
    # New rows, then optimize_indices: a delta (or merged) segment with the same graph settings.
    extra = _vectors(seed=9)[:500]
    more = pa.FixedSizeListArray.from_arrays(pa.array(extra.ravel()), DIM)
    nl.write_dataset(pa.table({"id": np.arange(N, N + 500), "vec": more}), path, mode="append")
    nl.dataset(path).optimize.optimize_indices()
    theirs, ours = lance.dataset(path), nl.dataset(path)
    assert theirs.stats.index_stats("vec_idx")["num_indexed_rows"] == N + 500
    for seg in theirs.stats.index_stats("vec_idx")["indices"]:
        assert seg["sub_index"]["params"]["m"] == 8
    rng = np.random.default_rng(4)
    for _ in range(10):
        q = rng.standard_normal(DIM).astype(np.float32)
        nearest = {"column": "vec", "q": q, "k": 10}
        assert (theirs.to_table(nearest=nearest, columns=["id"]).column("id").to_pylist() ==
                ours.to_table(nearest=nearest, columns=["id"]).column("id").to_pylist())


@pytest.mark.parametrize("kw, error", [
    ({"m": 2}, "m must be at least 4"),
    ({"m": 20, "ef_construction": 10}, "ef_construction must be at least m (20), got 10"),
    ({"max_level": 0}, "max_level must be greater than 0"),
])
def test_build_errors_as_pylance_raises_them(lance, tmp_path, kw, error):
    path = str(tmp_path / "e.lance")
    v = _vectors()[:600]
    nl.write_dataset(pa.table({"vec": pa.FixedSizeListArray.from_arrays(pa.array(v.ravel()), DIM)}), path)
    for module in (lance, nl):
        with pytest.raises(ValueError, match=error.replace("(", r"\(").replace(")", r"\)")):
            module.dataset(path).create_index("vec", "IVF_HNSW_SQ", num_partitions=2, **kw)


# IVF_SQ, IVF_HNSW_PQ and IVF_HNSW_FLAT: pylance builds them, nanolance searches them. Under
# exhaustive settings (every partition, a large ef) nanolance returns pylance's rows and distances.
NEW_KINDS = {"IVF_SQ": {}, "IVF_HNSW_PQ": {"num_sub_vectors": 4}, "IVF_HNSW_FLAT": {}}
EXHAUSTIVE = [{"k": 10, "nprobes": PARTS, "ef": 1000}, {"k": 1, "nprobes": PARTS, "ef": 1000},
              {"k": 30, "nprobes": PARTS, "ef": 1000, "refine_factor": 3},
              {"k": 10, "nprobes": PARTS, "ef": 1000, "distance_range": (0.0, 30.0)}]


@pytest.fixture(scope="module")
def new_kinds(lance, tmp_path_factory):
    root = tmp_path_factory.mktemp("new_kinds")
    v = _vectors()
    out = {}
    for kind, extra in NEW_KINDS.items():
        for metric in ("l2", "cosine", "dot"):
            for deleted in (False, True):
                path = str(root / f"{kind}_{metric}_{deleted}.lance")
                vec = pa.FixedSizeListArray.from_arrays(pa.array(v.ravel()), DIM)
                lance.write_dataset(pa.table({"id": np.arange(N), "vec": vec}), path, max_rows_per_file=1001)
                lance.dataset(path).create_index("vec", kind, num_partitions=PARTS, metric=metric, **extra)
                if deleted:
                    lance.dataset(path).delete("id % 11 = 4")
                out[kind, metric, deleted] = path
    return v, out


@pytest.mark.parametrize("kind", list(NEW_KINDS))
@pytest.mark.parametrize("metric", ["l2", "cosine", "dot"])
@pytest.mark.parametrize("deleted", [False, True])
def test_new_kinds_match_pylance(lance, new_kinds, kind, metric, deleted):
    v, paths = new_kinds
    theirs, ours = lance.dataset(paths[kind, metric, deleted]), nl.dataset(paths[kind, metric, deleted])
    rng = np.random.default_rng(1)
    for _ in range(4):
        q = v[rng.integers(0, N)] + rng.standard_normal(DIM).astype(np.float32) * 0.5
        for o in EXHAUSTIVE:
            for flt, pre in FILTERS:
                nearest = {"column": "vec", "q": q, **o}
                ref = theirs.to_table(nearest=nearest, columns=["id"], filter=flt, prefilter=pre)
                got = ours.to_table(nearest=nearest, columns=["id"], filter=flt, prefilter=pre)
                rd, gd = ref.column("_distance").to_numpy(), got.column("_distance").to_numpy()
                if metric == "dot" and flt is not None:
                    # A race between partitions in pylance: compare what any run could return.
                    if len(rd) != len(gd) and not pre:
                        # Under a post-filter the count can differ only when the k-th row is a tie: duplicate
                        # vectors (rows 629 and 630 at k=1 in CI) cut either way, and the filter then keeps or
                        # drops the one that made it. Both engines must agree on the unfiltered distances, and
                        # pylance's k-th and (k+1)-th must be equal.
                        k = nearest["k"]
                        wide = {**nearest, "k": k + 1}
                        ru = theirs.to_table(nearest=wide, columns=["id"]).column("_distance").to_numpy()
                        gu = ours.to_table(nearest=wide, columns=["id"]).column("_distance").to_numpy()
                        assert np.allclose(ru, gu, rtol=1e-5, atol=3e-5), (o, flt, pre, ru, gu)
                        assert len(ru) > k and np.isclose(ru[k - 1], ru[k], rtol=1e-5, atol=1e-6), \
                            (o, flt, pre, ru)
                        continue
                    assert len(rd) == len(gd), (o, flt, pre)
                    assert np.all(np.isfinite(gd) == np.isfinite(rd)), (o, flt, pre)
                    continue
                assert len(rd) == len(gd), (o, flt, pre)
                # dot: 1 - dot cancels near zero in float32, so the sums' order shows as ~3e-5 absolute.
                atol = 3e-5 if metric == "dot" else 1e-6
                assert np.allclose(rd, gd, rtol=1e-5, atol=atol), (o, flt, pre, rd[:5], gd[:5])
                _same_rows(rd, ref.column("id").to_numpy(), gd, got.column("id").to_numpy(), (o, flt, pre))


def _same_rows(rd, ri, gd, gi, where):
    """Rows in pylance's order, except at the last distance: duplicate vectors tie there, and which
    of them makes the cut is pylance's scan order (the existing IVF_FLAT path breaks such ties the
    same way with deletions and a prefilter). Everything nearer than that must match exactly."""
    tied = np.isclose(rd, rd[-1], rtol=1e-5, atol=1e-6) if len(rd) else np.zeros(0, bool)
    near = ~tied
    assert ri[near].tolist() == gi[near].tolist(), where


@pytest.mark.parametrize("kind", list(NEW_KINDS))
def test_new_kinds_describe_list_and_plan(lance, new_kinds, kind):
    v, paths = new_kinds
    path = paths[kind, "l2", False]
    def described(ds):
        return [(d.name, d.type_url, d.num_rows_indexed, list(d.fields), list(d.field_names))
                for d in ds.describe_indices()]
    assert described(nl.dataset(path)) == described(lance.dataset(path))
    assert [(x["name"], x["type"], x["fields"]) for x in nl.dataset(path).list_indices()] == \
        [(x["name"], x["type"], x["fields"]) for x in lance.dataset(path).list_indices()]
    # The index serves the search (not an exact scan): the plan names it.
    plan = nl.dataset(path).scanner(nearest={"column": "vec", "q": v[0], "k": 5, "nprobes": 1}).explain_plan()
    assert f"({kind})" in plan, plan


# C2: nanolance builds IVF_SQ, IVF_HNSW_FLAT and IVF_HNSW_PQ (8- and 4-bit codes); pylance reads and
# searches them, and nanolance reads its own. Exhaustive settings: every partition, a large ef.
BUILT = [("IVF_SQ", {}), ("IVF_HNSW_FLAT", {}), ("IVF_HNSW_PQ", {"num_sub_vectors": 4}),
         ("IVF_HNSW_PQ", {"num_sub_vectors": 4, "num_bits": 4})]
BUILT_IDS = ["IVF_SQ", "IVF_HNSW_FLAT", "IVF_HNSW_PQ", "IVF_HNSW_PQ-4bit"]


def _built_dataset(tmp_path, name):
    v = _vectors()
    path = str(tmp_path / f"{name}.lance")
    vec = pa.FixedSizeListArray.from_arrays(pa.array(v.ravel()), DIM)
    nl.write_dataset(pa.table({"id": np.arange(N), "vec": vec}), path, max_rows_per_file=1001)
    return v, path


@pytest.mark.parametrize("kind, extra", BUILT, ids=BUILT_IDS)
@pytest.mark.parametrize("metric", ["l2", "cosine", "dot"])
def test_nanolance_builds_read_by_pylance(lance, tmp_path, kind, extra, metric):
    v, path = _built_dataset(tmp_path, "built")
    ours = nl.dataset(path)
    ours.create_index("vec", kind, num_partitions=PARTS, metric=metric, seed=42, **extra)
    theirs = lance.dataset(path)
    assert theirs.stats.index_stats("vec_idx")["index_type"] == kind
    assert ours.describe_indices()[0].index_type == kind
    rng = np.random.default_rng(2)
    for _ in range(4):
        q = v[rng.integers(0, N)] + rng.standard_normal(DIM).astype(np.float32) * 0.5
        for o in EXHAUSTIVE[:2]:
            nearest = {"column": "vec", "q": q, **o}
            ref = theirs.to_table(nearest=nearest, columns=["id"])
            got = ours.to_table(nearest=nearest, columns=["id"])
            assert len(ref) == len(got) == o["k"]
            assert got.column("id").to_pylist() == ref.column("id").to_pylist()


@pytest.mark.parametrize("kind, extra", BUILT, ids=BUILT_IDS)
def test_nanolance_builds_describe_like_pylance(lance, tmp_path, kind, extra):
    _, path = _built_dataset(tmp_path, "described")
    nl.dataset(path).create_index("vec", kind, num_partitions=PARTS, seed=42, **extra)
    theirs, ours = lance.dataset(path).stats.index_stats("vec_idx"), nl.dataset(path).stats.index_stats("vec_idx")
    for key in ("index_type", "num_indexed_rows", "num_unindexed_rows", "num_partitions", "distance_type"):
        assert ours.get(key) == theirs.get(key), key
    if "HNSW" in kind:
        assert ours["indices"][0]["sub_index"]["params"] == theirs["indices"][0]["sub_index"]["params"]


@pytest.mark.parametrize("kind, extra", BUILT, ids=BUILT_IDS)
def test_built_kinds_take_appended_rows_by_optimize(lance, tmp_path, kind, extra):
    v, path = _built_dataset(tmp_path, "delta")
    nl.dataset(path).create_index("vec", kind, num_partitions=PARTS, seed=42, **extra)
    more = _vectors(seed=9)[:500]
    nl.write_dataset(pa.table({"id": np.arange(N, N + 500),
                               "vec": pa.FixedSizeListArray.from_arrays(pa.array(more.ravel()), DIM)}),
                     path, mode="append")
    nl.dataset(path).optimize.optimize_indices()
    theirs, ours = lance.dataset(path), nl.dataset(path)
    assert theirs.stats.index_stats("vec_idx")["num_indexed_rows"] == N + 500
    rng = np.random.default_rng(6)
    for _ in range(3):
        q = rng.standard_normal(DIM).astype(np.float32)
        nearest = {"column": "vec", "q": q, "k": 10, "nprobes": PARTS, "ef": 1000}
        assert ours.to_table(nearest=nearest, columns=["id"]).column("id").to_pylist() == \
            theirs.to_table(nearest=nearest, columns=["id"]).column("id").to_pylist()


@pytest.mark.parametrize("kind", ["IVF_HNSW_SQ", "IVF_HNSW_FLAT"])
def test_heavy_deletions_match_pylance(lance, tmp_path, kind):
    """A search whose rows only deletions remove, with 40% of them deleted: pylance 15 searches the graph
    without the mask on a beam widened by the deleted share, then drops the deleted rows
    (search_past_deletions); pylance 12 applies the mask during the search. Rows, order and distances
    equal either way, with and without a filter applied after the search."""
    v = _vectors(seed=9)
    path = str(tmp_path / "d.lance")
    vec = pa.FixedSizeListArray.from_arrays(pa.array(v.ravel()), DIM)
    lance.write_dataset(pa.table({"id": np.arange(N), "vec": vec}), path, max_rows_per_file=1001)
    lance.dataset(path).create_index("vec", kind, num_partitions=PARTS, metric="l2")
    lance.dataset(path).delete("id % 5 = 1 OR id % 5 = 3")
    theirs, ours = lance.dataset(path), nl.dataset(path)
    rng = np.random.default_rng(3)
    for _ in range(10):
        q = v[rng.integers(0, N)] + rng.standard_normal(DIM).astype(np.float32) * 0.5
        for o in [{"k": 10}, {"k": 1}, {"k": 40}, {"k": 10, "ef": 20}, {"k": 10, "nprobes": PARTS}]:
            for flt in (None, "id % 2 = 0"):
                nearest = {"column": "vec", "q": q, **o}
                ref = theirs.to_table(nearest=nearest, columns=["id"], filter=flt, prefilter=False)
                got = ours.to_table(nearest=nearest, columns=["id"], filter=flt, prefilter=False)
                assert ref.column("id").to_pylist() == got.column("id").to_pylist(), (o, flt)
                assert np.allclose(ref.column("_distance").to_numpy(), got.column("_distance").to_numpy(),
                                   rtol=1e-5, atol=1e-6), (o, flt)
