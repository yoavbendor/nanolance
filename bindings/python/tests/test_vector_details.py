"""A vector index's ``details``, against pylance.

pylance reads ``details`` from the manifest's VectorIndexDetails: the metric, the target partition size
when one is recorded, the HNSW settings and the compression. An index of each kind, built by pylance and by
nanolance with the same options, has the same details read by either engine. pylance 15 records the
partition size a partition count gave the build; pylance 12 records one only when it was asked for.
"""

from __future__ import annotations

import numpy as np
import pyarrow as pa
import pytest

import nanolance.lance as nl
from tests.support import require_pylance

BUILDS = [
    {"index_type": "IVF_FLAT", "num_partitions": 2},
    {"index_type": "IVF_FLAT", "target_partition_size": 100},
    {"index_type": "IVF_PQ", "num_partitions": 2, "num_sub_vectors": 4, "metric": "cosine"},
    {"index_type": "IVF_SQ", "num_partitions": 2, "metric": "dot"},
    {"index_type": "IVF_RQ", "num_partitions": 2},
    {"index_type": "IVF_HNSW_FLAT", "num_partitions": 2},
    {"index_type": "IVF_HNSW_SQ", "num_partitions": 2},
    {"index_type": "IVF_HNSW_PQ", "num_partitions": 2, "num_sub_vectors": 4},
]


def _table() -> pa.Table:
    values = np.random.default_rng(0).standard_normal((600, 16)).astype(np.float32)
    return pa.table({"vec": pa.FixedSizeListArray.from_arrays(pa.array(values.ravel()), 16)})


def _details(lib, path: str) -> dict:
    details = dict(lib.dataset(path).describe_indices()[0].details)
    details.pop("runtime_hints", None)  # build hints; compared in test_vector_search.py
    return details


@pytest.mark.parametrize("build", BUILDS, ids=lambda b: "-".join(str(v) for v in b.values()))
def test_details_match_pylance(tmp_path, build):
    lance = require_pylance()
    theirs, ours = str(tmp_path / "p.lance"), str(tmp_path / "n.lance")
    lance.write_dataset(_table(), theirs).create_index("vec", **build)
    nl.write_dataset(_table(), ours).create_index("vec", **build)
    want = _details(lance, theirs)
    assert want["metric_type"] == build.get("metric", "l2").upper()
    assert _details(nl, theirs) == want
    assert _details(lance, ours) == want
    assert _details(nl, ours) == want
