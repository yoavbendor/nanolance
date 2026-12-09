#pragma once
#include "nanolance/nano_lance_reader.h"
#include "nanolance/nano_lance_writer.h"

#include <nanoarrow/nanoarrow.h>

#include <cstdint>
#include <cstring>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

namespace sol04 {
inline const char* kPrefix = "file://";
}

// Dataset columns: uri (string), position (uint64), size (uint64). No payload bytes are stored.
inline bool write_payload_refs(const std::string& path, const std::string& payload_file,
                               const std::vector<std::pair<std::uint64_t, std::uint64_t>>& spans) {
    ArrowSchema schema{};
    ArrowArray array{};
    auto cleanup = [&]() {
        if (array.release) array.release(&array);
        if (schema.release) schema.release(&schema);
    };
    ArrowSchemaInit(&schema);
    if (ArrowSchemaSetTypeStruct(&schema, 3) != NANOARROW_OK) { cleanup(); return false; }
    if (ArrowSchemaSetType(schema.children[0], NANOARROW_TYPE_STRING) != NANOARROW_OK ||
        ArrowSchemaSetName(schema.children[0], "uri") != NANOARROW_OK ||
        ArrowSchemaSetType(schema.children[1], NANOARROW_TYPE_UINT64) != NANOARROW_OK ||
        ArrowSchemaSetName(schema.children[1], "position") != NANOARROW_OK ||
        ArrowSchemaSetType(schema.children[2], NANOARROW_TYPE_UINT64) != NANOARROW_OK ||
        ArrowSchemaSetName(schema.children[2], "size") != NANOARROW_OK) {
        cleanup();
        return false;
    }
    if (ArrowArrayInitFromSchema(&array, &schema, nullptr) != NANOARROW_OK ||
        ArrowArrayStartAppending(&array) != NANOARROW_OK) {
        cleanup();
        return false;
    }
    const std::string uri = std::string(sol04::kPrefix) + payload_file;
    ArrowStringView sv;
    sv.data = uri.data();
    sv.size_bytes = static_cast<int64_t>(uri.size());
    for (const auto& s : spans) {
        if (ArrowArrayAppendString(array.children[0], sv) != NANOARROW_OK ||
            ArrowArrayAppendUInt(array.children[1], s.first) != NANOARROW_OK ||
            ArrowArrayAppendUInt(array.children[2], s.second) != NANOARROW_OK ||
            ArrowArrayFinishElement(&array) != NANOARROW_OK) {
            cleanup();
            return false;
        }
    }
    if (ArrowArrayFinishBuildingDefault(&array, nullptr) != NANOARROW_OK) { cleanup(); return false; }

    NanoLanceWriteOptions options = {0};
    options.compression_level = 3;
    options.compression = true;
    NanoLanceWriter w = {0};
    bool ok = nano_lance_writer_open(&w, path.c_str(), &options) == NANO_LANCE_OK &&
              nano_lance_write_batch(&w, &array, &schema) == NANO_LANCE_OK &&
              nano_lance_writer_commit(&w, false) == NANO_LANCE_OK;
    nano_lance_writer_close(&w);
    cleanup();
    return ok;
}

inline std::vector<std::uint8_t> fetch_payload(const std::string& path, std::size_t row) {
    ArrowSchema schema{};
    ArrowArray* batches = nullptr;
    size_t count = 0;
    char err[512] = {};
    const std::uint64_t idx = row;
    std::vector<std::uint8_t> out;
    if (nano_lance_table_take(path.c_str(), nullptr, 0, &idx, 1, 0, &schema, &batches, &count, err,
                              sizeof err) != NANO_LANCE_READER_OK) {
        return out;
    }
    do {
        if (count < 1 || schema.n_children < 3) break;
        ArrowArrayView view;
        ArrowArrayViewInitFromType(&view, NANOARROW_TYPE_UNINITIALIZED);
        ArrowError aerr;
        if (ArrowArrayViewInitFromSchema(&view, &schema, &aerr) != NANOARROW_OK) break;
        if (ArrowArrayViewSetArray(&view, &batches[0], &aerr) != NANOARROW_OK || view.length < 1) {
            ArrowArrayViewReset(&view);
            break;
        }
        int ci_uri = -1, ci_pos = -1, ci_size = -1;
        for (int64_t i = 0; i < schema.n_children; ++i) {
            const char* n = schema.children[i]->name;
            if (!n) continue;
            if (!std::strcmp(n, "uri")) ci_uri = static_cast<int>(i);
            else if (!std::strcmp(n, "position")) ci_pos = static_cast<int>(i);
            else if (!std::strcmp(n, "size")) ci_size = static_cast<int>(i);
        }
        if (ci_uri < 0 || ci_pos < 0 || ci_size < 0) { ArrowArrayViewReset(&view); break; }
        ArrowStringView u = ArrowArrayViewGetStringUnsafe(view.children[ci_uri], 0);
        const std::uint64_t pos = ArrowArrayViewGetUIntUnsafe(view.children[ci_pos], 0);
        const std::uint64_t size = ArrowArrayViewGetUIntUnsafe(view.children[ci_size], 0);
        std::string uri(u.data, static_cast<size_t>(u.size_bytes));
        ArrowArrayViewReset(&view);
        const std::string pre = sol04::kPrefix;
        if (uri.compare(0, pre.size(), pre) == 0) uri.erase(0, pre.size());
        std::ifstream f(uri, std::ios::binary);
        if (!f) break;
        f.seekg(static_cast<std::streamoff>(pos));
        std::vector<std::uint8_t> buf(static_cast<size_t>(size));
        if (size > 0) {
            f.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(size));
            if (static_cast<std::uint64_t>(f.gcount()) != size) break;
        }
        out = std::move(buf);
    } while (false);
    nano_lance_table_read_result_free(&schema, batches, count);
    return out;
}
