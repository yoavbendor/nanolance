#pragma once
#include <nanoarrow/nanoarrow.h>

#include <cstdint>
#include <string>
#include <vector>

#include "nanolance/lance_table_reader.hpp"
#include "nanolance/scalar_index.hpp"

inline bool index_and_lookup(const std::string& path, std::int64_t key, std::string& name_out) {
    std::uint64_t version = 0;
    std::string error;
    if (!nano_lance::dataset_create_scalar_index(path, "id", nano_lance::ScalarIndexType::BTree, {}, version, error))
        return false;
    const std::string filter = "id = " + std::to_string(key);
    const std::vector<std::string> columns = {"name"};
    nano_lance::LanceScanRequest request;
    request.columns = &columns;
    request.filter = &filter;
    ArrowSchema schema{};
    std::vector<ArrowArray> batches;
    if (!nano_lance::lance_dataset_scan(path, request, schema, batches, error)) return false;
    bool found = false;
    for (auto& b : batches) {
        if (!found && b.length > 0) {
            ArrowArrayView view;
            ArrowArrayViewInitFromSchema(&view, schema.children[0], nullptr);
            if (ArrowArrayViewSetArray(&view, b.children[0], nullptr) == NANOARROW_OK) {
                const ArrowStringView v = ArrowArrayViewGetStringUnsafe(&view, 0);
                name_out.assign(v.data, std::size_t(v.size_bytes));
                found = true;
            }
            ArrowArrayViewReset(&view);
        }
        b.release(&b);
    }
    schema.release(&schema);
    return found;
}
