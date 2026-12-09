#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include <nanoarrow/nanoarrow.h>

#include "nanolance/lance_table_reader.hpp"
#include "nanolance/scalar_index.hpp"

inline bool index_and_lookup(const std::string& path, std::int64_t key, std::string& name_out) {
    std::uint64_t version = 0;
    std::string error;
    if (!nano_lance::dataset_create_scalar_index(path, "id", nano_lance::ScalarIndexType::BTree, {}, version,
                                                 error))
        return false;

    const std::vector<std::string> columns = {"name"};
    const std::string filter = "id = " + std::to_string(key);
    nano_lance::LanceScanRequest request;
    request.columns = &columns;
    request.filter = &filter;
    ArrowSchema schema{};
    std::vector<ArrowArray> batches;
    if (!nano_lance::lance_dataset_scan(path, request, schema, batches, error)) return false;

    int child = -1;
    for (std::int64_t i = 0; i < schema.n_children; ++i)
        if (std::string(schema.children[i]->name) == "name") child = static_cast<int>(i);
    bool found = false;
    for (ArrowArray& batch : batches) {
        if (!found && child >= 0 && batch.length > 0) {
            ArrowArrayView view;
            if (ArrowArrayViewInitFromSchema(&view, schema.children[child], nullptr) == NANOARROW_OK) {
                if (ArrowArrayViewSetArray(&view, batch.children[child], nullptr) == NANOARROW_OK &&
                    !ArrowArrayViewIsNull(&view, 0)) {
                    ArrowStringView sv = ArrowArrayViewGetStringUnsafe(&view, 0);
                    name_out.assign(sv.data, static_cast<size_t>(sv.size_bytes));
                    found = true;
                }
                ArrowArrayViewReset(&view);
            }
        }
        if (batch.release) batch.release(&batch);
    }
    if (schema.release) schema.release(&schema);
    return found;
}
