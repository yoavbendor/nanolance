"""The compatibility profile (nanolance.set_compat): the Lance release nanolance behaves as where releases
differ in behaviour, not in format.

Today it picks the IVF probe budget of a vector search given no ``nprobes``, and the HNSW beam given no
``ef`` (Lance 15 floors it at 256). Lance 12 took it from a
calibrated profile only for IVF_FLAT under L2 and cosine with k <= 100; Lance 15 for every IVF index, dot
included, k <= 100000. Under dot, Lance 15 probes at least 56 partitions, so with fewer it searches all.

conftest.py sets the profile from the installed pylance, so the comparisons below hold under pylance 12 and
under pylance 15 alike.
"""

from __future__ import annotations

import os
import subprocess
import sys

import numpy as np
import pyarrow as pa
import pytest

import nanolance
import nanolance.lance as nl
from tests.support import require_pylance
from tests.test_vector_search import _assert_same_up_to_ties

DIM = 32
N = 3000


@pytest.fixture(scope="module")
def lance():
    return require_pylance()


@pytest.fixture
def restore_compat():
    before = nanolance.get_compat()
    yield
    nanolance.set_compat(before)


def test_set_and_get(restore_compat):
    for name in ("lance12", "lance15", "LANCE15"):
        nanolance.set_compat(name)
        assert nanolance.get_compat() == name.lower()
    with pytest.raises(ValueError, match="'lance12' or 'lance15'"):
        nanolance.set_compat("lance13")


@pytest.mark.parametrize("value, expected", [(None, "lance12"), ("lance15", "lance15"), ("nonsense", "lance12")])
def test_environment_sets_the_default(value, expected):
    env = {k: v for k, v in os.environ.items() if k != "NANOLANCE_COMPAT"}
    if value is not None:
        env["NANOLANCE_COMPAT"] = value
    out = subprocess.run([sys.executable, "-c", "import nanolance; print(nanolance.get_compat())"], env=env,
                         capture_output=True, text=True, check=True)
    assert out.stdout.strip() == expected


def _dataset(lance, path, index_type, metric, parts):
    rng = np.random.default_rng(parts)
    v = rng.standard_normal((N, DIM)).astype(np.float32)
    vec = pa.FixedSizeListArray.from_arrays(pa.array(v.ravel()), DIM)
    lance.write_dataset(pa.table({"id": pa.array(np.arange(N), pa.int64()), "vec": vec}), path)
    extra = {"num_sub_vectors": 8} if "PQ" in index_type else {}
    lance.dataset(path).create_index("vec", index_type, metric=metric, num_partitions=parts, **extra)
    return v


@pytest.mark.parametrize("index_type", ["IVF_FLAT", "IVF_PQ", "IVF_SQ", "IVF_HNSW_SQ"])
@pytest.mark.parametrize("metric", ["l2", "cosine", "dot"])
def test_default_probes_answer_as_the_installed_pylance(lance, tmp_path, index_type, metric):
    """No nprobes and no ef: the partitions searched, and for HNSW the beam (Lance 15: at least 256), follow
    the profile, so the rows are pylance's own."""
    path = str(tmp_path / "ds.lance")
    v = _dataset(lance, path, index_type, metric, parts=16)
    for q in (v[7] + 0.1, np.random.default_rng(99).standard_normal(DIM).astype(np.float32) * 3):
        for k in (1, 10, 150):
            nearest = {"column": "vec", "q": q, "k": k}
            ref = lance.dataset(path).to_table(nearest=nearest, columns=["id"])
            got = nl.dataset(path).to_table(nearest=nearest, columns=["id"])
            # Rows at the same distance but for float rounding may come in either order, as elsewhere.
            _assert_same_up_to_ties(ref["_distance"].to_numpy(), ref["id"].to_pylist(),
                                    got["_distance"].to_numpy(), got["id"].to_pylist())


def test_lance15_dot_probes_every_partition_of_a_small_index(lance, tmp_path, restore_compat):
    """Lance 15's dot floor (56 partitions at k = 1) covers all 16, so the IVF_FLAT answer is the exact one;
    Lance 12's older heuristic may stop short, which is why the profile matters."""
    path = str(tmp_path / "ds.lance")
    v = _dataset(lance, path, "IVF_FLAT", "dot", parts=16)
    nanolance.set_compat("lance15")
    for i in range(0, N, 97):
        q = v[i] * 0.5 + 0.2
        nearest = {"column": "vec", "q": q, "k": 10}
        exact = nl.dataset(path).to_table(nearest={**nearest, "use_index": False, "metric": "dot"}, columns=["id"])
        got = nl.dataset(path).to_table(nearest=nearest, columns=["id"])
        assert got["id"].to_pylist() == exact["id"].to_pylist(), i
