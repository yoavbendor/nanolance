// SPDX-License-Identifier: Apache-2.0
// The C++ recipes shown in docs/RECIPES.md and the README, compiled and run by ctest
// (nano_lance_recipes). Each block lives between `// [snippet:NAME]` and `// [/snippet:NAME]`;
// tools/check_snippets.py fails CI when a docs block differs from its region here.
//
// Every recipe writes its own small dataset under the directory given as argv[1] and checks what it
// read back, so a recipe that stops working fails the test, not just the docs.

#include <nanoarrow/nanoarrow.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <vector>

// [snippet:includes]
#include "nanolance/dataset.hpp"             // dataset_info, dataset_restore, versions
#include "nanolance/dataset_ops.hpp"         // delete, update, merge insert, add columns, compact
#include "nanolance/fts_search.hpp"          // full-text index and search
#include "nanolance/lance_table_reader.hpp"  // scan, take, take_rows
#include "nanolance/nano_lance_reader.h"     // nano_lance_fetch_external_blob
#include "nanolance/scalar_index.hpp"        // BTREE / BITMAP / ... indexes
#include "nanolance/vector_search.hpp"       // nearest, vector indexes
#include "nanolance/writer.hpp"              // nano_lance::Writer
// [/snippet:includes]

namespace fs = std::filesystem;

static int failures = 0;
#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
            ++failures;                                                          \
        }                                                                        \
    } while (0)

// [snippet:build_batch]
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
// [/snippet:build_batch]

// [snippet:read_column]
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
// [/snippet:read_column]

static std::vector<std::int64_t> scan_ids(const fs::path& path, const std::string* filter = nullptr,
                                          std::uint64_t version = 0) {
    const std::vector<std::string> columns = {"id"};
    nano_lance::LanceScanRequest request;
    request.columns = &columns;
    request.filter = filter;
    request.has_version = version != 0;
    request.version = version;
    ArrowSchema schema{};
    std::vector<ArrowArray> batches;
    std::string error;
    if (!nano_lance::lance_dataset_scan(path, request, schema, batches, error)) {
        std::fprintf(stderr, "scan: %s\n", error.c_str());
        return {};
    }
    return int64_column(schema, batches, "id");
}

static bool write_people(const fs::path& path, std::int64_t first, std::int64_t count, bool append) {
    ArrowArray batch{};
    ArrowSchema schema{};
    bool ok = make_people(first, count, &batch, &schema);
    nano_lance::Writer writer;
    ok = ok && writer.open(path, {.append = append}) && writer.write_batch(&batch, &schema) && writer.commit();
    if (batch.release) batch.release(&batch);
    if (schema.release) schema.release(&schema);
    return ok;
}

static void recipe_write(const fs::path& dir) {
    const fs::path path = dir / "people.lance";
    // [snippet:write]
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
    // [/snippet:write]
    CHECK(ok);
    CHECK(scan_ids(path).size() == 1000);
}

static void recipe_append(const fs::path& dir) {
    const fs::path path = dir / "append.lance";
    CHECK(write_people(path, 0, 100, false));
    ArrowArray batch{};
    ArrowSchema schema{};
    CHECK(make_people(100, 50, &batch, &schema));
    // [snippet:append]
    nano_lance::Writer writer;
    bool ok = writer.open(path, {.append = true}) && writer.write_batch(&batch, &schema) && writer.commit();

    std::uint64_t latest = 0;
    std::string error;
    ok = ok && nano_lance::dataset_latest_version(path, latest, error);  // 2: create was version 1
    // [/snippet:append]
    batch.release(&batch);
    schema.release(&schema);
    CHECK(ok);
    CHECK(latest == 2);
    CHECK(scan_ids(path).size() == 150);
}

static void recipe_scan(const fs::path& dir) {
    const fs::path path = dir / "scan.lance";
    CHECK(write_people(path, 0, 500, false));
    // [snippet:scan]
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
    // [/snippet:scan]
    std::sort(ids.begin(), ids.end());
    CHECK(schema_order);
    CHECK(ids.size() == 11);
    CHECK(!ids.empty() && ids.front() == 7);
}

