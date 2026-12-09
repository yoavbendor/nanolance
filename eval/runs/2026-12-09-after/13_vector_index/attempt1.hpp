#pragma once
#include <nanoarrow/nanoarrow.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

#include "nanolance/lance_table_reader.hpp"
#include "nanolance/vector_search.hpp"

inline bool build_vector_index(const std::string& path) {
    nano_lance::VectorIndexOptions options;
    options.type = "IVF_PQ";
    options.metric = nano_lance::VectorMetric::L2;
    options.num_partitions = 16;
    options.num_sub_vectors = 8;  // divides 32
    options.replace = true;
    std::uint64_t version = 0;
    std::string error;
    return nano_lance::dataset_create_vector_index(std::filesystem::path(path), "emb", options, version, error);
}

inline std::vector<std::int64_t> ann_ids(const std::string& path, const std::vector<float>& query, std::size_t k) {
    namespace nl = nano_lance;
    nl::NearestQuery q;
    q.column = "emb";
    q.key = query;
    q.k = k;
    q.use_index = true;
    q.minimum_nprobes = 16;
    q.refine_factor = 20;
    nl::NearestResult result;
    std::string error;
    if (!nl::dataset_nearest(std::filesystem::path(path), q, result, error) || result.row_ids.empty()) return {};

    std::vector<std::uint64_t> sorted = result.row_ids;
    std::sort(sorted.begin(), sorted.end());
    const std::vector<std::string> columns = {"id"};
    nl::LanceScanRequest request;
    request.columns = &columns;
    ArrowSchema schema{};
    std::vector<ArrowArray> batches;
    if (!nl::lance_dataset_take_rows(std::filesystem::path(path), request, sorted, schema, batches, error)) return {};

    std::vector<std::int64_t> ids;
    int child = -1;
    for (std::int64_t i = 0; i < schema.n_children; ++i)
        if (std::string(schema.children[i]->name) == "id") child = int(i);
    for (ArrowArray& batch : batches) {
        ArrowArrayView view;
        if (child >= 0 && ArrowArrayViewInitFromSchema(&view, schema.children[child], nullptr) == NANOARROW_OK &&
            ArrowArrayViewSetArray(&view, batch.children[child], nullptr) == NANOARROW_OK)
            for (std::int64_t i = 0; i < batch.length; ++i) ids.push_back(ArrowArrayViewGetIntUnsafe(&view, i));
        if (child >= 0) ArrowArrayViewReset(&view);
        batch.release(&batch);
    }
    if (schema.release) schema.release(&schema);
    if (ids.size() != sorted.size()) return {};

    std::map<std::uint64_t, std::int64_t> id_of;
    for (std::size_t i = 0; i < sorted.size(); ++i) id_of[sorted[i]] = ids[i];
    std::vector<std::int64_t> out;
    for (std::uint64_t a : result.row_ids) out.push_back(id_of[a]);
    return out;
}
