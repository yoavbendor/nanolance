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
🤖 [Agent integration guide](AGENTS.md)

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

```cpp
#include "nanolance/writer.hpp"
#include "nanolance/lance_table_reader.hpp"

nano_lance::Writer writer;                           // owns the handle; the destructor closes it
if (!writer.open("out.lance", {.compression = true}) || !writer.write_batch(&array, &schema) || !writer.commit()) {
    return writer.error();
}

nano_lance::LanceScanRequest request;                // columns, filter, range, version, row ids...
const std::string filter = "id > 1";
request.filter = &filter;                            // answered from the scalar indexes when they can
ArrowSchema out_schema{};
std::vector<ArrowArray> batches;
std::string error;
nano_lance::lance_dataset_scan("out.lance", request, out_schema, batches, error);
```

## Building

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build -L smoke               # or -L layer:table for one layer's tests
```

CMake 3.22+ and a C++23 compiler to build (GCC 12 or later, Clang, AppleClang; the public headers are C++20, so a
consumer needs C++20); the first configure fetches nanoarrow, zstd, nanom and CLI11. Behind a firewall,
`NANOLANCE_GIT_BASE` points every fetch at a mirror ([docs/BUILDING_BEHIND_A_FIREWALL.md](docs/BUILDING_BEHIND_A_FIREWALL.md)).

**Platforms.** Linux (`linux-bench.yml`; ASan and UBSan in `memory-safety.yml`) and macOS (`macos-15`, `ci-platforms.yml`) build the library and run `ctest` on pushes that change it.
Windows (MSVC, `windows-2022`) runs the same job by hand; its test suite passes there, and the bash smoke tests are
disabled on Windows. File names are UTF-8 on every platform ([src/base/utf8_path.hpp](src/base/utf8_path.hpp)), and
the path jail refuses a backslash everywhere and, on Windows, drive-relative names, `:` streams and reserved device
names ([docs/SAFETY.md](docs/SAFETY.md)).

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
calls `lance_dataset_scan_core` instead of `lance_dataset_scan` ([src/scan](src/scan/README.md)).

Embedding in another CMake project: `add_subdirectory` with `NANOLANCE_BUILD_TESTS` off and `NANOLANCE_FETCH_DEPS` on (unless the parent already provides nanoarrow and zstd; without either, nanolance skips itself), then link `nanolance`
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

## Types

Every Arrow type either round-trips or is refused by `write_batch` with a message; nothing is written that
nanolance or Lance cannot read back.

| Arrow type | |
|---|---|
| `int8`..`int64`, `uint8`..`uint64`, `float16`, `float`, `double`, `bool` | round-trips |
| `utf8`, `large_utf8`, `binary`, `large_binary`, `fixed_size_binary(N)` | round-trips |
| `timestamp` (with or without an IANA time zone), `date32/64`, `time32/64`, `duration`, `decimal128/256` | round-trips |
| `struct` (any depth, null structs included), `list`, `large_list`, `map`, `fixed_size_list` | round-trips, with null and empty lists and null items at any level |
| `null` | round-trips (Lance's all-null page), at the top level and as a child of a list or struct: `list<null>`, `large_list<null>`, `list<list<null>>`, `struct<a: null, ...>` (at any depth, with null structs and null rows), `list<struct<a: null, b: utf8>>`, `struct<l: list<null>>` and `map<utf8, null>`, with null rows, empty lists and lists of nulls, whole, by row range and by take. The null-typed pages are Lance's constant pages with the repetition and definition levels of the layers above, as pylance 12 writes them (`bindings/python/tests/test_null_children_write.py`, `tests/file/test_null_children_write.cpp`). Pylance 12 refuses to write a struct with a null row and a null child, so those shapes are checked by the round trip alone |
| `lance.blob.v2` | external references written, with null rows (page layout as pylance's, `test_blob_kinds.py`); inline, packed, dedicated and external blobs read, in dataset and standalone files; legacy `lance-encoding:blob` columns read from 2.1 files |
| Arrow `dictionary` with an integer index over a string, binary or fixed-width type, at the top level | round-trips, stored as Lance stores one (low-cardinality strings are dictionary-encoded on disk anyway) |
| Arrow `dictionary` inside a `struct` or `list` | read with any integer index over string or binary values; written only with int32 indices (`writing it is not supported unless its indices are int32`). Other dictionary shapes are refused: cast to the value type |
| `list`, `large_list` or `map` under a `fixed_size_list` of structs | round-trips at format 2.2, with nulls at every level, whole, by row range and by take; pylance 12 reads it back (`test_fsl_struct_list_write.py`) |
| `fixed_size_list` of `fixed_size_list` of fixed-width items, at the top level | round-trips, with null rows, inner lists and leaves, whole, by take and by row range; written as pylance 12 writes it: mini-block under 256 bytes of leaves, FullZip from 256 bytes (`test_fsl_of_fsl_wide_layout_matches_pylance`). Pylance's FullZip pages are read too (`test_fsl_of_fsl_fullzip_read.py`); a pylance page with no nulls at all is refused by name, since pylance cannot read that page either. Under a struct or list: written refused (`a fixed_size_list of fixed_size_list under a struct or list is read but not written yet`) |
| `struct` marked `lance-encoding:packed` | read in 2.1 and 2.2 files when its children are fixed-width or variable-width (`utf8`, `large_utf8`, `binary`, `large_binary`), at the top level or under a list; a packed struct inside another struct or under a map, and a packed child that is null under a list, are refused by name; written refused (`a packed struct is read but not written yet`) |
| `timestamp` with a UTC-offset zone (`+05:30`) | refused: Lance supports IANA names only |
| `fixed_size_list` of a `list`, `large_list` or `map` | refused by name (`fixed_size_list of '+l' is not supported`): pylance 12 refuses the type too, and nanolance used to write a file neither reader could open |
| `fixed_size_list` with null elements inside valid rows, at the top level or under a list or struct | round-trips, with nulls at every level, whole, by take and by row range. At the top level the page layout is pylance's (mini-block with element validity under 256 bytes, FullZip from 256 bytes; `test_writer_tail.py` compares it with pylance's file); under a list the page layout can differ from pylance's (the rep/def encoding, and where pages are cut), and both readers still read it back equal |

Nulls are stored in every column kind. Files in formats 2.0 to 2.3 are read; nanolance writes 2.2.

## Things to know

- **The schema is fixed by the first batch** of a write session.
- **Compression:** structural encodings (bitpacking, constant pages, run-length, dictionary) are on by default
  and cost nothing to read; `compression = true` adds zstd for high-cardinality strings and byte-stream split
  + zstd for floats. Structural FSST also covers long strings: a utf8 column of values averaging 128 bytes or
  more is written as FullZip pages, each value compressed on its own with the column's FSST table (the layout
  pylance writes for them), unless `compression = true` asks for zstd. Per-column measurements: [AGENTS.md §3](AGENTS.md#3-enabling-the-compression-that-was-measured).
- **Small files of references:** model them as plain `uri` / `position` / `size` columns rather than the packed
  `lance.blob.v2` descriptor (about 3 against 41 bytes a row): [AGENTS.md §4](AGENTS.md#4-data-model-how-to-actually-get-small-files-important).
- **Memory while writing:** the writer holds rows until a commit; `max_pending_bytes` makes `write_batch` commit a
  fragment whenever the buffered data reaches the budget (peak about 3-4x the budget).
- **Threads:** reads, takes and writes use the machine's cores (`nanolance.set_threads(n)` /
  `nano_lance_set_threads(n)` / `NANOLANCE_THREADS`); files do not depend on the thread count.
- **nanolance-only features**, which pylance cannot read: the external-URI dictionary
  (`nano_lance_writer_set_blob_uri_dictionary`), and full-text indexes built with the multi-script settings
  (pylance refuses those by name rather than searching them wrongly).
- **S3 credentials** are resolved as the AWS tools do (environment, profiles, `credential_process`, ECS/EKS,
  IMDSv2); SSO and assume-role profiles are not: export their credentials first
  ([docs/s3_reader_notes.md](docs/s3_reader_notes.md)).

## Configuration

nanolance reads these environment variables; none is needed. An unset or empty variable takes the default. "Once"
means the value is read the first time the code needs it and kept for the process, so setting it later has no
effect. "Per call" means it is read each time the code path runs. Defaults are quoted from the code
(`src/`, `include/`).

| Variable | Default | Effect | Change it when | Read |
|---|---|---|---|---|
| `NANOLANCE_THREADS` | the CPUs in the process's affinity mask | Threads for reads and writes, the calling thread included; `1` starts no worker. Files do not depend on it. | Sharing a machine, or profiling one thread. | Once, when the thread count is first decided (again on `set_threads(0)`). |
| `NANOLANCE_INDEX_PAGE_CACHE_MB` | `64` | Budget for decoded BTREE index windows, least recently used first out. `0` keeps none. | A lookup over a large index keeps missing (`index_page_cache_misses`). | Once. |
| `NANOLANCE_DICT_CACHE_MB` | `64` | Budget for decoded dictionary blocks, least recently used first out. `0` decodes every block again. | A lookup over dictionary pages keeps decoding blocks (`dictionary_blocks_decoded`). | Once. |
| `NANOLANCE_TAKE_CACHE_MB` | `256` | Budget for decoded columns that `take` keeps. A column is cached only if its encoded pages are at most 64 MB, and its first copy is filled by a take of at least one row in 64 (a sparse take reads the chunks holding its rows); entries unused for 10 s are dropped when a new one would not fit. `0` turns the cache off. | Repeated takes (say, training epochs) decode again each time, or memory is tight. | Once. |
| `NANOLANCE_BUFFER_POOL_MB` | `128` | Budget for idle decoded output buffers reused across calls; buffers idle for 2 s are dropped. `0` turns the pool off. | Allocation dominates a workload, or memory is tight. | Once. |
| `NANOLANCE_LIST_WINDOW_KB` | `4096` | Size of the chunk windows a MiniBlock list page is decoded in; a window is what a decode holds at once, not the whole page. | Peak memory on very large list pages. | Once. |
| `NANOLANCE_MORSEL_KB` | `4096` | Smallest row range (in encoded bytes) that a parallel read is cut into. | Parallel reads of small amounts of data are slower than a single thread. | Once. |
| `NANOLANCE_FTS_EXHAUSTIVE` | unset | Exactly `1` turns off top-k pruning in full-text search, so every document is scored. | Checking a ranking against the exhaustive answer. | Once. |
| `NANOLANCE_NO_AVX2` | unset | Any value other than `0` uses the baseline (non-AVX2) dot-product kernel for vector search. | Ruling out the AVX2 kernel when debugging a vector result. | Once. |
| `NANOLANCE_COMMIT_ATTEMPTS` | `20` on a local path, `200` on an object store | Attempts at one commit before it gives up on conflicts, from `1` to `100000`. | Many writers commit to one dataset at once. | Per call. |
| `NANO_LANCE_BLOB_BASE_DIR` | unset (no limit) | `file://` blob reads must lie under this directory. A `..` component is refused either way. | Blob descriptors come from data you do not trust. | Per call. |
| `NANOLANCE_TMPDIR` | the system temporary directory, else `/tmp` | Where an S3 write spills to a temporary file once it passes its in-memory limit. | The system temporary directory is small. | Per temporary file. |
| `LANCE_CPU_THREADS` | unset | Compute threads for an HNSW vector query. Set, it replaces the default below. | Limiting vector search CPU use. | Per query. |
| `LANCE_IO_CORE_RESERVATION` | `2` | Cores kept back from HNSW query compute when `LANCE_CPU_THREADS` is unset. | Leaving more or fewer cores for I/O. | Per query. |
| `LANCE_LANGUAGE_MODEL_HOME` | `$XDG_DATA_HOME/lance/language_models` (when `XDG_DATA_HOME` is an absolute path), else `~/.local/share/lance/language_models`; macOS `~/Library/Application Support/lance/language_models`; Windows `%LOCALAPPDATA%\lance\language_models` | Where the jieba and lindera dictionaries are read from. nanolance never downloads them. | The models are installed elsewhere. | Per tokenizer setup. |
| `LINDERA_CONFIG_PATH` | unset (an empty config, with no dictionary) | Lindera config file, used for a model directory that has no `config.yml` of its own. | A lindera model directory without its own config. | Per model load. |

