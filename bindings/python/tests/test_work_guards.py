"""How results are produced, not only what they are: guards on the work nanolance does.

Each test here pins a performance problem that real training data (COCO 2017, Speech Commands; see
tools/bench_multimodal.py) exposed and a fix removed. A correctness test would still pass if any of
them came back -- the rows are right, just slow or bloated -- and a timing test would flake on a
shared CI machine. So these read nanolance's work counters (nanolance._work_stats: bytes read, the
largest single read, page windows, row ranges, write buffering, buffer-pool and take-cache hits) and
bound them, with room to spare, from the values measured when the fix went in.

  * take() on pylance's one-page audio column decoded the whole 150 MB page per mini-batch: 118 s
    for a shuffled Speech Commands epoch. It now reads the chunks holding the rows.
  * A full read of that page held it three or four times over (921 MB). It now reads ~4 MiB windows.
  * nanolance wrote rows of 32 KB as one-row pages; Rust Lance then paid a page per row (3x slower
    shuffled epochs). Large-row list pages are now ~1 MiB.
  * The read planner sized work by encoded bytes and never split a dictionary-coded list of strings
    (1.3 MB on disk, 19 ms to decode). It now counts decoded values.
  * Parallel writes buffered every column in memory -- for COCO's images (800 of 828 MB) that made
    4 threads slower than one. A column that is most of the data now streams.
  * Parallel reads faulted their output memory in on every read: the buffer pool reuses it, and
    row-range slicing keeps the capacity it reuses.
  * take() on a list of long strings (MS MARCO's passages, a FullZip page) decoded the whole 193 MB
    page; so did a range of 10 rows. Both now read the rows through the page's repetition index.
  * merge_insert kept every dataset key in a hash map, one heap string per row: a 3-row upsert into 2M
    rows took 2.2 s and 300-540 MB. It keeps only the dataset rows a source key matches.

Tests that depend on a tuning knob skip when the environment overrides it (the stress settings the
suite is also run with: NANOLANCE_MORSEL_KB, NANOLANCE_TAKE_CACHE_MB, ...).
"""

from __future__ import annotations

import gc
import glob
import os

import numpy as np
import pyarrow as pa
import pytest

import nanolance
import nanolance.lance as nl
from tests.support import require_pylance


@pytest.fixture(scope="module")
def lance_mod():
    return require_pylance()


@pytest.fixture
def threads():
    """Set nanolance's thread count for one test, then put it back."""
    before = nanolance.get_threads()
    yield nanolance.set_threads
    nanolance.set_threads(before)


def _knob_overridden(*names):
    return any(os.environ.get(n) for n in names)


def _stats_of(fn):
    nanolance._reset_work_stats()
    result = fn()
    return nanolance._work_stats(), result


def _pages(path, column):
    from lance.file import LanceFileReader

    (data_file,) = glob.glob(f"{path}/data/*.lance")
    return LanceFileReader(data_file).metadata().columns[column].pages


def _audio(n=1_000, samples=16_000, seed=0):
    """Speech Commands' shape: one-second 16 kHz int16 clips and their word."""
    rng = np.random.default_rng(seed)
    return pa.table({
        "label": pa.array([f"word{i % 35}" for i in range(n)]),
        "waveform": pa.array([rng.integers(-3_000, 3_000, samples, dtype=np.int16) for _ in range(n)],
                             pa.list_(pa.int16())),
    })


@pytest.fixture(scope="module")
def rust_audio(lance_mod, tmp_path_factory):
    path = tmp_path_factory.mktemp("audio") / "rust.lance"
    table = _audio()
    lance_mod.write_dataset(table, str(path), data_storage_version="2.2")
    return path, table


def test_pylance_still_writes_audio_as_one_giant_page(rust_audio):
    """What the guards below are about: if pylance stops doing this, they stop exercising it."""
    path, table = rust_audio
    pages = _pages(path, 1)
    assert len(pages) == 1
    assert sum(b.size for b in pages[0].buffers) > 30_000_000


@pytest.mark.skipif(_knob_overridden("NANOLANCE_TAKE_CACHE_MB", "NANOLANCE_LIST_WINDOW_KB"), reason="tuning knob set")
def test_take_reads_the_chunks_holding_the_rows_not_the_page(rust_audio):
    path, table = rust_audio
    page_bytes = sum(b.size for b in _pages(path, 1)[0].buffers)
    rng = np.random.default_rng(1)
    nanolance.take(path, [0], columns=["waveform"])  # the page's chunk index, read once and kept
    rows = rng.choice(table.num_rows, 64, replace=False).tolist()
    stats, got = _stats_of(lambda: pa.table(nanolance.take(path, rows, columns=["waveform"])))
    assert got.column("waveform").to_pylist() == table.column("waveform").take(pa.array(rows)).to_pylist()
    requested = 64 * 16_000 * 2
    # Measured: 4.6 MB for 2.0 MB of rows (each window also decodes its first row's chunk), out of 32.5.
    assert stats["data_bytes_read"] < 4 * requested, stats
    assert stats["data_bytes_read"] < page_bytes // 4, stats
    assert stats["page_windows"] >= 8, stats


