# SPDX-License-Identifier: Apache-2.0
"""Lance 15's JsonIndexDetails.target_data_type: the type a JSON index's values were decoded to.

Lance 15 records it (field 3, with target_index_version, field 4) on every JSON index it builds, and a rewrite
must keep a recorded type: a segment that optimize_indices adds over new rows decodes them to it instead of
inferring a type from whichever rows it sees. Lance 12 records neither and ignores both. nanolance records the
type under the lance15 profile, keeps a recorded one under either profile, and never records a guess when it
rebuilds details that hold none (the proto's rule).
"""
from __future__ import annotations

from importlib.metadata import version

import pyarrow as pa
import pytest

import nanolance
import nanolance.lance as nl
from nanolance import _nanolance
from tests.support import require_pylance

FLOAT64 = 3


def _table(values, first_id=0):
    return pa.table({"j": pa.array(values, pa.json_()),
                     "id": pa.array(range(first_id, first_id + len(values)), pa.int64())})


def _config(path):
    from nanolance.lance.indices import IndexConfig
    return IndexConfig(index_type="json", parameters={"target_index_type": "btree", "path": path})


def _fields(raw: bytes) -> dict:
    """The varint fields of a JsonIndexDetails (3: target_data_type, 4: target_index_version)."""
    out, i = {}, 0
    while i < len(raw):
        key, shift = 0, 0
        while True:
            key |= (raw[i] & 0x7F) << shift
            shift += 7
            i += 1
            if raw[i - 1] < 0x80:
                break
        value, shift, wire = 0, 0, key & 7
        while True:
            value |= (raw[i] & 0x7F) << shift
            shift += 7
            i += 1
            if raw[i - 1] < 0x80:
                break
        if wire == 2:
            i += value
        else:
            out[key >> 3] = value
    return out


def _segment_fields(path):
    ds = nl.dataset(path)
    return [_fields(bytes(i["details"])) for i in _nanolance._ds_list_indices(ds._uri, ds._version)
            if i["name"] == "j_idx"]


@pytest.fixture(scope="module")
def lance():
    return require_pylance()


@pytest.fixture
def profile():
    before = nanolance.get_compat()
    yield nanolance.set_compat
    nanolance.set_compat(before)


def _floats_then_ints(tmp_path):
    """A float path whose only non-integer is its first value, 1.5: once that row is deleted, a type inferred
    from the rows a rebuild covers would be Int64."""
    path = str(tmp_path / "t.lance")
    nl.write_dataset(_table(['{"f": 1.5}', '{"f": 3}', None]), path)
    nl.dataset(path).create_scalar_index("j", _config("f"), name="j_idx")
    return path


@pytest.mark.parametrize("name", ["lance12", "lance15"])
def test_what_a_new_index_records(tmp_path, profile, name):
    profile(name)
    path = _floats_then_ints(tmp_path)
    want = {3: FLOAT64, 4: 0} if name == "lance15" else {}
    assert _segment_fields(path) == [want]


@pytest.mark.parametrize("name", ["lance12", "lance15"])
def test_optimize_keeps_a_recorded_type(tmp_path, profile, name):
    profile("lance15")
    path = _floats_then_ints(tmp_path)
    profile(name)  # kept under either profile: a recorded type is copied through
    nl.dataset(path).delete("id = 0")  # without the 1.5, the rows left would be inferred as Int64
    nl.dataset(path).insert(_table(['{"f": 2}', '{"f": 7}'], first_id=3))
    nl.dataset(path).optimize.optimize_indices()
    assert _segment_fields(path)[-1] == {3: FLOAT64, 4: 0}
    ds = nl.dataset(path)
    for flt in ["json_get_float(j, 'f') = 2", "json_get_float(j, 'f') > 1"]:
        got = sorted(ds.to_table(filter=flt)["id"].to_pylist())
        assert got == sorted(ds.to_table(filter=flt, use_scalar_index=False)["id"].to_pylist()), flt


def test_optimize_records_no_guess_for_an_unrecorded_index(tmp_path, profile):
    profile("lance12")
    path = _floats_then_ints(tmp_path)
    profile("lance15")
    nl.dataset(path).insert(_table(['{"f": 2}'], first_id=3))
    nl.dataset(path).optimize.optimize_indices()
    assert all(fields == {} for fields in _segment_fields(path))


def test_pylance_reads_the_recorded_type(lance, tmp_path, profile):
    profile("lance15")
    path = _floats_then_ints(tmp_path)
    nl.dataset(path).insert(_table(['{"f": 2}', '{"f": 7}'], first_id=3))
    nl.dataset(path).optimize.optimize_indices()
    ds = lance.dataset(path)
    assert sorted(ds.to_table(filter="json_get_float(j, 'f') = 2")["id"].to_pylist()) == [3]
    if int(version("pylance").split(".")[0]) >= 15:  # pylance 15 shows the recorded type
        (d,) = ds.describe_indices()
        assert d.details["target_data_type"] == "float64"


def test_nanolance_describes_a_pylance_index(lance, tmp_path):
    """pylance 15 writes fields 3 and 4; nanolance's describe_indices read them (it once refused them)."""
    path = str(tmp_path / "p.lance")
    lance.write_dataset(_table(['{"x": 1}', '{"x": 2}']), path)
    from lance.indices import IndexConfig
    lance.dataset(path).create_scalar_index(
        "j", IndexConfig(index_type="json", parameters={"target_index_type": "btree", "path": "x"}), name="j_idx")
    (want,) = lance.dataset(path).describe_indices()
    (got,) = nl.dataset(path).describe_indices()
    assert got.details == want.details
