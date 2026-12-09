# Recipes

One task per section, in C++. Every block is a region of
[`tests/recipes.cpp`](https://github.com/yoavbendor/nanolance/blob/main/tests/recipes.cpp), which ctest
builds and runs (`nano_lance_recipes`), so the code here compiles and works. The basics (building a
batch, ownership, what a read returns) are in [USING.md](USING.md). The Python equivalents are pylance's
API: see [PYLANCE_COMPAT.md](PYLANCE_COMPAT.md). Whole tasks, with their data and checks, are the
[self-checking examples](https://github.com/yoavbendor/nanolance/tree/main/examples#tasks-tasks).

The headers, all in namespace `nano_lance`:

<!-- snippet: tests/recipes.cpp#includes -->
```cpp
#include "nanolance/dataset.hpp"             // dataset_info, dataset_restore, versions
#include "nanolance/dataset_ops.hpp"         // delete, update, merge insert, add columns, compact
#include "nanolance/fts_search.hpp"          // full-text index and search
#include "nanolance/lance_table_reader.hpp"  // scan, take, take_rows
#include "nanolance/nano_lance_reader.h"     // nano_lance_fetch_external_blob
#include "nanolance/scalar_index.hpp"        // BTREE / BITMAP / ... indexes
#include "nanolance/vector_search.hpp"       // nearest, vector indexes
#include "nanolance/writer.hpp"              // nano_lance::Writer
```

Every call below returns `bool` and fills `error` on failure; each commit returns the new version
number in its `version` argument.

## Write a dataset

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

## Append, and find the latest version

<!-- snippet: tests/recipes.cpp#append -->
```cpp
nano_lance::Writer writer;
bool ok = writer.open(path, {.append = true}) && writer.write_batch(&batch, &schema) && writer.commit();

std::uint64_t latest = 0;
std::string error;
ok = ok && nano_lance::dataset_latest_version(path, latest, error);  // 2: create was version 1
```

## Read one column out of the result

A read fills one `ArrowSchema` and a vector of struct batches. The columns come in the dataset's
schema order, not the order you asked for, so find one by name. The recipes below use this helper
(for a string column, read it with `ArrowArrayViewGetStringUnsafe` instead):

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

## Read some columns with a filter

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

## Read an older version (time travel)

<!-- snippet: tests/recipes.cpp#time_travel -->
```cpp
nano_lance::LanceScanRequest request;
request.has_version = true;  // without it, the latest version is read
request.version = 1;
ArrowSchema schema{};
std::vector<ArrowArray> batches;
std::string error;
bool ok = nano_lance::lance_dataset_scan(path, request, schema, batches, error);

nano_lance::DatasetInfo info;  // metadata only: fragments, row counts, no data read
ok = ok && nano_lance::dataset_info(path, /*has_version=*/true, /*version=*/1, info, error);
```

## Delete and update rows

The predicate and the values are SQL ([`expr.hpp`](https://github.com/yoavbendor/nanolance/blob/main/include/nanolance/expr.hpp)); a string value is quoted inside the SQL.

<!-- snippet: tests/recipes.cpp#delete_update -->
```cpp
std::uint64_t deleted = 0, updated = 0, version = 0;
std::string error;
// Each call commits a new version; matching no rows is not an error (deleted == 0).
bool ok = nano_lance::dataset_delete(path, "id % 10 = 0", deleted, version, error);

const std::string where = "id < 5";
ok = ok && nano_lance::dataset_update(path, &where, {{"name", "'anonymous'"}}, updated, version, error);
```

## Upsert by key (merge insert)

<!-- snippet: tests/recipes.cpp#upsert -->
```cpp
// merge insert reads an ArrowArrayStream and releases it. Wrap one batch in a stream: the
// stream takes the batch (moved) and its own copy of the schema.
ArrowSchema stream_schema;
ArrowArrayStream stream;
if (ArrowSchemaDeepCopy(&schema, &stream_schema) != NANOARROW_OK) return;
if (ArrowBasicArrayStreamInit(&stream, &stream_schema, 1) != NANOARROW_OK) return;
ArrowBasicArrayStreamSetArray(&stream, 0, &batch);

nano_lance::MergeInsertSpec spec;
spec.on = {"id"};  // the key columns
spec.when_matched = nano_lance::MergeInsertSpec::WhenMatched::UpdateAll;
spec.when_not_matched_insert_all = true;
nano_lance::MergeInsertStats stats;  // inserted, updated, deleted
std::uint64_t version = 0;
std::string error;
bool ok = nano_lance::dataset_merge_insert(path, spec, stream, stats, version, error);
```

## Add a computed column

<!-- snippet: tests/recipes.cpp#add_column -->
```cpp
std::uint64_t version = 0;
std::string error;
// One new column per (name, SQL expression) pair, computed from the existing columns.
bool ok = nano_lance::dataset_add_columns_sql(path, {{"id_times_two", "id * 2"}}, version, error);
```

## Compact small fragments and drop deleted rows

<!-- snippet: tests/recipes.cpp#compact -->
```cpp
nano_lance::CompactionOptions options;
options.materialize_deletions = true;
options.materialize_deletions_threshold = 0.0;  // rewrite any fragment with a deleted row
nano_lance::CompactionMetrics metrics;
bool ok = nano_lance::dataset_compact_files(path, options, metrics, version, error);
// Old versions stay readable until they are cleaned up.
```

## Roll back to an earlier version

<!-- snippet: tests/recipes.cpp#restore -->
```cpp
// Make version 1 the latest again. History is kept: the restore is a new version.
std::uint64_t restored = 0;
ok = nano_lance::dataset_restore(path, /*version=*/1, restored, error);
```

## Index a column for lookups

<!-- snippet: tests/recipes.cpp#scalar_index -->
```cpp
std::uint64_t version = 0;
std::string error;
bool ok = nano_lance::dataset_create_scalar_index(path, "id", nano_lance::ScalarIndexType::BTree, {}, version,
                                                  error);
// Nothing else changes: a scan whose filter the index can answer uses it.
const std::string filter = "id = 4242";
```

Other kinds: `ScalarIndexType::Bitmap`, `LabelList`, `ZoneMap`, `BloomFilter`, `NGram`
([`scalar_index.hpp`](https://github.com/yoavbendor/nanolance/blob/main/include/nanolance/scalar_index.hpp)).
`dataset_list_indices` lists what a dataset has.

## Search results back to your rows

Nearest-neighbour and full-text searches return **row addresses** (`fragment << 32 | offset`), not
your key column. Take those rows to read any column:

<!-- snippet: tests/recipes.cpp#ids_from_addresses -->
```cpp
// Searches (nearest, full text) return row *addresses* (fragment << 32 | offset), not your key.
// To get columns back, take those rows: lance_dataset_take_rows wants them in ascending order
// and returns them in that order.
std::map<std::uint64_t, std::int64_t> ids_at(const std::filesystem::path& path, std::vector<std::uint64_t> addresses,
                                             const std::string& id_column) {
    std::sort(addresses.begin(), addresses.end());
    const std::vector<std::string> columns = {id_column};
    nano_lance::LanceScanRequest request;
    request.columns = &columns;
    ArrowSchema schema{};
    std::vector<ArrowArray> batches;
    std::string error;
    std::map<std::uint64_t, std::int64_t> id_of;
    if (!nano_lance::lance_dataset_take_rows(path, request, addresses, schema, batches, error)) return id_of;
    const std::vector<std::int64_t> ids = int64_column(schema, batches, "id");
    for (std::size_t i = 0; i < ids.size() && i < addresses.size(); ++i) id_of[addresses[i]] = ids[i];
    return id_of;
}
```

## Nearest neighbours (exact)

<!-- snippet: tests/recipes.cpp#nearest -->
```cpp
nano_lance::NearestQuery q;
q.column = "emb";  // a fixed-size list of float32
q.key = query;     // std::vector<float>, the column's dimension
q.k = 5;
q.use_index = false;  // exact (flat) search; true uses a vector index when there is one
nano_lance::NearestResult result;  // row_ids (row addresses), distances, nearest first
std::string error;
bool ok = nano_lance::dataset_nearest(path, q, result, error);
const auto id_of = ids_at(path, result.row_ids, "id");  // addresses -> the id column
```

## Vector index and approximate search

<!-- snippet: tests/recipes.cpp#vector_index -->
```cpp
nano_lance::VectorIndexOptions options;
options.type = "IVF_PQ";  // or "IVF_FLAT", "IVF_SQ", ...
options.metric = nano_lance::VectorMetric::L2;
options.num_partitions = 16;
options.num_sub_vectors = 4;  // required for IVF_PQ; must divide the dimension (16)
std::uint64_t version = 0;
ok = nano_lance::dataset_create_vector_index(path, "emb", options, version, error);

q.use_index = true;
q.minimum_nprobes = 8;  // partitions to search
q.refine_factor = 10;   // re-rank 10 * k candidates with exact distances
ok = ok && nano_lance::dataset_nearest(path, q, result, error);
```

More on index types and their options: [VECTOR_INDEX.md](VECTOR_INDEX.md).

## Full-text search

<!-- snippet: tests/recipes.cpp#full_text -->
```cpp
std::uint64_t version = 0;
std::string error;
bool ok = nano_lance::dataset_create_inverted_index(path, "name", {}, version, error);

nano_lance::FtsSearchRequest request;  // the query is Lance's JSON form
ok = ok && nano_lance::parse_fts_query(R"({"match": {"column": "name", "terms": "user-42"}})", request.query,
                                       error);
nano_lance::FtsSearchResult result;  // row_ids (addresses) and scores, best first
ok = ok && nano_lance::dataset_full_text_search(path, request, result, error);
```

The analyzer lowercases, stems and drops stop words by default, and the query goes through the same
analyzer; phrase, fuzzy and boolean queries: [FTS_INDEX.md](FTS_INDEX.md).

## External payloads: reference bytes, fetch them back

Rows hold `uri` (string), `position` and `size` (uint64) as plain columns, written like any other
columns ([USING.md, data model](USING.md#data-model-small-files-of-references)). Fetch one payload
through the reader, not with your own file read: it checks the path and the bounds. The whole
task, writing the payload file and the reference table, a filtered read of the references and the
fetch, is [examples/tasks/external_payloads.cpp](https://github.com/yoavbendor/nanolance/blob/main/examples/tasks/external_payloads.cpp).

<!-- snippet: tests/recipes.cpp#external -->
```cpp
// Store where each payload lives (uri, position, size) as plain columns; the bytes stay in
// their file. Read one back through the reader, which checks the path and the bounds:
std::vector<std::uint8_t> bytes(size);
std::size_t got = 0;
char err[256];
const int rc = nano_lance_fetch_external_blob(uri.c_str(), position, size, bytes.data(), bytes.size(), &got,
                                              err, sizeof err);
bool ok = rc == NANO_LANCE_READER_OK && got == size;
```

## Read a file you did not write

<!-- snippet: tests/recipes.cpp#untrusted -->
```cpp
// The default reads are the hardened path (trusted_input = false): every size read from disk
// is checked. Decoding every page is what finds damage; row counts from metadata
// (lance_table_count_rows, dataset_info) do not read pages.
ArrowSchema schema{};
std::vector<ArrowArray> batches;
std::string error;
std::uint64_t rows = 0;
if (nano_lance::lance_table_read_dataset(path, schema, batches, error)) {
    for (auto& b : batches) {
        rows += std::uint64_t(b.length);
        b.release(&b);
    }
    schema.release(&schema);
} else {
    std::fprintf(stderr, "damaged or unreadable: %s\n", error.c_str());
}
```

What the hardened reader checks: [SAFETY.md](SAFETY.md).