@pytest.mark.skipif(_knob_overridden("NANOLANCE_LIST_WINDOW_KB", "NANOLANCE_MORSEL_KB"), reason="tuning knob set")
@pytest.mark.parametrize("n_threads", [1, 4])
def test_a_giant_page_is_read_in_windows(rust_audio, threads, n_threads):
    path, table = rust_audio
    threads(n_threads)
    stats, got = _stats_of(lambda: pa.table(nanolance.read_table(path)))
    assert got.num_rows == table.num_rows
    assert got.column("waveform").to_pylist()[::97] == table.column("waveform").to_pylist()[::97]
    # Measured: largest read 4.2 MB, 8 windows, of a 32.5 MB page.
    assert stats["largest_read"] < 16 * 1024 * 1024, stats
    assert stats["page_windows"] >= 4, stats


def test_large_rows_get_pages_of_about_a_mebibyte(tmp_path):
    table = _audio(n=300)
    path = tmp_path / "ours.lance"
    nanolance.write_table(table, path)
    sizes = [sum(b.size for b in p.buffers) for p in _pages(path, 1)]
    # Measured: 0.90-1.04 MB each. Not one row per page (32 KB), not one page for the column (10 MB).
    assert all(512 * 1024 <= s <= 2 * 1024 * 1024 for s in sizes[:-1]), sizes
    assert len(sizes) >= 4, sizes


@pytest.mark.skipif(_knob_overridden("NANOLANCE_TAKE_CACHE_MB", "NANOLANCE_LIST_WINDOW_KB"), reason="tuning knob set")
def test_take_from_nanolances_own_audio_pages(tmp_path):
    table = _audio(n=600)
    path = tmp_path / "ours.lance"
    nanolance.write_table(table, path)
    rows = np.random.default_rng(2).choice(table.num_rows, 64, replace=False).tolist()
    nanolance.take(path, rows[:1], columns=["waveform"])
    stats, got = _stats_of(lambda: pa.table(nanolance.take(path, rows, columns=["waveform"])))
    assert got.column("waveform").to_pylist() == table.column("waveform").take(pa.array(rows)).to_pylist()
    assert stats["data_bytes_read"] < 4 * 64 * 16_000 * 2, stats


def _list_of_strings(n=300_000, seed=3):
    rng = np.random.default_rng(seed)
    lengths = rng.integers(0, 10, n)
    values = pa.array([f"tag{i % 500}" for i in range(int(lengths.sum()))])
    offsets = pa.array(np.concatenate([[0], np.cumsum(lengths)]).astype(np.int32))
    return pa.table({"c": pa.ListArray.from_arrays(offsets, values)})


@pytest.mark.skipif(_knob_overridden("NANOLANCE_MORSEL_KB"), reason="tuning knob set")
def test_a_dictionary_coded_list_column_is_read_in_parallel(tmp_path, threads):
    table = _list_of_strings()
    path = tmp_path / "tags.lance"
    nanolance.write_table(table, path)
    threads(4)
    stats, got = _stats_of(lambda: pa.table(nanolance.read_table(path)))
    assert got.column("c").to_pylist()[::1001] == table.column("c").to_pylist()[::1001]
    # Small on disk (~1.3 MB), 19 ms of decoding on one core: worth cutting. Measured: 8 row ranges.
    assert stats["fragment_reads"] == 1 and stats["read_morsels"] >= 4, stats


@pytest.mark.skipif(_knob_overridden("NANOLANCE_MORSEL_KB"), reason="tuning knob set")
def test_a_constant_page_is_not_expanded_once_per_morsel(lance_mod, tmp_path, threads):
    """pylance stores 1,009 rows of one 300 KB value as a constant page: 300 KB on disk, 300 MB decoded,
    and decoded whole by every row range it overlaps. Beside a column worth cutting (16 MB of
    embeddings), the cuts used to be priced by the page's stored bytes, so four morsels expanded it
    four times; priced by what it expands to, the read is not cut."""
    n = 1_009
    big = b"x" * 299_593
    table = pa.table({
        "emb": pa.FixedSizeListArray.from_arrays(pa.array(np.ones(n * 4_096, dtype=np.float32)), 4_096),
        "val": pa.array([[big]] * n, pa.list_(pa.binary())),
    })
    path = tmp_path / "constant.lance"
    lance_mod.write_dataset(table, str(path), data_storage_version="2.2")
    (page,) = _pages(path, 1)
    assert "ConstantLayout" in str(page.encoding)
    threads(8)
    stats, got = _stats_of(lambda: nl.dataset(str(path)).to_table(columns=["emb", "val"]))
    assert got.column("val").to_pylist()[::250] == table.column("val").to_pylist()[::250]
    assert stats["read_morsels"] == stats["fragment_reads"] == 1, stats


@pytest.mark.skipif(_knob_overridden("NANOLANCE_MORSEL_KB"), reason="tuning knob set")
def test_a_small_column_is_not_split(tmp_path, threads):
    path = tmp_path / "small.lance"
    nanolance.write_table(pa.table({"c": pa.array(np.arange(100_000, dtype=np.int32))}), path)
    threads(4)
    stats, _ = _stats_of(lambda: pa.table(nanolance.read_table(path)))
    assert stats["read_morsels"] == stats["fragment_reads"] == 1, stats