static void recipe_time_travel(const fs::path& dir) {
    const fs::path path = dir / "versions.lance";
    CHECK(write_people(path, 0, 10, false));  // version 1
    CHECK(write_people(path, 10, 5, true));   // version 2
    // [snippet:time_travel]
    nano_lance::LanceScanRequest request;
    request.has_version = true;  // without it, the latest version is read
    request.version = 1;
    ArrowSchema schema{};
    std::vector<ArrowArray> batches;
    std::string error;
    bool ok = nano_lance::lance_dataset_scan(path, request, schema, batches, error);

    nano_lance::DatasetInfo info;  // metadata only: fragments, row counts, no data read
    ok = ok && nano_lance::dataset_info(path, /*has_version=*/true, /*version=*/1, info, error);
    // [/snippet:time_travel]
    std::uint64_t rows = 0;
    for (auto& b : batches) {
        rows += std::uint64_t(b.length);
        b.release(&b);
    }
    if (schema.release) schema.release(&schema);
    CHECK(ok);
    CHECK(rows == 10);
    CHECK(info.num_rows() == 10);
}

static void recipe_delete_update(const fs::path& dir) {
    const fs::path path = dir / "mutate.lance";
    CHECK(write_people(path, 0, 100, false));
    // [snippet:delete_update]
    std::uint64_t deleted = 0, updated = 0, version = 0;
    std::string error;
    // Each call commits a new version; matching no rows is not an error (deleted == 0).
    bool ok = nano_lance::dataset_delete(path, "id % 10 = 0", deleted, version, error);

    const std::string where = "id < 5";
    ok = ok && nano_lance::dataset_update(path, &where, {{"name", "'anonymous'"}}, updated, version, error);
    // [/snippet:delete_update]
    CHECK(ok);
    CHECK(deleted == 10);
    CHECK(updated == 4);
    CHECK(version == 3);
    CHECK(scan_ids(path).size() == 90);
    const std::string anon = "name = 'anonymous'";
    CHECK(scan_ids(path, &anon).size() == 4);
    // A delete that matches nothing succeeds with deleted == 0 (include/nanolance/dataset_ops.hpp).
    std::uint64_t before = 0, after = 0;
    CHECK(nano_lance::dataset_latest_version(path, before, error));
    CHECK(nano_lance::dataset_delete(path, "id > 1000000", deleted, version, error));
    CHECK(deleted == 0);
    CHECK(nano_lance::dataset_latest_version(path, after, error));
    CHECK(after == before + 1);  // and still commits a version, as Lance does
}

static void recipe_upsert(const fs::path& dir) {
    const fs::path path = dir / "upsert.lance";
    CHECK(write_people(path, 0, 100, false));
    ArrowArray batch{};
    ArrowSchema schema{};
    CHECK(make_people(90, 20, &batch, &schema));  // 90..99 exist, 100..109 are new
    // [snippet:upsert]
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
    // [/snippet:upsert]
    schema.release(&schema);
    CHECK(ok);
    CHECK(stats.inserted == 10);
    CHECK(stats.updated == 10);
    CHECK(scan_ids(path).size() == 110);
}

static void recipe_add_column(const fs::path& dir) {
    const fs::path path = dir / "computed.lance";
    CHECK(write_people(path, 0, 20, false));
    // [snippet:add_column]
    std::uint64_t version = 0;
    std::string error;
    // One new column per (name, SQL expression) pair, computed from the existing columns.
    bool ok = nano_lance::dataset_add_columns_sql(path, {{"id_times_two", "id * 2"}}, version, error);
    // [/snippet:add_column]
    CHECK(ok);
    const std::string f = "id_times_two = 14";
    const auto ids = scan_ids(path, &f);
    CHECK(ids.size() == 1 && ids[0] == 7);
}

