#pragma once
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include <nanoarrow/nanoarrow.h>

#include "nanolance/lance_table_reader.hpp"
#include "nanolance/vector_search.hpp"

inline std::vector<std::int64_t> nearest_ids(const std::string& path, const std::vector<float>& query,
                                             std::size_t k) {
    std::vector<std::int64_t> out;
    if (k == 0) return out;
    nano_lance::NearestQuery q;
    q.column = "emb";
    q.key = query;
    q.k = k;
    q.use_index = false;
    nano_lance::NearestResult result;
    std::string error;
    if (!nano_lance::dataset_nearest(path, q, result, error)) return out;

    std::vector<std::uint64_t> addresses = result.row_ids;
    std::sort(addresses.begin(), addresses.end());
    const std::vector<std::string> columns = {"id"};
    nano_lance::LanceScanRequest request;
    request.columns = &columns;
    ArrowSchema schema{};
    std::vector<ArrowArray> batches;
    if (!nano_lance::lance_dataset_take_rows(path, request, addresses, schema, batches, error)) return out;

    int child = -1;
    for (std::int64_t i = 0; i < schema.n_children; ++i)
        if (schema.children[i]->name && std::strcmp(schema.children[i]->name, "id") == 0) child = (int)i;
    std::vector<std::int64_t> ids;
    for (ArrowArray& batch : batches) {
        ArrowArrayView view;
        if (child >= 0 && ArrowArrayViewInitFromSchema(&view, schema.children[child], nullptr) == NANOARROW_OK) {
            if (ArrowArrayViewSetArray(&view, batch.children[child], nullptr) == NANOARROW_OK)
                for (std::int64_t i = 0; i < batch.length; ++i) ids.push_back(ArrowArrayViewGetIntUnsafe(&view, i));
            ArrowArrayViewReset(&view);
        }
        if (batch.release) batch.release(&batch);
    }
    if (schema.release) schema.release(&schema);
    if (ids.size() != addresses.size()) return out;
    std::map<std::uint64_t, std::int64_t> id_of;
    for (std::size_t i = 0; i < ids.size(); ++i) id_of[addresses[i]] = ids[i];
    for (std::uint64_t a : result.row_ids) out.push_back(id_of[a]);
    return out;
}