def test_a_column_that_is_most_of_the_data_is_not_buffered(tmp_path, threads):
    """COCO's shape: small id and label columns beside the images."""
    rng = np.random.default_rng(4)
    n = 1_500
    table = pa.table({
        "id": pa.array(range(n), pa.int64()),
        "label": pa.array([f"class{i % 80}" for i in range(n)]),
        "image": pa.array([rng.bytes(20_000) for _ in range(n)], pa.binary()),
    })
    threads(4)
    stats, _ = _stats_of(lambda: nanolance.write_table(table, tmp_path / "images.lance"))
    assert stats["parallel_column_writes"] == 0 and stats["write_buffered_bytes"] == 0, stats
    assert pa.table(nanolance.read_table(tmp_path / "images.lance")).to_pydict() == table.to_pydict()


def test_columns_of_similar_size_are_encoded_side_by_side(tmp_path, threads):
    rng = np.random.default_rng(5)
    n = 200_000
    table = pa.table({
        "a": pa.array(rng.integers(0, 1 << 40, n)),
        "b": pa.array(rng.random(n)),
        "c": pa.array([f"user{i}" for i in range(n)]),
    })
    threads(4)
    stats, _ = _stats_of(lambda: nanolance.write_table(table, tmp_path / "mixed.lance"))
    assert stats["parallel_column_writes"] == 1 and stats["write_buffered_bytes"] > 0, stats
    threads(1)
    stats, _ = _stats_of(lambda: nanolance.write_table(table, tmp_path / "mixed1.lance"))
    assert stats["parallel_column_writes"] == 0, stats


@pytest.mark.skipif(_knob_overridden("NANOLANCE_BUFFER_POOL_MB", "NANOLANCE_MORSEL_KB"), reason="tuning knob set")
def test_a_repeated_parallel_read_reuses_its_buffers(tmp_path, threads):
    rng = np.random.default_rng(6)
    path = tmp_path / "ints.lance"
    nanolance.write_table(pa.table({"c": pa.array(rng.integers(0, 1 << 60, 2_000_000))}), path)
    threads(4)
    for _ in range(2):  # the first read fills the pool
        got = pa.table(nanolance.read_table(path))
        del got
        gc.collect()
    stats, got = _stats_of(lambda: pa.table(nanolance.read_table(path)))
    assert got.num_rows == 2_000_000
    assert stats["buffer_pool_hits"] >= 1 and stats["buffer_pool_misses"] == 0, stats


@pytest.mark.skipif(_knob_overridden("NANOLANCE_BUFFER_POOL_MB"), reason="tuning knob set")
@pytest.mark.parametrize("n_threads", [1, 4])
def test_a_repeated_read_of_dictionary_strings_reuses_its_buffers(tmp_path, threads, n_threads):
    """pcap_ref's URIs: 40 strings in runs, a dictionary-coded column expanded to 9.6 MB. Its data
    grew by a plain reserve and its offsets (800 KB) sat under the pool's minimum, so neither came
    from the pool, and the pool, keeping the old buffers from glibc, made every read fault ~7 MB in
    afresh: 3.5 ms against 1.7 ms for the same read before there was a pool."""
    n = 200_000
    uris = pa.array([f"s3://my-bucket/captures/2026-06-09T12_{i * 40 // n:02d}_00.pcapng" for i in range(n)])
    path = tmp_path / "uris.lance"
    nanolance.write_table(pa.table({"uri": uris}), path, compression=True)
    threads(n_threads)
    for _ in range(2):  # the first read fills the pool
        got = pa.table(nanolance.read_table(path))
        del got
        gc.collect()
    stats, got = _stats_of(lambda: pa.table(nanolance.read_table(path)))
    assert got.column("uri").equals(pa.chunked_array([uris]))
    # The data and the offsets, both from the pool.
    assert stats["buffer_pool_hits"] >= 2 and stats["buffer_pool_misses"] == 0, stats


@pytest.mark.skipif(_knob_overridden("NANOLANCE_TAKE_CACHE_MB"), reason="tuning knob set")
def test_a_small_column_is_decoded_once_for_many_takes(tmp_path):
    table = _list_of_strings(n=20_000)
    path = tmp_path / "tags.lance"
    nanolance.write_table(table, path)
    nanolance.take(path, [1, 2, 3])
    stats, got = _stats_of(lambda: pa.table(nanolance.take(path, [4, 5, 6])))
    assert got.column("c").to_pylist() == table.column("c").take(pa.array([4, 5, 6])).to_pylist()
    assert stats["take_cache_hits"] >= 1 and stats["data_bytes_read"] == 0, stats


