# nanolance

[![linux-bench](https://github.com/yoavbendor/nanolance/actions/workflows/linux-bench.yml/badge.svg)](https://github.com/yoavbendor/nanolance/actions/workflows/linux-bench.yml) [![memory-safety](https://github.com/yoavbendor/nanolance/actions/workflows/memory-safety.yml/badge.svg)](https://github.com/yoavbendor/nanolance/actions/workflows/memory-safety.yml) [![Python bindings](https://github.com/yoavbendor/nanolance/actions/workflows/bindings-python.yml/badge.svg)](https://github.com/yoavbendor/nanolance/actions/workflows/bindings-python.yml) [![docs](https://img.shields.io/badge/docs-yoavbendor.github.io%2Fnanolance-indigo)](https://yoavbendor.github.io/nanolance/)

A C++20 implementation of the [Lance](https://lance.org/format/) columnar format, without the Rust `lance` core:
it writes and reads Lance datasets, builds and searches Lance's indexes, and changes datasets the way Lance does
(appends, deletes, updates, merge-insert, schema changes, compaction, versions, tags, branches), on local disk and
on S3-compatible object stores. What it writes, pylance reads; what pylance writes, it reads; the two use each
other's indexes with the same answers (checked against `pylance` 12.0.0 in CI).

It depends on **nanoarrow** and **zstd**, plus the header-only **[nanom](https://github.com/yoavbendor/nanom)** for
Lance's protobuf metadata. A program links only the parts it calls: a writer of local datasets is under 1 MB.

📖 [Documentation site](https://yoavbendor.github.io/nanolance/) ·
🧱 [How the code is organized](#how-the-code-is-organized) ·
📋 [Spec coverage](#spec-coverage) ·
🛡️ [Memory safety](docs/SAFETY.md) ·
📊 [Benchmarks](#benchmarks) ·
📘 [User guide](docs/USING.md) ·
🧪 [Recipes](docs/RECIPES.md)

## What it does

- **Files:** writes Lance file format 2.2 and reads 2.0 to 2.3, with Lance's encodings:
  bitpacking, run-length, dictionary, FSST, byte-stream split, zstd and LZ4, constant and all-null pages,
  mini-block and full-zip layouts, nested and repeated columns ([src/encoding](src/encoding/README.md),
  [src/file](src/file/README.md)). FSST compresses values averaging 128 bytes or more with AVX-512 when the CPU has it, to the same bytes as the
  portable path (`NANOLANCE_FSST_SIMD=0` turns the kernel off).
- **Tables:** manifests, fragments, deletion files, stable row ids, data overlays, transactions with Lance's
  conflict rules, versions, tags and branches ([src/table](src/table/README.md)).
- **Indexes,** built and searched in Lance's format: scalar (BTree, Bitmap, LabelList, ZoneMap, BloomFilter,
  NGram), full-text (INVERTED, with phrase, fuzzy and boolean queries), and vector (IVF_FLAT, IVF_PQ, IVF_SQ,
  IVF_RQ, IVF_HNSW_FLAT/PQ/SQ). An index survives the dataset's appends, deletes, updates and compactions
  ([src/index](src/index/README.md)).
- **External payloads:** a row can reference bytes that live elsewhere (`uri` + `position` + `size`, a local file
  or `s3://`) instead of copying them in, so a table of packets costs a few bytes a row whatever the payload
  size; the bytes are fetched on demand.
- **Object stores:** reads and writes on `s3://` and S3-compatible stores (MinIO, R2), with Lance's commit
  semantics, through [nanos3reader](https://github.com/yoavbendor/nanos3reader) (libcurl + SigV4, no AWS SDK).
- **Text in any script:** filters compare by character (`LIKE`, `ILIKE`, `lower`, `upper`, `regexp_like` answer as
  pylance does for Hebrew, Arabic, Cyrillic, Greek...), and full-text indexes can ignore Hebrew and Arabic
  pointing and match words with and without diacritics ([docs/FTS_INDEX.md](docs/FTS_INDEX.md)).
- **Three ways in:** a C++ library; a C writer/reader API; `liblance_c`, lance-c's C API over nanolance (code
  written for lance-c links unchanged, [docs/LANCE_C_COMPAT.md](docs/LANCE_C_COMPAT.md)); and Python bindings
  whose `nanolance.lance` module speaks pylance's API ([docs/PYLANCE_COMPAT.md](docs/PYLANCE_COMPAT.md)) and
  `nanolance.lancedb` LanceDB's, sync and async (cognee's LanceDB tests pass on it, [docs/LANCEDB_COMPAT.md](docs/LANCEDB_COMPAT.md)).
- **A hardened reader:** every size and offset read from a file is bounds- and overflow-checked before it drives
  an allocation or a copy, allocations are budgeted, paths are jailed, and the decode path runs under ASan, UBSan
  and libFuzzer in CI ([docs/SAFETY.md](docs/SAFETY.md)).
- **WebAssembly:** the reader builds for the browser and reads datasets over HTTP range requests (`wasm/`).

## Quick start

### Python

```bash
pip install -e bindings/python        # wheels: .github/workflows/wheels.yml
```

```python
import pyarrow as pa
import nanolance.lance as lance       # pylance's API; or nanolance.lance.install_as_lance(), then `import lance`

table = pa.table({"id": [1, 2, 3], "text": ["שלום עולם", "hello world", "fată frumoasă"]})
ds = lance.write_dataset(table, "out.lance")
ds.create_scalar_index("id", "BTREE")
ds.create_scalar_index("text", "INVERTED")
ds.to_table(filter="id > 1", columns=["text"])
ds.to_table(full_text_query="hello")
ds.delete("id = 3")
lance.dataset("out.lance", version=1).take([2, 0])
```

The smaller native API (`nanolance.write_table`, `read_table`, `open_stream`) and the `nanolance` command line
(`convert` from Parquet, `inspect`) are described in [bindings/python/README.md](bindings/python/README.md).

### C

```c
#include "nanolance/nano_lance_writer.h"
#include <nanoarrow/nanoarrow.h>

NanoLanceWriteOptions options = {0};                 // zeroed == the defaults
options.compression_level = 3;
options.compression = true;                          // zstd for strings, byte-stream split for floats

NanoLanceWriter w = {0};
nano_lance_writer_open(&w, "out.lance", &options);
nano_lance_write_batch(&w, &arrow_array, &arrow_schema);  // repeatable; the schema is fixed by the first
nano_lance_writer_commit(&w, /*is_append=*/false);   // false: create, true: append a fragment
nano_lance_writer_close(&w);
// A non-zero return: nano_lance_writer_last_error(&w).
```

### C++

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

Both blocks are compiled and run by ctest (`tests/recipes.cpp`); `make_people` builds an Arrow batch with
nanoarrow and `int64_column` reads one column back ([docs/USING.md](docs/USING.md)).

## Where to go next

An AI assistant given one task and this repository writes working code on the first try for all 15
tasks in [`eval/`](eval/README.md), and uses the library's own call for the job in all 15 (13 before
the current docs), mostly from [docs/RECIPES.md](docs/RECIPES.md).

| | |
|---|---|
| [docs/USING.md](docs/USING.md) | the user guide: linking, the C++, C and Python APIs, ownership, compression, the data model |
| [docs/RECIPES.md](docs/RECIPES.md) | one compiled C++ recipe per task: append, delete, update, merge-insert, add a column, compact, restore, scalar / vector / full-text index and search, external payloads |
| [examples/](examples/README.md) | whole tasks as self-checking programs: filtered reads, versions, indexes, search, external payloads, Arrow streams, damaged files |
| [docs/GOTCHAS.md](docs/GOTCHAS.md) | what trips people and AI assistants up, with the fix |
| [docs/TYPES.md](docs/TYPES.md) | every Arrow type: round-trips, read only, or refused |
| [docs/CONFIGURATION.md](docs/CONFIGURATION.md) | environment variables and work counters |
| [docs/SAFETY.md](docs/SAFETY.md) | what the hardened reader checks |
| [AGENTS.md](AGENTS.md) | working on nanolance itself: layout, build, tests, rules |

## Building

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build -L smoke               # or -L layer:table for one layer's tests
```

CMake 3.22+ and a C++23 compiler to build (GCC 12 or later, Clang, AppleClang; the public headers are C++20, so a
consumer needs C++20); the first configure fetches nanoarrow, zstd, nanom and CLI11. Behind a firewall,
`NANOLANCE_GIT_BASE` points every fetch at a mirror ([docs/BUILDING_BEHIND_A_FIREWALL.md](docs/BUILDING_BEHIND_A_FIREWALL.md)).

Platforms, build options and what a program links: [docs/USING.md](docs/USING.md#building).

Embedding in another CMake project ([docs/USING.md](docs/USING.md#linking)): `add_subdirectory` with `NANOLANCE_BUILD_TESTS` off and `NANOLANCE_FETCH_DEPS` on (unless the parent already provides nanoarrow and zstd; without either, nanolance skips itself), then link `nanolance`
(`nanolance::nanolance`); `nanolance_reader` alone is enough to fetch external payloads.

## Examples

- [`examples/ndjson2lance`](examples/ndjson2lance/README.md) reads mixed JSON-lines logs and writes one Lance table per
  record shape, with a catalog and a rejects table. It is off by default (`-DNANOLANCE_BUILD_NDJSON2LANCE=ON`).
- On a 1 GB stream it takes 6.823 s and 147.9 MB peak RSS, against 38.388 s and 2,191.3 MB for `pyarrow.json` with
  pylance; output 170.1 MB against 122.7 MB ([bench/ndjson/README.md](bench/ndjson/README.md)).

## How the code is organized

`src/` is eleven layers, each using only the ones below it (`tools/check_layers.py` checks every include in CI).
Each layer's README says what it is for, how to use it, and what of the Lance specification it implements;
its tests are in `tests/<layer>/` (`ctest -L layer:<layer>`).

The table runs from the bottom layer (1, base) to the top layer (11, api). [docs/LAYERS.md](docs/LAYERS.md) has
the diagram and each layer's direct dependencies.

| Number | Layer | What it is |
|---|---|---|
| 1 | [base](src/base/README.md) | threads, buffers, caches, Unicode, small utilities |
| 2 | [io](src/io/README.md) | where bytes live: local files and object stores |
| 3 | [arrow](src/arrow/README.md) | Arrow arrays and schemas, and how they map to Lance's types |
| 4 | [encoding](src/encoding/README.md) | how one page of one column is laid out, both directions |
| 5 | [file](src/file/README.md) | a `.lance` file: pages, column metadata, global buffers, footer |
| 6 | [table](src/table/README.md) | what a version is: manifest, fragments, deletions, row ids, transactions, refs |
| 7 | [expr](src/expr/README.md) | what a filter means |
| 8 | [scan](src/scan/README.md) | reading rows of fragments, given a row selection |
| 9 | [index](src/index/README.md) | each index kind: build, search, describe |
| 10 | [dataset](src/dataset/README.md) | user operations: writes, updates, merge-insert, compaction, index lifecycle |
| 11 | [api](src/api/README.md) | the C APIs and lance-c |

[src/README.md](src/README.md) has the rules between them. Public headers are in `include/nanolance/`.

## Spec coverage

Every layer README ends with a table: one row per item of the [Lance format specification](https://lance.org/format/)
(an encoding, a page layout, a manifest feature, a transaction and its conflict rules, an index's files), its
status, where it is implemented, and the tests that prove it, marked *unit* (nanolance's own tests) or *interop*
(compared against files pylance writes or reads). `tools/check_spec.py` checks in CI that every named function and
test exists and that every module has a test of its own.

<!-- spec-summary:start -->
| layer | done | partial | missing | n/a | modules with a test in their layer |
|---|---|---|---|---|---|
| [base](src/base/README.md#spec-coverage) | 14 | 0 | 0 | 1 | 17/17 |
| [io](src/io/README.md#spec-coverage) | 7 | 2 | 2 | 0 | 5/7 |
| [arrow](src/arrow/README.md#spec-coverage) | 18 | 3 | 0 | 1 | 8/8 |
| [encoding](src/encoding/README.md#spec-coverage) | 22 | 8 | 4 | 1 | 21/24 |
| [file](src/file/README.md#spec-coverage) | 14 | 4 | 2 | 1 | 4/4 |
| [table](src/table/README.md#spec-coverage) | 37 | 16 | 13 | 1 | 18/18 |
| [expr](src/expr/README.md#spec-coverage) | 17 | 1 | 3 | 0 | 1/1 |
| [scan](src/scan/README.md#spec-coverage) | 19 | 2 | 1 | 1 | 1/1 |
| [index](src/index/README.md#spec-coverage) | 31 | 14 | 9 | 0 | 18/20 |
| [dataset](src/dataset/README.md#spec-coverage) | 22 | 4 | 0 | 0 | 6/7 |
| [api](src/api/README.md#spec-coverage) | 13 | 2 | 1 | 0 | 5/9 |
| **all** | **214** | **56** | **35** | **6** | |
<!-- spec-summary:end -->

What the tables mark missing is the roadmap's raw material ([notes/ROADMAP.md](notes/ROADMAP.md)).

## Benchmarks

**Live results: [yoavbendor.github.io/nanolance/bench](https://yoavbendor.github.io/nanolance/bench/)**, updated by
every benchmark run. The table below is the latest run's summary.

<!-- bench-summary:start -->

Latest run: 2026-11-17 09:54 UTC on `main` (`18a4a14`), [full results](https://yoavbendor.github.io/nanolance/bench/).

| Benchmark | Reference | nanolance speed | Faster in |
|---|---|---:|---:|
| Read, C++ library, all cores | pylance | 3.07× | 26 of 27 |
| Read, C++ library, 1 core | pylance | 4.16× | 27 of 27 |
| Write, C++ library, all cores | pylance | 2.15× | 26 of 27 |
| Write, C++ library, 1 core | pylance | 2.03× | 26 of 27 |
| Read, Python binding, all cores | pylance | 3.04× | 27 of 27 |
| Write, Python binding, all cores | pylance | 2.01× | 26 of 27 |
| Scalar indexes, build | Rust Lance | 1.93× | 5 of 5 |
| Scalar indexes, query | Rust Lance | 3.02× | 14 of 14 |
| Vector indexes, build | Rust Lance | 1.03× | 1 of 3 |
| Vector indexes, search | Rust Lance | 3.43× | 12 of 12 |
| Full-text index, build | Rust Lance | 1.55× | 1 of 1 |
| Full-text index, search | Rust Lance | 11.69× | 7 of 7 |

<!-- bench-summary:end -->

![nanolance benchmark summary](https://yoavbendor.github.io/nanolance/bench/summary.svg)

Speed is the reference's median time over nanolance's: above 1× nanolance is faster. The matrix covers 27 Arrow
data types written and read by the C++ library and the Python binding, every read checked against its source;
the index suites build and query scalar, vector and full-text indexes against the `lance` crate with no Python in
the process, and the answers must agree before a time is reported. [docs/PERFORMANCE_GATE.md](docs/PERFORMANCE_GATE.md)
is the gate that fails a CI run when nanolance loses ground; memory, file sizes, program sizes and the full-scale
runs are in [docs/BENCHMARKS.md](docs/BENCHMARKS.md). Those full-scale numbers are dated 2026-10-17, from a local
machine and an earlier commit; the table above is the latest CI run, and its full record is on the results page.

## Related projects

- [nanoarrow2parquet](https://github.com/yoavbendor/nanoarrow2parquet): the same Arrow batches to Parquet.
- [nanom](https://github.com/yoavbendor/nanom): the parser-combinator library behind `examples/pcapng2lance`, a
  streaming pcapng to Lance converter, and its DPAR / LLDP tools.
- [nanos3reader](https://github.com/yoavbendor/nanos3reader): the S3 client.

## Version and license

Version **0.2.0** (`nanolance::library_version()`, `include/nanolance/version.hpp`).
[Apache-2.0](LICENSE); see [NOTICE](NOTICE) and [THIRD-PARTY-LICENSES.md](THIRD-PARTY-LICENSES.md). nanolance is
an independent implementation of the Lance format: it does not link the Rust `lance` crate; its protobuf message
definitions are derived from Lance's Apache-2.0 `.proto` schemas.
