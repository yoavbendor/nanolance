#pragma once
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include <nanoarrow/nanoarrow.h>

#include "nanolance/lance_table_reader.hpp"
#include "nanolance/vector_search.hpp"

inline bool build_vector_index(const std::string& path) {
    nano_lance::VectorIndexOptions o;
    o.type = "IVF_PQ";
    o.metric = nano_lance::VectorMetric::L2;
    o.name = "emb_idx";
    o.replace = true;
    o.num_partitions = 8;
    o.num_sub_vectors = 16;
    o.num_bits = 8;
    o.seed = 42;
    std::uint64_t version = 0;
    std::string error;
    return nano_lance::dataset_create_vector_index(path, "emb", o, version, error);
}

inline std::vector<std::int64_t> ann_ids(const std::string& path, const std::vector<float>& query, std::size_t k) {
    nano_lance::NearestQuery q;
    q.column = "emb";
    q.key = query;
    q.k = k;
    q.minimum_nprobes = 8;
    q.maximum_nprobes = 8;
    q.refine_factor = 20;
    nano_lance::NearestResult res;
    std::string error;
    if (!nano_lance::dataset_nearest(path, q, res, error)) return {};

    // Map row addresses to ids with one scan.
    std::vector<std::string> cols{"id"};
    nano_lance::LanceScanRequest req;
    req.columns = &cols;
    req.with_row_address = true;
    ArrowSchema schema{};
    std::vector<ArrowArray> batches;
    if (!nano_lance::lance_dataset_scan(path, req, schema, batches, error)) return {};
    std::unordered_map<std::uint64_t, std::int64_t> addr2id;
    for (auto& batch : batches) {
        ArrowArrayView view;
        if (ArrowArrayViewInitFromSchema(&view, &schema, nullptr) == NANOARROW_OK &&
            ArrowArrayViewSetArray(&view, &batch, nullptr) == NANOARROW_OK) {
            for (std::int64_t r = 0; r < batch.length; ++r) {
                addr2id[static_cast<std::uint64_t>(ArrowArrayViewGetUIntUnsafe(view.children[1], r))] =
                    ArrowArrayViewGetIntUnsafe(view.children[0], r);
            }
        }
        ArrowArrayViewReset(&view);
        if (batch.release) batch.release(&batch);
    }
    if (schema.release) schema.release(&schema);
    std::vector<std::int64_t> out;
    for (auto a : res.row_ids) {
        auto it = addr2id.find(a);
        if (it == addr2id.end()) return {};
        out.push_back(it->second);
    }
    return out;
}
