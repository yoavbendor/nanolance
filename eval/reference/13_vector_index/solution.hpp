#pragma once
#include <nanoarrow/nanoarrow.h>

#include <algorithm>
#include <cstdint>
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
    options.num_sub_vectors = 8;  // must divide the dimension (32)
    std::uint64_t version = 0;
    std::string error;
    return nano_lance::dataset_create_vector_index(path, "emb", options, version, error);
}

inline std::vector<std::int64_t> ann_ids(const std::string& path, const std::vector<float>& query, std::size_t k) {
    nano_lance::NearestQuery q;
    q.column = "emb";
    q.key = query;
    q.k = k;
    q.minimum_nprobes = 8;      // probe half of the 16 partitions
    q.refine_factor = 10;       // re-score 10 * k PQ candidates exactly
    nano_lance::NearestResult res;
    std::string error;
    std::vector<std::int64_t> out;
    if (!nano_lance::dataset_nearest(path, q, res, error)) return out;
    std::vector<std::uint64_t> sorted = res.row_ids;  // row addresses
    std::sort(sorted.begin(), sorted.end());
    const std::vector<std::string> columns = {"id"};
    nano_lance::LanceScanRequest request;
    request.columns = &columns;
    ArrowSchema schema{};
    std::vector<ArrowArray> batches;
    if (!nano_lance::lance_dataset_take_rows(path, request, sorted, schema, batches, error)) return out;
    std::map<std::uint64_t, std::int64_t> id_of;
    std::size_t next = 0;
    for (auto& b : batches) {
        ArrowArrayView view;
        ArrowArrayViewInitFromSchema(&view, schema.children[0], nullptr);
        if (ArrowArrayViewSetArray(&view, b.children[0], nullptr) == NANOARROW_OK)
            for (int64_t i = 0; i < b.length && next < sorted.size(); ++i)
                id_of[sorted[next++]] = ArrowArrayViewGetIntUnsafe(&view, i);
        ArrowArrayViewReset(&view);
        b.release(&b);
    }
    schema.release(&schema);
    for (auto addr : res.row_ids) out.push_back(id_of[addr]);
    return out;
}
