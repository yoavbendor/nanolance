#pragma once
#include <nanoarrow/nanoarrow.h>

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "nanolance/lance_table_reader.hpp"
#include "nanolance/nano_lance_reader.h"
#include "nanolance/writer.hpp"

// The data model AGENTS.md section 4 recommends: plain uri / position / size columns, payloads
// fetched with nano_lance_fetch_external_blob.
inline bool write_payload_refs(const std::string& path, const std::string& payload_file,
                               const std::vector<std::pair<std::uint64_t, std::uint64_t>>& spans) {
    ArrowSchema schema;
    ArrowSchemaInit(&schema);
    if (ArrowSchemaSetTypeStruct(&schema, 3) != NANOARROW_OK) return false;
    const char* names[3] = {"uri", "position", "size"};
    const ArrowType types[3] = {NANOARROW_TYPE_STRING, NANOARROW_TYPE_UINT64, NANOARROW_TYPE_UINT64};
    for (int i = 0; i < 3; ++i) {
        ArrowSchemaSetType(schema.children[i], types[i]);
        ArrowSchemaSetName(schema.children[i], names[i]);
    }
    ArrowArray array;
    bool ok = ArrowArrayInitFromSchema(&array, &schema, nullptr) == NANOARROW_OK &&
              ArrowArrayStartAppending(&array) == NANOARROW_OK;
    const std::string uri = "file://" + payload_file;
    for (const auto& [offset, size] : spans) {
        if (!ok) break;
        ok = ArrowArrayAppendString(array.children[0], ArrowCharView(uri.c_str())) == NANOARROW_OK &&
             ArrowArrayAppendUInt(array.children[1], offset) == NANOARROW_OK &&
             ArrowArrayAppendUInt(array.children[2], size) == NANOARROW_OK &&
             ArrowArrayFinishElement(&array) == NANOARROW_OK;
    }
    ok = ok && ArrowArrayFinishBuildingDefault(&array, nullptr) == NANOARROW_OK;
    if (ok) {
        nano_lance::Writer w;
        ok = w.open(path, {.compression = true}) && w.write_batch(&array, &schema) && w.commit();
    }
    if (array.release) array.release(&array);
    schema.release(&schema);
    return ok;
}

inline std::vector<std::uint8_t> fetch_payload(const std::string& path, std::size_t row) {
    std::vector<std::uint8_t> out;
    const std::vector<std::string> columns = {"uri", "position", "size"};
    nano_lance::LanceScanRequest request;
    request.columns = &columns;
    ArrowSchema schema{};
    std::vector<ArrowArray> batches;
    std::string error;
    if (!nano_lance::lance_dataset_take(path, request, {row}, schema, batches, error) || batches.empty()) return out;
    ArrowArrayView uri, pos, size;
    ArrowArrayViewInitFromSchema(&uri, schema.children[0], nullptr);
    ArrowArrayViewInitFromSchema(&pos, schema.children[1], nullptr);
    ArrowArrayViewInitFromSchema(&size, schema.children[2], nullptr);
    ArrowArray& b = batches[0];
    if (b.length == 1 && ArrowArrayViewSetArray(&uri, b.children[0], nullptr) == NANOARROW_OK &&
        ArrowArrayViewSetArray(&pos, b.children[1], nullptr) == NANOARROW_OK &&
        ArrowArrayViewSetArray(&size, b.children[2], nullptr) == NANOARROW_OK) {
        const ArrowStringView u = ArrowArrayViewGetStringUnsafe(&uri, 0);
        const std::string uri_text(u.data, std::size_t(u.size_bytes));
        const auto len = std::uint64_t(ArrowArrayViewGetIntUnsafe(&size, 0));
        out.resize(len);
        std::size_t got = 0;
        char err[256];
        if (nano_lance_fetch_external_blob(uri_text.c_str(), std::uint64_t(ArrowArrayViewGetIntUnsafe(&pos, 0)), len,
                                           out.data(), out.size(), &got, err, sizeof err) != NANO_LANCE_READER_OK ||
            got != len) {
            out.clear();
        }
    }
    ArrowArrayViewReset(&uri);
    ArrowArrayViewReset(&pos);
    ArrowArrayViewReset(&size);
    for (auto& batch : batches) batch.release(&batch);
    schema.release(&schema);
    return out;
}