@pytest.mark.parametrize("writer", ["nanolance", "rust"])
def test_take_of_images_reads_just_those_images(lance_mod, tmp_path, writer):
    rng = np.random.default_rng(7)
    n = 800
    table = pa.table({"image": pa.array([rng.bytes(20_000) for _ in range(n)], pa.binary())})
    path = tmp_path / "images.lance"
    if writer == "nanolance":
        nanolance.write_table(table, path)
    else:
        lance_mod.write_dataset(table, str(path), data_storage_version="2.2")
    rows = list(range(0, n, 20))
    nanolance.take(path, [1])
    stats, got = _stats_of(lambda: pa.table(nanolance.take(path, rows)))
    assert got.column("image").to_pylist() == table.column("image").take(pa.array(rows)).to_pylist()
    # Measured (nanolance's file): 808 KB for 800 KB of images -- each image plus its index entry.
    assert stats["data_bytes_read"] < 1.25 * len(rows) * 20_000 + 65_536, stats


@pytest.mark.parametrize("version", ["2.1", "2.2"])
@pytest.mark.parametrize("nulls", ["none", "rows", "elements"])
def test_take_of_embeddings_reads_just_those_rows(lance_mod, tmp_path, version, nulls):
    """Lance keeps a 512-d float32 embedding in FullZip pages of fixed-width rows. take() of 256 rows
    from MNIST's published Lance table read the whole 123 MB page (1.4 s; pylance 8 ms): the fixed
    stride locates each row, so it now reads 2 KB a row."""
    rng = np.random.default_rng(11)
    n, dim = 10_000, 512
    values = rng.standard_normal(n * dim, dtype=np.float32)
    mask = None
    if nulls == "elements":
        mask = rng.random(n * dim) < 0.01
    items = pa.array(values, pa.float32(), mask=mask)
    emb = pa.FixedSizeListArray.from_arrays(items, dim)
    if nulls == "rows":
        emb = pa.FixedSizeListArray.from_arrays(items, dim, mask=pa.array(rng.random(n) < 0.1))
    table = pa.table({"id": pa.array(range(n), pa.int64()), "emb": emb})
    path = tmp_path / "emb.lance"
    lance_mod.write_dataset(table, str(path), data_storage_version=version)
    rows = sorted(rng.choice(n, 256, replace=False).tolist())
    stats, got = _stats_of(lambda: pa.table(nanolance.take(path, rows, columns=["emb"])))
    want = lance_mod.dataset(str(path)).take(rows, columns=["emb"]).column("emb")
    assert got.column("emb").equals(want)
    assert stats["data_bytes_read"] < 2 * len(rows) * (dim * 4 + 64 + 1) + 65_536, stats


def _passages(rng, n, shape):
    """Rows of long strings (so Lance writes FullZip pages) in lists, with the awkward rows mixed in."""
    words = np.array(["passage", "query", "answer", "lorem", "ipsum", "dolor", "retrieval", "embedding"])

    def text():
        return " ".join(rng.choice(words, rng.integers(40, 90)))

    rows = []
    for i in range(n):
        if shape != "plain" and i % 17 == 0:
            rows.append(None)  # a null list
        elif shape != "plain" and i % 13 == 0:
            rows.append([])  # an empty list
        else:
            items = [text() for _ in range(rng.integers(1, 6))]
            if shape != "plain" and i % 7 == 0:
                items[0] = None  # a null item
            rows.append(items)
    return rows


@pytest.mark.parametrize("version", ["2.1", "2.2"])
@pytest.mark.parametrize("kind", ["list<string>", "large_list<large_string>", "list<binary> zstd",
                                  "list<list<string>>", "list<struct<string>>"])
