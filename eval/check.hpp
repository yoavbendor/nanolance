// SPDX-License-Identifier: Apache-2.0
// Helpers for the AI first-try benchmark checkers (eval/README.md). Not for solutions: a solution
// sees only the task prompt and the repository, never this file.
#pragma once

#include <nanoarrow/nanoarrow.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <vector>

#include "nanolance/lance_table_reader.hpp"
#include "nanolance/writer.hpp"

namespace evalchk {

inline int failures = 0;

#define CHECK(cond)                                                                          \
    do {                                                                                     \
        if (!(cond)) {                                                                       \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                      \
            ++::evalchk::failures;                                                           \
        }                                                                                    \
    } while (0)

#define CHECK_EQ(a, b)                                                                       \
    do {                                                                                     \
        const auto& _va = (a);                                                               \
        const auto& _vb = (b);                                                               \
        if (!(_va == _vb)) {                                                                 \
            std::printf("FAIL %s:%d: %s == %s\n", __FILE__, __LINE__, #a, #b);               \
            ++::evalchk::failures;                                                           \
        }                                                                                    \
    } while (0)

inline int finish() {
    std::printf(failures ? "FAILED: %d check(s)\n" : "OK\n", failures);
    return failures ? 1 : 0;
}

/// A fresh empty directory under the system temp dir; `name` must be a plain file name.
inline std::filesystem::path temp_dir(const std::string& name) {
    std::random_device rd;
    auto dir = std::filesystem::temp_directory_path() / ("nl_eval_" + name + "_" + std::to_string(rd()));
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    return dir;
}

inline std::uintmax_t dir_bytes(const std::filesystem::path& dir) {
    std::uintmax_t total = 0;
    for (const auto& e : std::filesystem::recursive_directory_iterator(dir))
        if (e.is_regular_file()) total += e.file_size();
    return total;
}

// ---- building Arrow batches (a struct array whose children are the columns) -------------------

struct Column {
    std::string name;
    ArrowType type;            // INT64, UINT64, DOUBLE, STRING, or FIXED_SIZE_LIST (of float)
    int list_size = 0;         // FIXED_SIZE_LIST only
    std::vector<std::int64_t> i64;
    std::vector<std::uint64_t> u64;
    std::vector<double> f64;
    std::vector<std::string> str;
    std::vector<float> floats;  // FIXED_SIZE_LIST: rows * list_size values
};

inline std::size_t rows_of(const Column& c) {
    switch (c.type) {
        case NANOARROW_TYPE_INT64: return c.i64.size();
        case NANOARROW_TYPE_UINT64: return c.u64.size();
        case NANOARROW_TYPE_DOUBLE: return c.f64.size();
        case NANOARROW_TYPE_STRING: return c.str.size();
        default: return c.list_size ? c.floats.size() / std::size_t(c.list_size) : 0;
    }
}

inline void must(int rc, const char* what) {
    if (rc != NANOARROW_OK) {
        std::printf("FAIL checker setup: %s\n", what);
        std::exit(2);
    }
}

inline void column_schema(ArrowSchema* s, const Column& c) {
    if (c.type == NANOARROW_TYPE_FIXED_SIZE_LIST) {
        must(ArrowSchemaSetTypeFixedSize(s, NANOARROW_TYPE_FIXED_SIZE_LIST, c.list_size), "fsl");
        must(ArrowSchemaSetType(s->children[0], NANOARROW_TYPE_FLOAT), "fsl child");
        must(ArrowSchemaSetName(s->children[0], "item"), "fsl child name");
    } else {
        must(ArrowSchemaSetType(s, c.type), "type");
    }
    must(ArrowSchemaSetName(s, c.name.c_str()), "name");
    s->flags &= ~ARROW_FLAG_NULLABLE;
}

inline void append_value(ArrowArray* a, const Column& c, std::size_t r) {
    switch (c.type) {
        case NANOARROW_TYPE_INT64: must(ArrowArrayAppendInt(a, c.i64[r]), "int"); break;
        case NANOARROW_TYPE_UINT64: must(ArrowArrayAppendUInt(a, c.u64[r]), "uint"); break;
        case NANOARROW_TYPE_DOUBLE: must(ArrowArrayAppendDouble(a, c.f64[r]), "double"); break;
        case NANOARROW_TYPE_STRING: {
            ArrowStringView v{c.str[r].data(), static_cast<int64_t>(c.str[r].size())};
            must(ArrowArrayAppendString(a, v), "string");
            break;
        }
        default:
            for (int k = 0; k < c.list_size; ++k)
                must(ArrowArrayAppendDouble(a->children[0], c.floats[r * std::size_t(c.list_size) + std::size_t(k)]), "f");
            must(ArrowArrayFinishElement(a), "fsl row");
    }
}

/// One batch (struct array) of `cols`, as nanolance's writer takes it.
inline void make_batch(const std::vector<Column>& cols, ArrowArray* array, ArrowSchema* schema) {
    ArrowSchemaInit(schema);
    must(ArrowSchemaSetTypeStruct(schema, static_cast<int64_t>(cols.size())), "struct");
    for (std::size_t i = 0; i < cols.size(); ++i) column_schema(schema->children[i], cols[i]);
    schema->flags &= ~ARROW_FLAG_NULLABLE;
    ArrowError err{};
    must(ArrowArrayInitFromSchema(array, schema, &err), "array init");
    must(ArrowArrayStartAppending(array), "start");
    const std::size_t rows = cols.empty() ? 0 : rows_of(cols[0]);
    for (std::size_t r = 0; r < rows; ++r) {
        for (std::size_t i = 0; i < cols.size(); ++i) append_value(array->children[i], cols[i], r);
        must(ArrowArrayFinishElement(array), "row");
    }
    must(ArrowArrayFinishBuildingDefault(array, &err), "finish");
}

inline void release(ArrowArray& a, ArrowSchema& s) {
    if (a.release) a.release(&a);
    if (s.release) s.release(&s);
}

/// Write `cols` as a new dataset (or a new appended version) with nanolance's own writer.
inline bool write_reference(const std::filesystem::path& path, const std::vector<Column>& cols,
                            bool append = false, bool compression = false) {
    ArrowArray a{};
    ArrowSchema s{};
    make_batch(cols, &a, &s);
    nano_lance::WriteOptions o;
    o.append = append;
    o.compression = compression;
    nano_lance::Writer w;
    const bool ok = w.open(path, o) && w.write_batch(&a, &s) && w.commit();
    if (!ok) std::printf("note: checker write failed: %s\n", w.error() ? w.error() : "?");
    release(a, s);
    return ok;
}

// ---- reading datasets back with nanolance's reader ----------------------------------------------

struct Table {
    std::vector<std::string> names;
    std::vector<std::vector<std::int64_t>> i64;  // per column; empty for non-integer columns
    std::vector<std::vector<std::string>> str;   // per column; empty for non-string columns
    std::vector<std::vector<double>> f64;        // per column; empty for non-float columns
    std::size_t rows = 0;
};

inline int column_index(const Table& t, const std::string& name) {
    for (std::size_t i = 0; i < t.names.size(); ++i)
        if (t.names[i] == name) return static_cast<int>(i);
    return -1;
}

inline void read_batch(const ArrowSchema& schema, ArrowArray& batch, Table& t) {
    for (int64_t c = 0; c < schema.n_children; ++c) {
        ArrowArrayView view;
        ArrowError err{};
        must(ArrowArrayViewInitFromSchema(&view, schema.children[c], &err), "view init");
        must(ArrowArrayViewSetArray(&view, batch.children[c], &err), "view set");
        for (int64_t r = 0; r < batch.length; ++r) {
            const auto st = view.storage_type;
            if (st == NANOARROW_TYPE_STRING || st == NANOARROW_TYPE_LARGE_STRING) {
                const auto v = ArrowArrayViewGetStringUnsafe(&view, r);
                t.str[std::size_t(c)].emplace_back(v.data, std::size_t(v.size_bytes));
            } else if (st == NANOARROW_TYPE_DOUBLE || st == NANOARROW_TYPE_FLOAT) {
                t.f64[std::size_t(c)].push_back(ArrowArrayViewGetDoubleUnsafe(&view, r));
            } else if (st >= NANOARROW_TYPE_UINT8 && st <= NANOARROW_TYPE_INT64) {
                t.i64[std::size_t(c)].push_back(ArrowArrayViewGetIntUnsafe(&view, r));
            }
        }
        ArrowArrayViewReset(&view);
    }
    t.rows += std::size_t(batch.length);
}

/// The whole dataset (latest version, or `version` when non-zero), deleted rows left out.
inline bool read_table(const std::filesystem::path& path, Table& t, std::uint64_t version = 0) {
    nano_lance::LanceScanRequest req;
    if (version) {
        req.has_version = true;
        req.version = version;
    }
    ArrowSchema schema{};
    std::vector<ArrowArray> batches;
    std::string error;
    if (!nano_lance::lance_dataset_scan(path, req, schema, batches, error)) {
        std::printf("note: checker read failed: %s\n", error.c_str());
        return false;
    }
    t = Table{};
    for (int64_t c = 0; c < schema.n_children; ++c) t.names.emplace_back(schema.children[c]->name);
    t.i64.resize(t.names.size());
    t.str.resize(t.names.size());
    t.f64.resize(t.names.size());
    for (auto& b : batches) read_batch(schema, b, t);
    for (auto& b : batches)
        if (b.release) b.release(&b);
    if (schema.release) schema.release(&schema);
    return true;
}

}  // namespace evalchk
