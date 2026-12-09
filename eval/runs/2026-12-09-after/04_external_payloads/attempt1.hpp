#pragma once
#include <nanoarrow/nanoarrow.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "nanolance/lance_table_reader.hpp"
#include "nanolance/nano_lance_reader.h"
#include "nanolance/writer.hpp"

inline bool write_payload_refs(const std::string& path, const std::string& payload_file,
                               const std::vector<std::pair<std::uint64_t, std::uint64_t>>& spans) {
    const std::string uri = "file://" + payload_file;
    ArrowArray batch{};
    ArrowSchema schema{};
    bool ok = true;
    ArrowSchemaInit(&schema);
    ok = ArrowSchemaSetTypeStruct(&schema, 3) == NANOARROW_OK &&
         ArrowSchemaSetType(schema.children[0], NANOARROW_TYPE_STRING) == NANOARROW_OK &&
         ArrowSchemaSetName(schema.children[0], "uri") == NANOARROW_OK &&
         ArrowSchemaSetType(schema.children[1], NANOARROW_TYPE_UINT64) == NANOARROW_OK &&
         ArrowSchemaSetName(schema.children[1], "position") == NANOARROW_OK &&
         ArrowSchemaSetType(schema.children[2], NANOARROW_TYPE_UINT64) == NANOARROW_OK &&
         ArrowSchemaSetName(schema.children[2], "size") == NANOARROW_OK &&
         ArrowArrayInitFromSchema(&batch, &schema, nullptr) == NANOARROW_OK &&
         ArrowArrayStartAppending(&batch) == NANOARROW_OK;
    for (std::size_t i = 0; ok && i < spans.size(); ++i) {
        ok = ArrowArrayAppendString(batch.children[0], ArrowCharView(uri.c_str())) == NANOARROW_OK &&
             ArrowArrayAppendUInt(batch.children[1], spans[i].first) == NANOARROW_OK &&
             ArrowArrayAppendUInt(batch.children[2], spans[i].second) == NANOARROW_OK &&
             ArrowArrayFinishElement(&batch) == NANOARROW_OK;
    }
    ok = ok && ArrowArrayFinishBuildingDefault(&batch, nullptr) == NANOARROW_OK;
    if (ok) {
        nano_lance::Writer writer;
        ok = writer.open(path, {.compression = true}) && writer.write_batch(&batch, &schema) && writer.commit();
    }
    if (batch.release) batch.release(&batch);
    if (schema.release) schema.release(&schema);
    return ok;
}

inline std::vector<std::uint8_t> fetch_payload(const std::string& path, std::size_t row) {
    nano_lance::LanceScanRequest request;
    ArrowSchema schema{};
    std::vector<ArrowArray> batches;
    std::string error;
    if (!nano_lance::lance_dataset_take(path, request, {static_cast<std::uint64_t>(row)}, schema, batches, error))
        return {};
    std::string uri;
    std::uint64_t position = 0, size = 0;
    bool found = false;
    for (ArrowArray& batch : batches) {
        if (found || batch.length < 1) continue;
        int iu = -1, ip = -1, is = -1;
        for (std::int64_t i = 0; i < schema.n_children; ++i) {
            const std::string name = schema.children[i]->name;
            if (name == "uri") iu = int(i);
            else if (name == "position") ip = int(i);
            else if (name == "size") is = int(i);
        }
        if (iu < 0 || ip < 0 || is < 0) continue;
        ArrowArrayView vu, vp, vs;
        const bool ok = ArrowArrayViewInitFromSchema(&vu, schema.children[iu], nullptr) == NANOARROW_OK &&
                        ArrowArrayViewSetArray(&vu, batch.children[iu], nullptr) == NANOARROW_OK &&
                        ArrowArrayViewInitFromSchema(&vp, schema.children[ip], nullptr) == NANOARROW_OK &&
                        ArrowArrayViewSetArray(&vp, batch.children[ip], nullptr) == NANOARROW_OK &&
                        ArrowArrayViewInitFromSchema(&vs, schema.children[is], nullptr) == NANOARROW_OK &&
                        ArrowArrayViewSetArray(&vs, batch.children[is], nullptr) == NANOARROW_OK;
        if (ok) {
            const ArrowStringView sv = ArrowArrayViewGetStringUnsafe(&vu, 0);
            uri.assign(sv.data, static_cast<std::size_t>(sv.size_bytes));
            position = ArrowArrayViewGetUIntUnsafe(&vp, 0);
            size = ArrowArrayViewGetUIntUnsafe(&vs, 0);
            found = true;
        }
        ArrowArrayViewReset(&vu);
        ArrowArrayViewReset(&vp);
        ArrowArrayViewReset(&vs);
    }
    for (ArrowArray& b : batches)
        if (b.release) b.release(&b);
    if (schema.release) schema.release(&schema);
    if (!found) return {};
    if (size == 0) return {};
    std::vector<std::uint8_t> bytes(size);
    std::size_t got = 0;
    char err[256];
    const int rc = nano_lance_fetch_external_blob(uri.c_str(), position, size, bytes.data(), bytes.size(), &got, err,
                                                  sizeof err);
    if (rc != NANO_LANCE_READER_OK || got != size) return {};
    return bytes;
}
