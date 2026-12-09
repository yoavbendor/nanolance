#pragma once
#include <nanoarrow/nanoarrow.h>

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "nanolance/lance_table_reader.hpp"
#include "nanolance/scalar_index.hpp"

inline bool index_and_lookup(const std::string& path, std::int64_t key, std::string& name_out) {
    try {
        std::string error;
        std::uint64_t version = 0;
        if (!nano_lance::dataset_create_scalar_index(path, "id", nano_lance::ScalarIndexType::BTree,
                                                     nano_lance::ScalarIndexOptions{}, version, error)) {
            return false;
        }
        const std::vector<std::string> columns = {"name"};
        const std::string filter = "id = " + std::to_string(key);
        nano_lance::LanceScanRequest request;
        request.columns = &columns;
        request.filter = &filter;
        ArrowSchema schema{};
        std::vector<ArrowArray> batches;
        if (!nano_lance::lance_dataset_scan(path, request, schema, batches, error)) {
            return false;
        }
        bool found = false;
        for (auto& batch : batches) {
            if (!found && batch.release != nullptr && batch.n_children >= 1 && batch.children[0]->length > 0) {
                const ArrowArray* col = batch.children[0];
                const auto* offs = static_cast<const std::int32_t*>(col->buffers[1]);
                const auto* data = static_cast<const char*>(col->buffers[2]);
                const std::int64_t i = col->offset;
                const bool valid = col->null_count == 0 || col->buffers[0] == nullptr ||
                                   (static_cast<const std::uint8_t*>(col->buffers[0])[i >> 3] >> (i & 7)) & 1;
                if (valid) {
                    name_out.assign(data + offs[i], static_cast<std::size_t>(offs[i + 1] - offs[i]));
                    found = true;
                }
            }
            if (batch.release != nullptr) ArrowArrayRelease(&batch);
        }
        if (schema.release != nullptr) ArrowSchemaRelease(&schema);
        return found;
    } catch (...) {
        return false;
    }
}
