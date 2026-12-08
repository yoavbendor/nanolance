#pragma once
#include <nanoarrow/nanoarrow.h>

#include <cstdint>
#include <string>
#include <vector>

#include "nanolance/lance_table_reader.hpp"
#include "nanolance/scalar_index.hpp"

inline bool index_and_lookup(const std::string& path, std::int64_t key, std::string& name_out) {
    std::string error;
    std::uint64_t version = 0;
    nano_lance::ScalarIndexOptions options;
    if (!nano_lance::dataset_create_scalar_index(path, "id", nano_lance::ScalarIndexType::BTree, options, version,
                                                 error)) {
        return false;
    }
    const std::string filter = "id = " + std::to_string(key);
    const std::vector<std::string> columns = {"name"};
    nano_lance::LanceScanRequest request;
    request.columns = &columns;
    request.filter = &filter;
    request.use_scalar_index = true;
    ArrowSchema schema{};
    std::vector<ArrowArray> batches;
    if (!nano_lance::lance_dataset_scan(path, request, schema, batches, error)) {
        return false;
    }
    bool found = false;
    for (const auto& batch : batches) {
        if (found || batch.n_children < 1 || batch.children == nullptr) {
            continue;
        }
        const ArrowArray* col = batch.children[0];
        if (col->length < 1) {
            continue;
        }
        const std::int64_t row = col->offset;
        const auto* validity = static_cast<const std::uint8_t*>(col->buffers[0]);
        if (validity != nullptr && ((validity[row >> 3] >> (row & 7)) & 1) == 0) {
            continue;
        }
        const auto* offsets = static_cast<const std::int32_t*>(col->buffers[1]);
        const auto* data = static_cast<const char*>(col->buffers[2]);
        name_out.assign(data + offsets[row], static_cast<std::size_t>(offsets[row + 1] - offsets[row]));
        found = true;
    }
    for (auto& batch : batches) {
        if (batch.release != nullptr) {
            ArrowArrayRelease(&batch);
        }
    }
    if (schema.release != nullptr) {
        ArrowSchemaRelease(&schema);
    }
    return found;
}
