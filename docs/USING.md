# Using nanolance

The user guide: how to link nanolance, write and read datasets from C++, C and Python, choose the
compression, and model your data so the files stay small. Task-by-task code (append, delete,
merge-insert, indexes, search, versions) is in [RECIPES.md](RECIPES.md); the traps are in
[GOTCHAS.md](GOTCHAS.md). Working **on** nanolance instead? Read [AGENTS.md](https://github.com/yoavbendor/nanolance/blob/main/AGENTS.md).

## Names

| what | name |
|---|---|
| C++ namespace | `nano_lance` |
| headers | `#include "nanolance/nanolance.hpp"` for the whole public C++ API, or one of the [public headers](HEADERS.md) |
| CMake target | `nanolance::nanolance` (or `nanolance`); `nanolance_reader` alone to only fetch external blobs |
| C API | `nano_lance_*` in `nanolance/nano_lance_writer.h`, `nanolance/nano_lance_reader.h` |
| Python | `import nanolance` (native), `import nanolance.lance` (pylance's API) |

## Linking

```cmake
add_subdirectory(nanolance)                     # or FetchContent; see "Building" below
target_link_libraries(my_app PRIVATE nanolance::nanolance)
```

Embedded this way, nanolance uses the parent's `nanoarrow` and `zstd` targets when it has them, and
fetches them itself with `-DNANOLANCE_FETCH_DEPS=ON` when it does not.

## The C++ API in one page

A dataset is a directory. Every commit (write, append, delete, update, merge-insert, new column,
index, compaction, restore) makes a new **version**, numbered from 1; every old version stays
readable until it is cleaned up. Calls return `bool` and leave a message in a `std::string& error`
(the `Writer` keeps its own, `writer.error()`); nothing throws.

Build Arrow data with any Arrow C producer; here, nanoarrow:

<!-- snippet: tests/recipes.cpp#build_batch -->
```cpp
// Build a two-column batch (id int64, name utf8) with nanoarrow. Any Arrow C producer works the
// same way (Arrow C++ ExportRecordBatch, pyarrow's _export_to_c, DuckDB, ...).
bool make_people(std::int64_t first, std::int64_t count, ArrowArray* batch, ArrowSchema* schema) {
    ArrowSchemaInit(schema);
    if (ArrowSchemaSetTypeStruct(schema, 2) != NANOARROW_OK ||
        ArrowSchemaSetType(schema->children[0], NANOARROW_TYPE_INT64) != NANOARROW_OK ||
        ArrowSchemaSetName(schema->children[0], "id") != NANOARROW_OK ||
        ArrowSchemaSetType(schema->children[1], NANOARROW_TYPE_STRING) != NANOARROW_OK ||
        ArrowSchemaSetName(schema->children[1], "name") != NANOARROW_OK ||
        ArrowArrayInitFromSchema(batch, schema, nullptr) != NANOARROW_OK ||
        ArrowArrayStartAppending(batch) != NANOARROW_OK)
        return false;
    for (std::int64_t id = first; id < first + count; ++id) {
        const std::string name = "user-" + std::to_string(id);
        if (ArrowArrayAppendInt(batch->children[0], id) != NANOARROW_OK ||
            ArrowArrayAppendString(batch->children[1], ArrowCharView(name.c_str())) != NANOARROW_OK ||
            ArrowArrayFinishElement(batch) != NANOARROW_OK)
            return false;
    }
    return ArrowArrayFinishBuildingDefault(batch, nullptr) == NANOARROW_OK;
}
```

Write it. **Ownership:** `write_batch` copies what it needs, so the caller still owns the
`ArrowArray` and `ArrowSchema` afterwards, success or failure, and releases them:

<!-- snippet: tests/recipes.cpp#write -->
```cpp
ArrowArray batch{};
ArrowSchema schema{};
if (!make_people(0, 1000, &batch, &schema)) return;

nano_lance::Writer writer;  // namespace nano_lance; headers and CMake target are "nanolance"
bool ok = writer.open(path, {.compression = true})  // zstd for string/binary pages
          && writer.write_batch(&batch, &schema)     // may be called many times
          && writer.commit();                         // one commit = one dataset version
if (!ok) std::fprintf(stderr, "write failed: %s\n", writer.error());  // error() is a const char*

// write_batch copies what it needs: the caller still owns both and releases them.
batch.release(&batch);
schema.release(&schema);
```

Read it back with a projection and a filter. The SQL dialect (comparisons, `AND`/`OR`/`NOT`, `IN`,
`BETWEEN`, `LIKE`, `IS NULL`, arithmetic, casts and functions) is listed in
[`expr.hpp`](https://github.com/yoavbendor/nanolance/blob/main/include/nanolance/expr.hpp):

<!-- snippet: tests/recipes.cpp#scan -->
```cpp
const std::vector<std::string> columns = {"name", "id"};  // projection; null = every column
const std::string filter = "id >= 100 AND id < 110 OR name = 'user-7'";  // SQL, see expr.hpp
nano_lance::LanceScanRequest request;
request.columns = &columns;
request.filter = &filter;

ArrowSchema schema{};
std::vector<ArrowArray> batches;
std::string error;
if (!nano_lance::lance_dataset_scan(path, request, schema, batches, error)) {
    std::fprintf(stderr, "scan failed: %s\n", error.c_str());
    return;
}
const bool schema_order = std::string(schema.children[0]->name) == "id";  // not the order asked
std::vector<std::int64_t> ids = int64_column(schema, batches, "id");  // releases batches and schema
```

What a read returns: one `ArrowSchema` (a struct) and a `std::vector<ArrowArray>` of struct batches,
one or more per fragment, whose children are the projected columns in the dataset's schema order
(not the order of `columns`: find one by `schema.children[i]->name`). You own all of it. This helper reads one int64 column and releases everything:

<!-- snippet: tests/recipes.cpp#read_column -->
```cpp
// A read returns one ArrowSchema and a vector of ArrowArray batches. Each batch is a struct array
// whose children are the projected columns in the dataset's schema order (not the order of
// `columns`), so find a column by name. The caller owns both and releases every batch and the schema.
int child_index(const ArrowSchema& schema, const std::string& name) {
    for (std::int64_t i = 0; i < schema.n_children; ++i)
        if (name == schema.children[i]->name) return int(i);
    return -1;
}

std::vector<std::int64_t> int64_column(ArrowSchema& schema, std::vector<ArrowArray>& batches, const std::string& name) {
    std::vector<std::int64_t> out;
    const int child = child_index(schema, name);
    for (ArrowArray& batch : batches) {
        ArrowArrayView view;
        if (child >= 0 && ArrowArrayViewInitFromSchema(&view, schema.children[child], nullptr) == NANOARROW_OK &&
            ArrowArrayViewSetArray(&view, batch.children[child], nullptr) == NANOARROW_OK)
            for (std::int64_t i = 0; i < batch.length; ++i) out.push_back(ArrowArrayViewGetIntUnsafe(&view, i));
        if (child >= 0) ArrowArrayViewReset(&view);
        batch.release(&batch);
    }
    batches.clear();
    if (schema.release) schema.release(&schema);
    return out;
}
```

The reader entry points, all in `lance_table_reader.hpp`:

| call | reads |
|---|---|
| `lance_table_read_dataset(path, schema, batches, error)` | every column and row of the latest version |
| `lance_dataset_scan(path, request, ...)` | `LanceScanRequest`: `columns`, `filter`, `has_version`/`version`, `range` (`offset`, `length`), `fragment_ids`, `with_row_id`, `with_row_address` |
| `lance_dataset_take(path, request, indices, ...)` | rows by position (0-based over the whole dataset) |
| `lance_dataset_take_rows(path, request, addresses, ...)` | rows by row address (ascending); what searches return |
| `lance_table_count_rows`, `dataset_info` (`dataset.hpp`) | counts and fragments from the manifest, no data read |

Each read takes a last argument `trusted_input = false`. Leave it false for files you did not write:
that is the hardened path ([SAFETY.md](SAFETY.md)). `true` skips some allocation limits for a pipeline
that reads only its own output.

## The C API

```c
#include "nanolance/nano_lance_writer.h"
#include <nanoarrow/nanoarrow.h>

NanoLanceWriteOptions options = {0};                 // zeroed == the defaults
NanoLanceWriter w = {0};
options.compression_level = 3;
options.compression = true;                          // Lance-compatible compression (see [Compression](#compression))
nano_lance_writer_open(&w, "out.lance", &options);
nano_lance_write_batch(&w, &arrow_array, &arrow_schema);  // call repeatedly; schema is fixed after #1
nano_lance_writer_commit(&w, /*is_append=*/false);
nano_lance_writer_close(&w);
// On any non-zero return, read nano_lance_writer_last_error(&w).
```

From C++, `nano_lance::Writer` (above) (`nanolance/writer.hpp`) is the same thing with the handle owned:
`open(path, {.compression_level = 3, .compression = true})`, then `write_batch` / `commit`, and the
destructor closes it.

Lifecycle rules:
- Schema is locked after the first batch; all batches in a writer session share it.
- Options go to `nano_lance_writer_open`. The older `nano_lance_writer_init` / `init_append` plus
  `set_*` calls still work and produce byte-identical files, but each `set_*` must precede the first
  `write_batch` and only says so at runtime (`INVALID_STATE`).
- **Nulls are stored** via Lance's definition-level layer, and stock Lance reads them back: in
  fixed-width columns (int, float, bool, timestamp/date/time, decimal, `fixed_size_binary`) and in
  variable-width ones (`utf8`, `binary`). A null **struct** (as opposed to a null field inside one) is stored
  as its own definition level, at any depth and under lists, as Lance stores it (`test_lance_parity.py`,
  `test_lance_list_writes.py`). A null-typed child (`list<null>`, `large_list<null>`, `struct<a: null>`,
  `list<struct<a: null>>`, `map<utf8, null>`) is written as Lance's all-null page: a constant with no value and
  the levels of the layers above it, as pylance 12 writes it (`test_null_children_write.py`). A null row in a
  `lance.blob.v2` column is stored too, external references
  included, with pylance's page layout (`test_blob_kinds.py::test_null_external_references_written_as_pylance_writes_them`).
  `nano_lance_writer_set_ignore_nullability` is a no-op kept for compatibility; the manifest's
  nullable flag now mirrors the Arrow schema, as pylance's does.
- Types nanolance cannot round-trip are refused at `write_batch` rather than written, each by name: a
  `timestamp` whose timezone is a UTC offset rather than an IANA name (Lance panics on those), a
  `fixed_size_list` of a list, large list or map (`fixed_size_list of '+l' is not supported`; pylance refuses
  the type too), a `fixed_size_list` of `fixed_size_list` under a struct or list (`a fixed_size_list of fixed_size_list under a
  struct or list is read but not written yet`; at the top level it is written, with nulls at both levels), a
  `fixed_size_list` of structs under a struct or list (`a fixed_size_list of structs inside a struct or list is
  not written yet`), a struct marked
  `lance-encoding:packed` (`a packed struct is read but not written yet`), and a dictionary inside a struct
  or list with non-int32 indices (`writing it is not supported unless its indices are int32`). Top-level
  Arrow dictionaries with an integer index are written. Everything else round-trips, including
  `list`/`large_list`/`map` at any nesting depth, `large_utf8`/`large_binary`, `float16`, `duration` and
  `fixed_size_list` vectors -- README "Types" is the exact table.
- nanolance reads back everything it writes, and the columns the Rust `lance` crate writes for those
  types, nested ones included, and reads more than it writes: format 2.0 to 2.3 files, packed structs
  (fixed- and variable-width children), the sparse page layout, legacy blob columns (2.1), blob v2 structs
  in standalone files, fixed-size lists of fixed-size lists, and lists of fixed-size lists of structs
  (README "Types").
- `commit(is_append=false)` creates; `commit(is_append=true)` (or `nano_lance_writer_init_append`)
  adds a fragment to an existing dataset.

`arrowipc2lance` reads its Arrow IPC stream from `-i/--input FILE` or, with neither given, stdin.

`examples/ndjson2lance` routes mixed JSON-lines records into one Lance table per record shape. It is built with
`-DNANOLANCE_BUILD_NDJSON2LANCE=ON` (OFF by default) and fetches simdjson through FetchContent; offline, pass
`-DFETCHCONTENT_SOURCE_DIR_SIMDJSON=...` with a local copy. pylance refuses top-level field names that contain `.`,
and nanolance's writer still accepts them, so a tool that wants pylance-readable output must rename them:
ndjson2lance renames `.` to `_`.

Read back with `nano_lance::lance_table_read_dataset(path, schema, batches, error)` (C++,
`nanolance/lance_table_reader.hpp`) or fetch external bytes with
`nano_lance_fetch_external_blob(uri, position, size, ...)`.

## Python

First-class Python bindings live in [`bindings/python/`](bindings/python/) (`pip install -e bindings/python`).
They wrap the same C API via nanobind and the Arrow PyCapsule interface — zero-copy in/out of pyarrow,
polars, etc. The module is `import nanolance` (not `lance`; that name is the official `pylance` SDK).

```python
import pyarrow as pa
import nanolance

table = pa.table({"uri": ["s3://b/f.pcapng"] * 1000, "position": range(1000), "size": [1500] * 1000})
nanolance.write_table(table, "out.lance", compression=True)
roundtrip = pa.table(nanolance.read_table("out.lance"))

# Projection, and a fragment-at-a-time stream for datasets larger than memory:
subset = pa.table(nanolance.read_table("out.lance", columns=["uri", "size"]))
for batch in pa.RecordBatchReader.from_stream(nanolance.open_stream("out.lance")):
    ...
```

Key options mirror the C writer: `compression=True`, `WriteOptions(append=True)`, etc. See
`bindings/python/README.md` for install, tests (`pytest`), and pylance interop checks.

`read_table` and `open_stream` both take `offset=`/`length=` for a row range. Fragments outside the
range are never opened (measured 29x faster for a 1k-row range of a 4M-row, 16-fragment dataset), so
the saving is proportional to fragments skipped, not rows dropped -- write with
`max_rows_per_fragment` if range reads matter to you.

`nanolance.count_rows(path)` and `nanolance.read_schema(path)` answer from the manifest without
opening a data file -- use them instead of reading a table to find out how big it is or what is in it.

`read_table` decodes up front and raises at call time; `open_stream` decodes one fragment per pull,
so errors surface from the first pull instead (as `OSError`) and the handle is single-shot. Prefer
`open_stream` for bounded peak memory (measured 0.09x the dataset against 1.01x) and a fast first
batch; prefer `read_table` when you want the whole thing and up-front errors.

The package also installs a CLI, `nanolance` (equivalently `python -m nanolance`):

```bash
nanolance convert in.parquet out.lance --compress   # batch at a time; prints both sizes
nanolance inspect out.lance                         # rows, on-disk bytes, schema
```

`convert` takes `--columns`, `--rows-per-fragment`, `--batch-size`, `--no-structural`,
`-l/--compression-level` and `--overwrite`. It refuses a non-parquet extension and an existing output
by name rather than guessing.

Parquet Python bindings are a separate package in
[nanoarrow2parquet](https://github.com/yoavbendor/nanoarrow2parquet) (`nanoarrow_io.parquet`).

## Compression

There are **two independent knobs** (this changed — there used to be one `--compress` switch):

- **Structural encodings** — bitpacking, ConstantLayout, RLE, dictionary, dict+RLE. These are lossless
  and cheap (usually *faster* to write than plain, always smaller), so they are **ON by default**:
  `nano_lance_writer_set_structural_encoding(&w, true)` (default). Disable with the setter, or
  `arrowipc2lance --no-structural`, to emit plain flat/variable-width pages ("raw" Lance output).
- **zstd** — a real CPU-for-size tradeoff, applied to high-cardinality variable-width (string/binary)
  columns, and to `float`/`double` fixed-width columns (byte-stream-split + zstd — the same technique
  stock Lance itself uses for these types, since compressing already-interleaved float bytes barely
  helps). **Off by default**: `nano_lance_writer_set_compression(&w, true)` (CLI `--compress`).

Both stay readable by stock `lance`; nanolance's own reader decodes them transparently. The picked
encoding per column type:

| Column type | Encoding applied | Knob | Measured (50k pcap-like rows) |
|---|---|---|---|
| Integer 8/16/32/64-bit | FastLanes **InlineBitpacking** (1024-value blocks) | structural (default) | int64 ~10-bit values: 84 → 3.4 B/row |
| Constant column (all rows equal), fixed **or** string/binary | **ConstantLayout** (value stored once; ~0 data bytes) | structural (default) | constant int → 0.007, constant URI string → 0.009 B/row |
| Low-cardinality run-length column, fixed **or** string | **RLE** (ints) / **Dictionary+RLE** (strings) | structural (default) | run-length URI: 2.90 → 0.033 B/row (87×); run-length int: → 0.027 B/row |
| String / binary (non-constant, high-cardinality) | **zstd** (`General(ZSTD)`, `[u64 len][zstd]` per chunk) | `--compress` (opt-in) | repetitive string: 7.6 → ~3 B/row |
| utf8 / large_utf8 FullZip column (default column, values averaging 128 bytes or more, `--compress` off) | **FSST per value**, `FullZip{values=Fsst{table, Variable}}`: one table per column in every page's descriptor; a page the table does not pay on, or with a value over 32 KiB, stays plain | structural (default) | `db_query` detail column (29,939 rows, ~864 B): 872.3 → 150.4 B/row (pylance 154.6) |
| `float` / `double` fixed-width | **byte-stream-split + zstd** (`General(ZSTD){ ByteStreamSplit{ Flat } }`) | `--compress` (opt-in) | smooth double column: ~23% smaller |
| `bool` fixed-width | **bit-packed** (`Flat{bits_per_value:1}`, LSB-first, same as stock Lance) | always on | 200k rows: ~200 KB → ~25 KB (8×) |

So a blob.v2 run-length URI column is now tiny **without** `--compress`; `--compress` only adds zstd on
top for the genuinely high-cardinality string columns. `--compress` output is byte-identical to the
old single-switch `--compress` (structural was always part of it); the default (no `--compress`) output
now carries the structural encodings instead of plain pages.

`compression_level` is the zstd level (also used as a hint; 0 = zstd default) and applies only to the
zstd path; structural encodings ignore it.

FSST compression (the string columns above) runs on an AVX-512 kernel when the CPU has AVX-512F, DQ and
POPCNT and a batch's values average 128 bytes or more. It writes the same bytes as the portable compressor, which the unit tests and the byte-identity runs
check; `NANOLANCE_FSST_SIMD=0` turns the kernel off for A/B runs.

### nanolance-only option: external-URI dictionary

`nano_lance_writer_set_blob_uri_dictionary(&w, true)` deduplicates identical external URIs in a
`lance.blob.v2` column (stores each URI once, references by index). It is **not Lance-readable** for
that column and is create-mode only. Use it only if you stick with the packed blob-v2 descriptor and
do not need third-party Lance tools to read those blob columns.

## Data model: small files of references

To compete with Parquet, **model external references as ordinary typed columns**, not the packed
`lance.blob.v2` descriptor:

- Good: three columns `uri` (string), `position` (uint64), `size` (uint64). You fetch payloads
  yourself with `nano_lance_fetch_external_blob(uri, position, size, ...)`.
- Avoid for size: the blob-v2 FullZip packed descriptor. Measured at ~41 B/row because it row-zips
  raw `position`/`size`/`uri` per row with no per-column dictionary/RLE/bitpacking.

Measured, same 50k rows, `--compress`, columns model: **3.39 B/row** (constant URI 0.009 + constant
size 0.007 + bitpacked monotonic position 3.38), at parity with the Lance reference writer (3.21) and
now dominated only by the `position` column. The blob-v2 packed descriptor for the same data was
41 B/row. Prefer the columns model unless you specifically need Lance's native blob-fetch semantics.
To push `position` lower, store it as first-offset + deltas at the application level (the delta column
becomes constant/low-range → ~0); Lance has no transparent delta encoding. True low-cardinality
(non-constant) string columns still fall back to zstd until RLE/dictionary land.

Tips that help the encoders:
- Constant fields (snaplen, a fixed capture size, a per-file URI as a separate constant column) →
  ConstantLayout → ~0.
- Monotonic offsets: bitpacking handles them; storing first-offset + deltas as the column (your
  choice) makes the delta column constant/low-range → near-0 (the un-delta is your application's job;
  Lance has no transparent delta encoding).

## Performance

`docs/BENCHMARKS.md` (from `tools/bench_matrix.py`) is the current, complete comparison: 27 data
types, nanolance C++ and Python against Rust Lance (pylance, and the `lance` crate with no Python via
`tools/lance_rs_bench`) on one core and on all cores, with Parquet as a yardstick, every read
verified, plus peak memory and program size, and COCO / Speech Commands training epochs
(`tools/bench_multimodal.py`). Geometric means on 4 cores: reads 2.78x faster than Rust Lance with both
on all cores and 2.91x with both on one; writes 1.92x / 1.48x; 26 of 27 reads and 21 of 27 writes
faster on all cores; files 99% of Rust's size; peak read memory 3.1x less than the lance crate, and
write memory 3.3x less with a 4 MiB `max_pending_bytes`; a stripped reader+writer program is 2.5 MB
against 165 MB. Where Rust (all cores) still leads: writes of one large list/map column and of random
binary blobs -- a column's pages are cut one after another (AGENTS.md §6a has the threading rules).
Where Parquet's files are smaller: sorted or low-range numbers (delta and dictionary
encodings), where both Lance writers produce the same larger files.

Allocator note: with glibc's default allocator a large read pays page faults for fresh memory;
nanolance asks for transparent huge pages on outputs of 8 MiB or more, and keeps released output
buffers for reuse (`NANOLANCE_BUFFER_POOL_MB`, default 128) -- parallel reads depend on it, since glibc
does not recycle memory across threads. A retaining allocator (jemalloc, mimalloc, or
`MALLOC_MMAP_THRESHOLD_`/`MALLOC_TRIM_THRESHOLD_`) can still gain a little on one thread.

## Checking that Lance reads your files

```bash
# build (see [Building](#building)), then:
python - <<'PY'
import lance
ds = lance.dataset("out.lance"); t = ds.to_table()
print(t.num_rows, t.schema)   # values must match what you wrote
PY
```
The repo's C++ smoke tests cover writer→reader round-trips without Python. Run:
`ctest --test-dir build -L smoke`. Keep new encodings behind a round-trip test that also checks the
on-disk size shrank.

## Building

- Standalone: `cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release && cmake --build build -j`.
  First configure uses FetchContent for nanoarrow (pinned), zstd, CLI11 (needs network).
- **zstd under MinGW/Windows:** if a system MSVC `zstd_static` is on the prefix path, linking fails
  with undefined `__security_cookie`. Force the source build:
  `-DCMAKE_DISABLE_FIND_PACKAGE_zstd=ON`.
- Tools (`arrowipc2lance`) need CLI11; turn off with `-DNANOLANCE_BUILD_TOOLS=OFF` if unavailable.
- **`-DNANOLANCE_ENABLE_AVX2=ON`** compiles nanolance's own targets (not FetchContent'd dependencies)
  with `-march=haswell` (AVX2 + BMI2 + FMA). Off by default because it raises the minimum supported CPU
  to Haswell-class (~2013+ Intel/AMD) for whoever links the library — a real portability tradeoff, not a
  free win, so it must be opted into explicitly. Measured (callgrind, this repo's own benchmark
  datasets): bitpack-heavy columns ~11-20% fewer instructions on write/read; zstd-heavy high-cardinality
  string columns ~4-11% (zstd's own compiled-in dispatch is unaffected — the win here is nanolance's own
  auto-vectorizable loops); float/bool paths see negligible change (already memory-bound). A *scoped*
  per-function `[[gnu::target("avx2")]]`/`target_clones` dispatch was tried and measured to give no
  benefit on the FastLanes pack/unpack kernels specifically, because it blocks inlining across the
  attribute boundary — the win only shows up compiling the whole translation unit at this target, which
  is what this flag does.

**Platforms.** Linux (`linux-bench.yml`; ASan and UBSan in `memory-safety.yml`) and macOS (`macos-15`, `ci-platforms.yml`) build the library and run `ctest` on pushes that change it.
Windows (MSVC, `windows-2022`) runs the same job by hand; its test suite passes there, and the bash smoke tests are
disabled on Windows. File names are UTF-8 on every platform ([src/base/utf8_path.hpp](https://github.com/yoavbendor/nanolance/blob/main/src/base/utf8_path.hpp)), and
the path jail refuses a backslash everywhere and, on Windows, drive-relative names, `:` streams and reserved device
names ([docs/SAFETY.md](SAFETY.md)).

| Option | Default | |
|---|---|---|
| `NANOLANCE_ENABLE_S3` | OFF | `s3://` reads and writes through nanos3reader (needs libcurl) |
| `NANOLANCE_BUILD_TESTS` | ON standalone | the C++ tests, registered with ctest |
| `NANOLANCE_BUILD_TOOLS` | ON | the `nanolance` command line (import, info, cat, stitch) |
| `NANOLANCE_BUILD_LANCE_C` | ON | `liblance_c`, lance-c's C API |
| `NANOLANCE_WITH_JIEBA` | ON | the jieba tokenizer for Chinese full-text search (embeds its model) |
| `NANOLANCE_ENABLE_AVX2` | OFF | compile for Haswell and later (AVX2, BMI2, FMA) |
| `NANOLANCE_WERROR` | OFF | warnings are errors on nanolance's own targets (CI turns it on) |
| `NANOLANCE_SANITIZER` | | e.g. `address,undefined` |
| `NANOLANCE_BUILD_FUZZERS` | OFF | libFuzzer harnesses over the decode path (Clang) |
| `NANOLANCE_BUILD_EXAMPLES` | ON standalone | `examples/pcapng2lance` (needs the nanom submodule: `git clone --recursive`) |

**What a program links** is what it calls: the library is static and split by layer, so a writer of local
datasets does not carry the index code or the S3 client. Measured, stripped, x86-64 Release: a local writer
about 0.9 MB, a writer to S3 about 1.2 MB, everything about 3.6 MB. A reader that must not link the index code
calls `lance_dataset_scan_core` instead of `lance_dataset_scan` ([src/scan](https://github.com/yoavbendor/nanolance/blob/main/src/scan/README.md)).