def test_take_and_ranges_of_long_strings_in_lists(lance_mod, tmp_path, version, kind):
    """A list of long strings (MS MARCO's `passage_text`) is a FullZip page whose repetition index
    says where each row starts. take() of 256 rows decoded the whole 193 MB page (2.8 s; pylance 21
    ms), and so did a range of 10 rows: both now read just those rows' bytes."""
    rng = np.random.default_rng(7)
    n = 6_000
    values = _passages(rng, n, "awkward")
    if kind == "list<string>":
        col = pa.array(values, pa.list_(pa.string()))
    elif kind == "large_list<large_string>":
        col = pa.array(values, pa.large_list(pa.large_string()))
    elif kind == "list<binary> zstd":
        col = pa.array([None if v is None else [None if s is None else s.encode() for s in v] for v in values],
                       pa.list_(pa.binary()))
    elif kind == "list<list<string>>":
        col = pa.array([None if v is None else [v[: len(v) // 2], v[len(v) // 2:]] for v in values],
                       pa.list_(pa.list_(pa.string())))
    else:
        col = pa.array([None if v is None else [{"s": s} for s in v] for v in values],
                       pa.list_(pa.struct([("s", pa.string())])))
    field = pa.field("c", col.type, metadata={"lance-encoding:compression": "zstd"} if "zstd" in kind else None)
    table = pa.table({"id": pa.array(range(n)), "c": col}, schema=pa.schema([pa.field("id", pa.int64()), field]))
    path = str(tmp_path / "t.lance")
    lance_mod.write_dataset(table, path, data_storage_version=version)
    import nanolance.lance as nl

    ours, theirs = nl.dataset(path), lance_mod.dataset(path)
    whole = sum(os.path.getsize(f) for f in glob.glob(f"{path}/data/*.lance"))

    rows = sorted(rng.choice(n, 256, replace=False).tolist())
    stats, got = _stats_of(lambda: ours.take(rows, columns=["c"]))
    assert got.equals(theirs.take(rows, columns=["c"]))
    assert stats["data_bytes_read"] < whole / 4, stats
    assert stats["page_windows"] >= 1, stats  # FullZip row windows, not whole pages
    run = list(range(2_000, 2_050))  # one read
    assert ours.take(run, columns=["c"]).equals(theirs.take(run, columns=["c"]))

    for offset, limit in [(0, 10), (3_001, 7), (n - 5, 5), (1_000, 3_000)]:
        stats, got = _stats_of(lambda: ours.to_table(columns=["c"], offset=offset, limit=limit))
        assert got.equals(theirs.to_table(columns=["c"], offset=offset, limit=limit)), (offset, limit)
        if limit <= 10:
            assert stats["data_bytes_read"] < whole / 20, (offset, limit, stats)
    assert ours.to_table().equals(theirs.to_table())


def test_take_of_default_strings_of_a_few_hundred_bytes_reads_just_those_rows(lance_mod, tmp_path):
    """A utf8 column of ~650-byte values written with no field metadata is FullZip, as pylance writes it. It was
    MiniBlock with 1024-value chunks (about 650 KB each), so a take of 100 scattered rows read the whole 96 MB
    column (46 ms; 0.5 ms now, against 9 ms for the zstd layout)."""
    rng = np.random.default_rng(11)
    n = 20_000
    alphabet = np.frombuffer(b'abcdefghijklmnopqrstuvwxyz0123456789 {}:,"_', dtype=np.uint8)
    values = [bytes(rng.choice(alphabet, int(rng.integers(200, 1_100)))).decode() for _ in range(n)]
    table = pa.table({"id": pa.array(range(n)), "properties": pa.array(values, pa.string())})
    path = tmp_path / "t.lance"
    import nanolance.lance as nl

    nl.write_dataset(table, str(path))
    ours = nl.dataset(str(path))
    whole = sum(os.path.getsize(f) for f in glob.glob(f"{path}/data/*.lance"))
    rows = sorted(rng.choice(n, 100, replace=False).tolist())
    stats, got = _stats_of(lambda: ours.take(rows, columns=["properties"]))
    assert got.column("properties").to_pylist() == [values[r] for r in rows]
    assert stats["data_bytes_read"] < whole / 10, stats
    assert lance_mod.dataset(str(path)).take(rows, columns=["properties"]).equals(got)


# ── scalar index answers: an IN list is one pass over the BTREE's pages ─────────────────────────────

def _keyed(n, seed=0):
    """Unique sorted ids, each row a 600-byte payload that does not compress: a file the reads can be measured on."""
    rng = np.random.default_rng(seed)
    payload = [rng.bytes(300).hex() for _ in range(n)]
    return pa.table({"id": pa.array([f"row-{k:08d}" for k in range(n)]), "payload": pa.array(payload),
                     "tag": pa.array([k % 1000 for k in range(n)], pa.int64())})


def _data_bytes(path):
    return sum(os.path.getsize(f) for f in glob.glob(f"{path}/data/*.lance"))


@pytest.fixture(scope="module")
def keyed_dataset(tmp_path_factory):
    path = str(tmp_path_factory.mktemp("keyed") / "keyed.lance")
    nl.write_dataset(_keyed(60_000), path, max_rows_per_file=20_000)
    ds = nl.dataset(path)
    ds.create_scalar_index("id", "BTREE", name="id_bt")
    ds.create_scalar_index("tag", "BTREE", name="tag_bt")
    return path


def _in_sql(column, values):
    return f"{column} IN (" + ", ".join(f"'{v}'" if isinstance(v, str) else str(v) for v in values) + ")"


def test_an_in_list_of_300_values_binds_no_predicate(keyed_dataset):
    """Each value of an IN list used to be bound twice against the bounds of every page (600 binds for 300
    values); the pages are now compared with the values in one pass, so the index binds nothing.
    `index_evaluations` counts the predicate binds the index made."""
    rng = np.random.default_rng(5)
    wanted = [f"row-{k:08d}" for k in rng.choice(60_000, 300, replace=False)]
    ds = nl.dataset(keyed_dataset)
    stats, got = _stats_of(lambda: sorted(ds.to_table(columns=["id"], filter=_in_sql("id", wanted))
                                          .column("id").to_pylist()))
    assert got == sorted(wanted)
    assert stats["indexed_fragments"] > 0, stats
    assert stats["index_evaluations"] <= 2, stats


def test_an_in_list_of_three_values_reads_only_their_pages(keyed_dataset):
    wanted = ["row-00000007", "row-00031234", "row-00059999"]
    ds = nl.dataset(keyed_dataset)
    stats, got = _stats_of(lambda: ds.to_table(columns=["id"], filter=_in_sql("id", wanted)).num_rows)
    assert got == 3
    assert stats["indexed_fragments"] > 0, stats
    # Measured: the three values' pages of the index and the rows' chunks of the data, a small fraction of the
    # ~36 MB of payload.
    assert stats["data_bytes_read"] < _data_bytes(keyed_dataset) // 8, stats


def test_an_or_of_two_in_lists_is_answered_by_both_indexes(keyed_dataset):
    ids = [f"row-{k:08d}" for k in (3, 4_004, 59_000)]
    tags = [7, 8]
    flt = f"{_in_sql('id', ids)} OR {_in_sql('tag', tags)}"
    ds = nl.dataset(keyed_dataset)
    expected = sum(1 for k in range(60_000) if f"row-{k:08d}" in ids or k % 1000 in tags)
    stats, got = _stats_of(lambda: ds.to_table(columns=["tag"], filter=flt).num_rows)
    assert got == expected
    assert stats["indexed_fragments"] > 0, stats
    assert stats["index_evaluations"] <= 2, stats


# ── an indexed IN over a dictionary column: its rows, not a copy of the column ───────────────────────

_REL_NAMES = [f"REL_{i:02d}" for i in range(30)]


def _edges_like(n=200_000, keys=20_000, seed=9):
    """Edges' shape at small size: a key with about ten rows each, a 30-value dictionary column (small on
    disk, several times its size once decoded) and a payload that keeps the file honest."""
    rng = np.random.default_rng(seed)
    src = [f"k{v:07d}" for v in rng.integers(0, keys, n)]
    rel = pa.array([_REL_NAMES[v] for v in rng.integers(0, 30, n)]).dictionary_encode()
    return pa.table({"source_id": pa.array(src), "relationship_name": rel,
                     "properties": pa.array([f"{{\"w\": {k}}}" + "x" * 60 for k in range(n)])})


def test_an_indexed_in_on_a_dictionary_column_expands_its_rows_not_the_column(tmp_path):
    """An IN an index answers returns a few dozen rows; its dictionary column is expanded for those rows (and
    whole chunks where the encoding forces it). A column's first take used to decode the whole column for the
    take cache: a million rows expanded for 169 rows on the edges benchmark."""
    table = _edges_like()
    path = str(tmp_path / "edges_like.lance")
    nl.write_dataset(table, path, max_rows_per_file=1_000_000)
    ds = nl.dataset(path)
    ds.create_scalar_index("source_id", "BTREE", name="source_bt")
    wanted = ["k0000003", "k0009999", "k0015000", "k0019999"]
    expected = sum(1 for s in table.column("source_id").to_pylist() if s in wanted)
    flt = _in_sql("source_id", wanted)
    stats, got = _stats_of(lambda: ds.to_table(columns=["source_id", "relationship_name"], filter=flt).num_rows)
    assert got == expected
    assert stats["indexed_fragments"] > 0, stats
    # Measured with the fix: 100 rows expanded for 50 returned (the chunk each row sits in, 4096 rows, is
    # expanded whole only where a chunk is taken; this file's chunks are small). Without the fix the first
    # take decoded the whole 200k-row column for the take cache.
    assert stats["dict_rows_expanded"] <= 2 * got + 4096, stats


def test_a_repeated_indexed_in_on_a_btree_string_column_reads_no_index_bytes_the_second_time(tmp_path):
    """A BTREE's decoded windows (4096 index rows each) are kept across queries, bounded by
    NANOLANCE_INDEX_PAGE_CACHE_MB (64 MiB by default), so the same IN again reads none of page_data.lance. The
    values are absent from the table but lie within windows, so every byte read is an index byte. Without the cache
    each call read every window again: about 0.5 to 1.5 MB per window of a million-row edges table."""
    table = _edges_like()
    path = str(tmp_path / "edges_like.lance")
    nl.write_dataset(table, path, max_rows_per_file=1_000_000)
    ds = nl.dataset(path)
    ds.create_scalar_index("source_id", "BTREE", name="source_bt")
    present = table.column("source_id").to_pylist()
    absent = [present[k] + "!" for k in (0, 40_000, 80_000, 120_000, 160_000, 199_000)]
    flt = _in_sql("source_id", absent)
    first_stats, first = _stats_of(lambda: ds.to_table(columns=["source_id"], filter=flt).num_rows)
    second_stats, second = _stats_of(lambda: ds.to_table(columns=["source_id"], filter=flt).num_rows)
    assert first == second == 0
    assert first_stats["index_page_cache_misses"] > 0 and first_stats["data_bytes_read"] > 0, first_stats
    assert second_stats["index_page_cache_misses"] == 0, second_stats
    assert second_stats["index_page_cache_hits"] == first_stats["index_page_cache_misses"], (first_stats, second_stats)
    assert second_stats["data_bytes_read"] * 20 < first_stats["data_bytes_read"], (first_stats, second_stats)
    # Values that are present: the same windows are answered from the cache, and the rows are the same.
    wanted = [present[k] for k in (3, 40_000, 199_999)]
    expected = sum(1 for s in present if s in frozenset(wanted))
    flt = _in_sql("source_id", wanted)
    stats, got = _stats_of(lambda: ds.to_table(columns=["source_id"], filter=flt).num_rows)
    assert got == expected and stats["index_page_cache_hits"] > 0, (got, expected, stats)


def test_an_indexed_in_decodes_each_dictionary_block_once_not_once_per_window(tmp_path):
    """An indexed IN on a BTREE's dictionary-coded values reads its windows' dictionary blocks (zstd, about 1 MB
    decoded each). Each read used to decode its page's block again: 27 decodes for five windows of one fixture,
    the dictionary of one page decoded for every chunk piece a window reads. Decoded blocks are now kept
    (NANOLANCE_DICT_CACHE_MB, 64 MiB by default), so the query decodes only the blocks not yet kept. The five values
    lie in two pages of the index. Skipped when the cache is tuned, since with it off every read decodes again."""
    if _knob_overridden("NANOLANCE_DICT_CACHE_MB"):
        pytest.skip("NANOLANCE_DICT_CACHE_MB is set in the environment")
    table = _edges_like()
    path = str(tmp_path / "edges_like.lance")
    nl.write_dataset(table, path, max_rows_per_file=1_000_000)
    ds = nl.dataset(path)
    ds.create_scalar_index("source_id", "BTREE", name="source_bt")
    keys = sorted(set(table.column("source_id").to_pylist()))
    wanted = [keys[k] for k in (100, 5_000, 9_000, 13_000, 17_000)]  # sorted: the first windows of the index
    expected = sum(1 for s in table.column("source_id").to_pylist() if s in frozenset(wanted))
    stats, got = _stats_of(lambda: ds.to_table(columns=["source_id"], filter=_in_sql("source_id", wanted)).num_rows)
    assert got == expected and stats["indexed_fragments"] > 0, (got, expected, stats)
    assert stats["index_page_cache_misses"] + stats["index_page_cache_hits"] >= 2, stats
    assert stats["dictionary_blocks_decoded"] <= 2, stats


def test_a_dense_take_of_a_large_column_is_served_from_its_copy_the_second_time(tmp_path):
    """A take that covers a large share of a column (a hub node's 30k edges of a million rows) reads and decodes most
    of the column's pages. A column of more than 16 MB encoded used to be read again for every such take: the decoded
    copy was only kept for columns under 16 MB. It is now kept up to 64 MB, so the second take reads none of the column.
    The table is 600k rows of 64-character hex strings (about 19 MB encoded) and the take covers 30k of them."""
    if _knob_overridden("NANOLANCE_TAKE_CACHE_MB"):
        pytest.skip("NANOLANCE_TAKE_CACHE_MB is set in the environment")
    rng = np.random.default_rng(3)
    n = 600_000
    values = [rng.bytes(32).hex() for _ in range(n)]
    path = str(tmp_path / "wide.lance")
    nl.write_dataset(pa.table({"source_id": pa.array(values)}), path, max_rows_per_file=1_000_000)
    ours = nl.dataset(path)
    encoded = _data_bytes(path)
    assert encoded > 16 << 20, encoded
    rows = sorted(rng.choice(n, 30_000, replace=False).tolist())
    first_stats, first = _stats_of(lambda: ours.take(rows, columns=["source_id"]))
    second_stats, second = _stats_of(lambda: ours.take(rows, columns=["source_id"]))
    assert first.column("source_id").to_pylist() == [values[r] for r in rows]
    assert second.equals(first)
    assert second_stats["take_cache_hits"] >= 1, second_stats
    assert second_stats["data_bytes_read"] * 10 < first_stats["data_bytes_read"], (first_stats, second_stats)


def test_long_text_in_a_default_column_is_fsst_coded_on_disk(tmp_path):
    """A utf8 column of ~560-byte log-like sentences with no field metadata is FullZip over FSST (roadmap F4), as
    pylance writes it. Written as plain FullZip it is the raw text (2.1 MB for 4,000 rows of ~530 bytes); FSST writes
    about a fifth of that, so the data files are guarded at 40% of the raw bytes."""
    rng = np.random.default_rng(5)
    words = np.array(
        "request user session timeout retry connected host port error warning latency cache miss hit queue worker "
        "batch flush".split()
    )
    values = [" ".join(rng.choice(words, 80)) for _ in range(4_000)]
    raw = sum(len(v) for v in values)
    path = str(tmp_path / "logs.lance")
    nl.write_dataset(pa.table({"properties": pa.array(values)}), path)
    on_disk = _data_bytes(path)
    assert on_disk < raw * 0.4, (on_disk, raw)
    assert nl.dataset(path).to_table().column("properties").to_pylist() == values


def test_a_repeated_sparse_take_of_a_mid_size_column_is_served_from_its_copy(tmp_path):
    """An indexed query's few rows (1k of 500k, scattered) taken again and again, as the scalar-index benchmark's
    `all|id < 1000` does: a column under 16 MB encoded keeps its decoded copy after the first take, whatever the take's
    density, so the repeat reads none of it. The density rule for the 16-64 MB columns once dropped this, and every
    repeat read and decoded the column again (CI perf gate: 1.2 ms became 7.5 ms)."""
    if _knob_overridden("NANOLANCE_TAKE_CACHE_MB"):
        pytest.skip("NANOLANCE_TAKE_CACHE_MB is set in the environment")
    rng = np.random.default_rng(5)
    n = 500_000
    values = rng.standard_normal(n)
    path = str(tmp_path / "mid.lance")
    nl.write_dataset(pa.table({"f": pa.array(values)}), path, max_rows_per_file=1_000_000)
    ours = nl.dataset(path)
    encoded = _data_bytes(path)
    assert (1 << 20) < encoded <= 16 << 20, encoded
    rows = sorted(rng.choice(n, 1_000, replace=False).tolist())
    ours.take(rows, columns=["f"])
    first_stats, first = _stats_of(lambda: ours.take(rows, columns=["f"]))
    second_stats, second = _stats_of(lambda: ours.take(rows, columns=["f"]))
    assert first.column("f").to_pylist() == [values[r] for r in rows]
    assert second.equals(first)
    assert second_stats["take_cache_hits"] >= 1 and second_stats["data_bytes_read"] == 0, second_stats


# ------------------------------------------------------------------------------------------ merge_insert keys


@pytest.mark.parametrize("partial", [False, True])
def test_a_small_upsert_holds_only_the_keys_its_source_matches(tmp_path, partial):
    # A merge kept every dataset key in a hash map (one heap string per row): a 3-row upsert into 2M rows took
    # 2.2 s and 300 MB. It keeps only the dataset rows a source key matches now; the partial-schema fill narrows
    # its join the same way.
    n = 200_000
    nl.write_dataset(pa.table({"id": np.arange(n), "a": np.arange(n), "b": np.arange(n)}), tmp_path / "d",
                     max_rows_per_file=50_000)
    source = pa.table({"id": [5, 7, 7_777, n + 1], "a": [-1, -2, -3, -4]})
    if not partial:
        source = source.append_column("b", pa.array([-1, -2, -3, -4]))
    nanolance._reset_work_stats()
    (nl.dataset(tmp_path / "d").merge_insert("id").when_matched_update_all().when_not_matched_insert_all()
     .execute(source))
    assert nanolance._work_stats()["merge_keys_held"] == 3  # the three dataset rows the source matches
    got = nl.dataset(tmp_path / "d").to_table(filter="id in (5, 7, 7777, 200001)").sort_by("id").to_pylist()
    b = [5, 7, 7777, None] if partial else [-1, -2, -3, -4]
    assert got == [{"id": i, "a": a, "b": x} for i, a, x in zip([5, 7, 7777, n + 1], [-1, -2, -3, -4], b)]


@pytest.mark.parametrize("path", ["lance", "lancedb", "lancedb_async"])
def test_a_scan_read_batch_by_batch_decodes_only_what_was_asked_for(tmp_path, path):
    # to_batches / to_reader (and LanceDB's query to_batches, sync and async) read the whole result, then cut it
    # into batches: the first batch of a 4-fragment table cost all 4 fragments. A plain scan is a stream now.
    import asyncio

    import nanolance.lancedb as ldb

    n = 400_000
    nl.write_dataset(pa.table({"id": np.arange(n), "v": np.arange(n, dtype=np.float64)}), tmp_path / "t.lance",
                     max_rows_per_file=100_000)

    def first_batch():
        if path == "lance":
            return next(iter(nl.dataset(tmp_path / "t.lance").to_batches(batch_size=1000)))
        if path == "lancedb":
            return ldb.connect(tmp_path).open_table("t").search().limit(None).to_batches(1000).read_next_batch()

        async def read():
            table = await (await ldb.connect_async(tmp_path)).open_table("t")
            return await (await table.query().to_batches(max_batch_length=1000)).__anext__()

        return asyncio.run(read())

    nanolance._reset_work_stats()
    batch = first_batch()
    stats = nanolance._work_stats()
    assert batch.to_pydict() == {"id": list(range(1000)), "v": [float(i) for i in range(1000)]}
    assert stats["fragment_reads"] <= 2, stats  # measured 1 (the old code: 4)
    assert stats["data_bytes_read"] < 2_000_000, stats  # measured 979 KB of 4.0 MB


def test_a_merge_on_an_integer_key_encodes_only_the_rows_a_source_key_may_match(tmp_path):
    # A merge built a key string for every dataset row to compare it with the source's (a 100k-row upsert into
    # 2M rows spent 75% of its 315 ms there). With one integer key column, a dataset row whose value no source
    # row has is passed over before its key is built.
    n = 200_000
    nl.write_dataset(pa.table({"id": np.arange(n), "a": np.arange(n)}), tmp_path / "d", max_rows_per_file=50_000)
    source = pa.table({"id": [5, 7, 7_777, n + 1], "a": [-1, -2, -3, -4]})
    nanolance._reset_work_stats()
    out = (nl.dataset(tmp_path / "d").merge_insert("id").when_matched_update_all().when_not_matched_insert_all()
           .execute(source))
    assert (out["num_updated_rows"], out["num_inserted_rows"]) == (3, 1)
    stats = nanolance._work_stats()
    assert stats["merge_keys_encoded"] <= 100, stats  # measured 3 (the old code: 200,000)
    assert stats["merge_keys_held"] == 3
