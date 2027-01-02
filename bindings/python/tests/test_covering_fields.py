"""Covering fields: the columns an index carries values for, as Lance 15 records them.

Lance 15 accepts an index whose covering fields are not a trailing slice of its fields, and records it
under reader and writer flags 7 and 13 (FLAG_COVERED_INDEX_METADATA, FLAG_INDEPENDENT_COVERING_FIELDS):
each index's ``fields`` then holds only its keys, and ``covering_fields`` is a separate list. nanolance
reads such a dataset: it picks an index for a column only when the index has that one field, which is its
key under either layout. It cannot maintain carried columns, so it refuses to write the dataset, as Lance
asks of a writer without bit 13. Bit 13 needs bits 7 and 13 in both words, or the manifest is corrupt.

The datasets pylance 15 wrote are in the compat corpus (``pylance-15.0.0/covering_index*``), so these run
under every pylance.
"""

from __future__ import annotations

import shutil
from pathlib import Path

import pytest

import nanolance.lance as nl
from tests.test_feature_flags import (APPEND_REFUSED, READ_REFUSED, WRITE_REFUSED, both_engines, flagged,
                                      lance_major, refusal)

CORPUS = Path(__file__).parent / "compat_corpus" / "pylance-15.0.0"
COVERING = (1 << 7) | (1 << 13)
PAIR_CORRUPT = ("Encountered corrupt file manifest: Independent covering fields require their bit and the "
                "covered index metadata bit in both reader and writer feature flags")


@pytest.fixture(scope="module")
def lance():
    from tests.support import require_pylance

    return require_pylance()


def _copy(name: str, tmp_path) -> str:
    path = str(tmp_path / name)
    shutil.copytree(CORPUS / name, path)
    return path


def _ids(ds, where: str, **kw) -> list:
    return sorted(ds.to_table(filter=where, columns=["id"], **kw).column("id").to_pylist())


@pytest.mark.parametrize("name", ["covering_index.lance", "covering_index_suffix.lance"])
def test_nanolance_reads_pylance_15s_covering_index(lance, tmp_path, name):
    """Both layouts: every row, and each filter's rows with the index and without it. The index keyed on cat
    answers a cat filter; it does not answer one on id, which it only carries."""
    path = _copy(name, tmp_path)
    ds = nl.dataset(path)
    assert ds.count_rows() == 600
    assert [i["name"] for i in ds.list_indices()] == ["cat_idx"]
    for where in ("cat = 'c3'", "cat in ('c1', 'c4')", "id = 5", "id < 40"):
        assert _ids(ds, where) == _ids(ds, where, use_scalar_index=False), where
    key_plan = ds.scanner(filter="cat = 'c3'", columns=["id"]).explain_plan()
    carried_plan = ds.scanner(filter="id = 5", columns=["id"]).explain_plan()
    independent = name == "covering_index.lance"
    # Independent: fields = [cat], so the index is cat's. Suffix: fields = [cat, id], keyed on cat; nanolance
    # uses an index only for a one-field key, so it scans (correct rows, no index), where pylance 15 uses it.
    assert ("cat_idx" in key_plan) == independent, key_plan
    assert "cat_idx" not in carried_plan, carried_plan
    if lance_major() >= 15:
        py = lance.dataset(path)
        for where in ("cat = 'c3'", "id = 5"):
            assert _ids(ds, where) == _ids(py, where), where


def test_nanolance_refuses_to_write_independent_covering_fields(tmp_path):
    """Append, delete and a new index, each refused with Lance's writer message (a scalar index build as
    NotImplementedError, as pylance 12 refuses one: test_feature_flags.py); the dataset is unchanged."""
    path = _copy("covering_index.lance", tmp_path)
    before = nl.dataset(path).version
    extra = nl.dataset(path).to_table().slice(0, 3)
    assert refusal(lambda: nl.write_dataset(extra, path, mode="append")) == (OSError, APPEND_REFUSED.format(COVERING))
    assert refusal(lambda: nl.dataset(path).delete("id = 1")) == (OSError, WRITE_REFUSED.format(COVERING))
    assert refusal(lambda: nl.dataset(path).create_scalar_index("id", "BTREE")) == \
        (NotImplementedError, WRITE_REFUSED.format(COVERING))
    assert nl.dataset(path).version == before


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