### Work counters

Tests and diagnostics read process-wide counters of the work nanolance did. Python returns them from
`nanolance._work_stats()` (a dict) and `nanolance._reset_work_stats()` zeroes them; C has `nano_lance_work_stats()`
(a `NanoLanceWorkStats`) and `nano_lance_reset_work_stats()`. The fields have the same names in both. They are not a
stable API. The seven below are the cache, dictionary and index counters; the rest (`data_bytes_read`, `data_reads`,
`largest_read`, `page_windows`, `read_morsels`, `fragment_reads`, and the write and buffer-pool counters) are listed
in [include/nanolance/work_stats.hpp](include/nanolance/work_stats.hpp).

| Counter | Counts |
|---|---|
| `index_page_cache_hits` | BTREE index windows served from the decoded-window cache (`NANOLANCE_INDEX_PAGE_CACHE_MB`). |
| `dictionary_blocks_decoded` | Dictionary blocks decompressed and parsed (not served from `NANOLANCE_DICT_CACHE_MB`). |
| `dictionary_cache_hits` | Dictionary blocks served from the decoded-block cache. |
| `index_page_cache_misses` | BTREE index windows read from the index file. |
| `take_cache_hits` | `take` columns served from a decoded copy (`NANOLANCE_TAKE_CACHE_MB`). |
| `dict_rows_expanded` | Rows a dictionary page copied its values out for. |
| `index_evaluations` | Predicate evaluations over index values, one bind each. |

## Testing

| What | Where |
|---|---|
| C++ unit tests, by layer | `tests/<layer>/`, `ctest -L layer:<layer>` |
| cross-layer and smoke tests | `tests/integration/`, `tests/*.sh` |
| Python, including every comparison with pylance | `bindings/python/tests` (`pytest`) |
| pylance's own test suite against nanolance | [docs/PYLANCE_COMPAT.md](docs/PYLANCE_COMPAT.md) |
| lance-c's tests against `liblance_c` | [docs/LANCE_C_COMPAT.md](docs/LANCE_C_COMPAT.md) |
| Lance's Rust encoding tests, read back by nanolance | [docs/RUST_SUITE.md](docs/RUST_SUITE.md) |
| datasets published on the Hugging Face Hub, read by both | [docs/REAL_DATASETS.md](docs/REAL_DATASETS.md) |
| fuzzing and sanitizers | `tests/fuzz/`, `.github/workflows/memory-safety.yml` |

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
