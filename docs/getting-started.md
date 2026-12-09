# Getting started

nanolance depends only on **nanoarrow + zstd** (fetched automatically via CMake `FetchContent` on
first configure) — no Rust `lance` core, no packet-parsing machinery.

## Standalone build

Requires CMake 3.22+, C++20, and network access for the first-time `FetchContent` fetch.

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build -L smoke --output-on-failure
```

!!! note "Cloning"
    Building the `pcapng2lance` example needs the `nanom` git submodule — clone with
    `git clone --recursive`, or run `git submodule update --init --recursive`. Building nanolance
    itself (library, tools, tests) needs no submodule.

Optional S3 external blobs:

```bash
cmake -S . -B build -DNANOLANCE_ENABLE_S3=ON
```

## Quick start (Python)

```python
import pyarrow as pa
import nanolance

table = pa.table({"id": [1, 2, 3], "name": ["alpha", "beta", "gamma"]})
nanolance.write_table(table, "out.lance", compression=True)
assert pa.table(nanolance.read_table("out.lance")).equals(table)

# Column projection, and a fragment-at-a-time stream for datasets bigger than memory:
nanolance.read_table("out.lance", columns=["name"])
for batch in pa.RecordBatchReader.from_stream(nanolance.open_stream("out.lance")):
    ...
```

Already have parquet? Convert it and compare, without writing any code:

```console
$ nanolance convert events.parquet events.lance --compress   # or: python -m nanolance convert ...
200,000 rows  events.parquet -> events.lance
  parquet :    2.0 MiB
  lance   :  530.3 KiB   (3.92x smaller)
```

It converts a batch at a time, so a file larger than memory is fine, and `nanolance inspect
events.lance` prints rows, size and schema.

Install for development: `pip install -e "bindings/python[test]"` then `pytest` in that directory. No
hard `pyarrow` runtime dependency (uses the Arrow PyCapsule interface); does not shadow `import lance`
(the official `pylance` SDK).

## Quick start (C write API)

```c
#include "nanolance/nano_lance_writer.h"
#include <nanoarrow/nanoarrow.h>

NanoLanceWriter w = {0};
NanoLanceWriteOptions options = {0};                 // zeroed == the defaults
options.compression_level = 3;
options.compression = true;                          // Lance-compatible compression (off by default)
nano_lance_writer_open(&w, "out.lance", &options);
nano_lance_write_batch(&w, &arrow_array, &arrow_schema);  // repeatable; schema locks after batch #1
nano_lance_writer_commit(&w, /*is_append=*/false);   // false = create, true = append a fragment
nano_lance_writer_close(&w);
// On any non-zero return: nano_lance_writer_last_error(&w).
```

Read back with `nano_lance::lance_table_read_dataset(...)` (C++, [`lance_table_reader.hpp`](https://github.com/yoavbendor/nanolance/blob/main/include/nanolance/lance_table_reader.hpp))
or `nano_lance_table_read_dataset` / `nano_lance_table_read_dataset_ex` (C ABI,
[`nano_lance_reader.h`](https://github.com/yoavbendor/nanolance/blob/main/include/nanolance/nano_lance_reader.h)) — the
`_ex` variant takes an explicit `trusted_input` flag (see [Memory safety](SAFETY.md)).

## Quick start (C++)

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

`make_people` and `int64_column` are short nanoarrow helpers shown in the [user guide](USING.md); every
other task (append, delete, merge-insert, indexes, search, versions) is in [Recipes](RECIPES.md).

## Gotchas & lifecycle

- **Schema locks after the first `write_batch`** — every batch in a session shares it.
- **Call all `set_*` options before the first `write_batch`** (compression, nullability, URI
  dictionary).
- **`bool` columns are written bit-packed**, one bit a value, as Lance writes them; nulls are stored too.
- **Structural encodings are on by default; zstd is not.** `compression = true` adds zstd for
  high-cardinality strings and byte-stream split + zstd for floats.
- **To get small files, model external refs as plain `uri`/`position`/`size` columns**, not the packed
  `lance.blob.v2` descriptor (~41 B/row vs ~3.4 B/row).
- **The reader is hardened against untrusted files** — see [Memory safety](SAFETY.md) for the threat
  model and reviewer checklist.

## Library layout

- **nanolance** (namespace `nano_lance`, include prefix `nanolance/`): the Lance writer/reader. CMake
  targets: `nanolance_proto`, `nanolance_reader`, `nanolance` (writing); link `nanolance_reader` alone
  if you only fetch external blobs.
- **CLI:** one `nanolance` binary with subcommands: `import` (Arrow IPC stream → Lance dataset),
  `info` (fragments, rows, file sizes), `cat` (dataset → CSV/NDJSON, for validation) and `stitch`.
  `nanolance --help` lists them. The original names (`arrowipc2lance`, `nlance_info`,
  `nlance2table`, `nlance_stitch`) are still built and behave identically.

More: the [user guide](USING.md) (API lifecycle, ownership, the measured per-column compression table,
the data model for small files, interop checks), [Recipes](RECIPES.md) and [Gotchas](GOTCHAS.md).