static void recipe_compact_restore(const fs::path& dir) {
    const fs::path path = dir / "compact.lance";
    CHECK(write_people(path, 0, 10, false));
    for (int i = 1; i < 8; ++i) CHECK(write_people(path, i * 10, 10, true));  // 8 small fragments
    std::uint64_t deleted = 0, version = 0;
    std::string error;
    CHECK(nano_lance::dataset_delete(path, "id < 5", deleted, version, error));  // version 9
    // [snippet:compact]
    nano_lance::CompactionOptions options;
    options.materialize_deletions = true;
    options.materialize_deletions_threshold = 0.0;  // rewrite any fragment with a deleted row
    nano_lance::CompactionMetrics metrics;
    bool ok = nano_lance::dataset_compact_files(path, options, metrics, version, error);
    // Old versions stay readable until they are cleaned up.
    // [/snippet:compact]
    CHECK(ok);
    nano_lance::DatasetInfo info;
    CHECK(nano_lance::dataset_info(path, false, 0, info, error));
    CHECK(info.fragments.size() == 1);
    CHECK(info.num_rows() == 75);
    // [snippet:restore]
    // Make version 1 the latest again. History is kept: the restore is a new version.
    std::uint64_t restored = 0;
    ok = nano_lance::dataset_restore(path, /*version=*/1, restored, error);
    // [/snippet:restore]
    CHECK(ok);
    CHECK(restored == version + 1);
    CHECK(scan_ids(path).size() == 10);
    CHECK(scan_ids(path, nullptr, version).size() == 75);
}

static bool write_vectors(const fs::path& path, int n, int dim, std::vector<float>& values) {
    ArrowSchema schema;
    ArrowSchemaInit(&schema);
    bool ok = ArrowSchemaSetTypeStruct(&schema, 2) == NANOARROW_OK &&
              ArrowSchemaSetType(schema.children[0], NANOARROW_TYPE_INT64) == NANOARROW_OK &&
              ArrowSchemaSetName(schema.children[0], "id") == NANOARROW_OK &&
              ArrowSchemaSetTypeFixedSize(schema.children[1], NANOARROW_TYPE_FIXED_SIZE_LIST, dim) == NANOARROW_OK &&
              ArrowSchemaSetType(schema.children[1]->children[0], NANOARROW_TYPE_FLOAT) == NANOARROW_OK &&
              ArrowSchemaSetName(schema.children[1], "emb") == NANOARROW_OK;
    ArrowArray batch{};
    ok = ok && ArrowArrayInitFromSchema(&batch, &schema, nullptr) == NANOARROW_OK &&
         ArrowArrayStartAppending(&batch) == NANOARROW_OK;
    std::uint32_t state = 12345;
    for (int i = 0; ok && i < n; ++i) {
        ok = ArrowArrayAppendInt(batch.children[0], 1000 + i) == NANOARROW_OK;
        for (int d = 0; ok && d < dim; ++d) {
            state = state * 1664525u + 1013904223u;
            values.push_back(float(state >> 8) / float(1u << 24));
            ok = ArrowArrayAppendDouble(batch.children[1]->children[0], values.back()) == NANOARROW_OK;
        }
        ok = ok && ArrowArrayFinishElement(batch.children[1]) == NANOARROW_OK &&
             ArrowArrayFinishElement(&batch) == NANOARROW_OK;
    }
    ok = ok && ArrowArrayFinishBuildingDefault(&batch, nullptr) == NANOARROW_OK;
    nano_lance::Writer writer;
    ok = ok && writer.open(path) && writer.write_batch(&batch, &schema) && writer.commit();
    if (batch.release) batch.release(&batch);
    schema.release(&schema);
    return ok;
}

// [snippet:ids_from_addresses]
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
// [/snippet:ids_from_addresses]

static void recipe_vectors(const fs::path& dir) {
    const fs::path path = dir / "vectors.lance";
    constexpr int dim = 16, n = 2000;
    std::vector<float> values;
    CHECK(write_vectors(path, n, dim, values));
    const std::vector<float> query(values.begin() + 37 * dim, values.begin() + 38 * dim);  // row 37
    // [snippet:nearest]
    nano_lance::NearestQuery q;
    q.column = "emb";  // a fixed-size list of float32
    q.key = query;     // std::vector<float>, the column's dimension
    q.k = 5;
    q.use_index = false;  // exact (flat) search; true uses a vector index when there is one
    nano_lance::NearestResult result;  // row_ids (row addresses), distances, nearest first
    std::string error;
    bool ok = nano_lance::dataset_nearest(path, q, result, error);
    const auto id_of = ids_at(path, result.row_ids, "id");  // addresses -> the id column
    // [/snippet:nearest]
    CHECK(ok);
    CHECK(!result.row_ids.empty() && id_of.at(result.row_ids[0]) == 1037);
    // [snippet:vector_index]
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
    // [/snippet:vector_index]
    CHECK(ok);
    CHECK(!result.row_ids.empty() && ids_at(path, result.row_ids, "id").at(result.row_ids[0]) == 1037);
}

