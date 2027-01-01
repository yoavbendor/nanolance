"""Where a NaN sorts in a filter. Lance 12 orders floats by IEEE total order (a NaN with the sign bit set is
below -inf); Lance 15 puts every NaN above +inf, whatever its sign. The profile follows the installed pylance
(conftest), so nanolance's answers, by scan and through each scalar index, equal pylance's."""

from __future__ import annotations

import shutil
import struct

import pyarrow as pa
import pytest

import nanolance.lance as nl
from tests.support import require_pylance

NEG_NAN = struct.unpack("<d", struct.pack("<Q", 0xFFF8000000000000))[0]
VALUES = [1.0, float("nan"), None, 3.0, NEG_NAN, float("-inf"), float("inf"), -0.0, 0.0]
FILTERS = ["x > 2.0", "x < 0.0", "x >= 1.0", "x <= -1.0", "x != 3.0", "x BETWEEN -1e308 AND 1e308",
           "x IN (3.0, 1.0)", "NOT (x < 0.0)"]


def _ids(table):
    return sorted(table.column("id").to_pylist())


@pytest.mark.parametrize("index", [None, "BTREE", "BITMAP", "ZONEMAP", "BLOOMFILTER"])
@pytest.mark.parametrize("writer", ["nanolance", "pylance"])
@pytest.mark.parametrize("dtype", [pa.float64(), pa.float32()])
def test_nan_order_matches_pylance(tmp_path, index, writer, dtype):
    lance = require_pylance()
    table = pa.table({"id": pa.array(range(len(VALUES)), pa.int64()), "x": pa.array(VALUES, dtype)})
    path = str(tmp_path / "nan.lance")
    shutil.rmtree(path, ignore_errors=True)
    (nl if writer == "nanolance" else lance).write_dataset(table, path)
    if index:
        (nl if writer == "nanolance" else lance).dataset(path).create_scalar_index("x", index)
    for flt in FILTERS:
        ours = _ids(nl.dataset(path).to_table(filter=flt, columns=["id"]))
        theirs = _ids(lance.dataset(path).to_table(filter=flt, columns=["id"]))
        assert ours == theirs, flt