static void recipe_scalar_index(const fs::path& dir) {
    const fs::path path = dir / "indexed.lance";
    CHECK(write_people(path, 0, 5000, false));
    // [snippet:scalar_index]
    std::uint64_t version = 0;
    std::string error;
    bool ok = nano_lance::dataset_create_scalar_index(path, "id", nano_lance::ScalarIndexType::BTree, {}, version,
                                                      error);
    // Nothing else changes: a scan whose filter the index can answer uses it.
    const std::string filter = "id = 4242";
    // [/snippet:scalar_index]
    CHECK(ok);
    const auto ids = scan_ids(path, &filter);
    CHECK(ids.size() == 1 && ids[0] == 4242);
    std::vector<nano_lance::IndexInfo> indices;
    CHECK(nano_lance::dataset_list_indices(path, false, 0, indices, error));
    CHECK(indices.size() == 1);
}

static void recipe_full_text(const fs::path& dir) {
    const fs::path path = dir / "text.lance";
    CHECK(write_people(path, 0, 300, false));
    // [snippet:full_text]
    std::uint64_t version = 0;
    std::string error;
    bool ok = nano_lance::dataset_create_inverted_index(path, "name", {}, version, error);

    nano_lance::FtsSearchRequest request;  // the query is Lance's JSON form
    ok = ok && nano_lance::parse_fts_query(R"({"match": {"column": "name", "terms": "user-42"}})", request.query,
                                           error);
    nano_lance::FtsSearchResult result;  // row_ids (addresses) and scores, best first
    ok = ok && nano_lance::dataset_full_text_search(path, request, result, error);
    // [/snippet:full_text]
    CHECK(ok);
    bool has_42 = false;
    for (const auto& [addr, id] : ids_at(path, result.row_ids, "id")) has_42 = has_42 || id == 42;
    CHECK(has_42);
}

static void recipe_external(const fs::path& dir) {
    const fs::path payloads = fs::absolute(dir / "payloads.bin");
    {
        std::ofstream out(payloads, std::ios::binary);
        out << "first-payload" << "second-payload-longer";
    }
    const std::string uri = "file://" + payloads.string();  // external URIs are absolute file:// URIs
    const std::uint64_t position = 13, size = 21;
    // [snippet:external]
    // Store where each payload lives (uri, position, size) as plain columns; the bytes stay in
    // their file. Read one back through the reader, which checks the path and the bounds:
    std::vector<std::uint8_t> bytes(size);
    std::size_t got = 0;
    char err[256];
    const int rc = nano_lance_fetch_external_blob(uri.c_str(), position, size, bytes.data(), bytes.size(), &got,
                                                  err, sizeof err);
    bool ok = rc == NANO_LANCE_READER_OK && got == size;
    // [/snippet:external]
    CHECK(ok);
    CHECK(std::string(bytes.begin(), bytes.end()) == "second-payload-longer");
}

static void recipe_untrusted(const fs::path& dir) {
    const fs::path path = dir / "people.lance";
    // [snippet:untrusted]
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
    // [/snippet:untrusted]
    CHECK(rows == 1000);
    CHECK(!nano_lance::lance_table_read_dataset(dir / "missing.lance", schema, batches, error));
}

int main(int argc, char** argv) {
    const fs::path dir = argc > 1 ? fs::path(argv[1]) : fs::temp_directory_path() / "nanolance_recipes";
    fs::remove_all(dir);
    fs::create_directories(dir);
    recipe_write(dir);
    recipe_append(dir);
    recipe_scan(dir);
    recipe_time_travel(dir);
    recipe_delete_update(dir);
    recipe_upsert(dir);
    recipe_add_column(dir);
    recipe_compact_restore(dir);
    recipe_vectors(dir);
    recipe_scalar_index(dir);
    recipe_full_text(dir);
    recipe_external(dir);
    recipe_untrusted(dir);
    if (failures == 0) std::printf("recipes: all OK\n");
    return failures == 0 ? 0 : 1;
}
