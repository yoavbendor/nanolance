#pragma once
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <utility>
#include <vector>
#include <nanoarrow/nanoarrow.h>
#include "nanolance/lance_table_reader.hpp"

inline std::vector<std::int64_t> nearest_ids(const std::string& path, const std::vector<float>& query,
                                             std::size_t k) {
    std::vector<std::int64_t> result;
    ArrowSchema schema{};
    std::vector<ArrowArray> batches;
    std::string error;
    if (!nano_lance::lance_table_read_dataset(path, schema, batches, error)) return result;

    auto cleanup = [&]() {
        for (auto& b : batches)
            if (b.release) b.release(&b);
        if (schema.release) schema.release(&schema);
    };
    int id_col = -1, emb_col = -1;
    for (std::int64_t i = 0; i < schema.n_children; ++i) {
        const char* n = schema.children[i]->name;
        if (!n) continue;
        if (std::strcmp(n, "id") == 0) id_col = static_cast<int>(i);
        if (std::strcmp(n, "emb") == 0) emb_col = static_cast<int>(i);
    }
    if (id_col < 0 || emb_col < 0) { cleanup(); return result; }

    std::vector<std::pair<double, std::int64_t>> all;
    const std::size_t dim = query.size();
    for (const auto& b : batches) {
        const ArrowArray& idc = *b.children[id_col];
        const ArrowArray& fsl = *b.children[emb_col];
        const ArrowArray& items = *fsl.children[0];
        const auto* ids = static_cast<const std::int64_t*>(idc.buffers[1]);
        const auto* vals = static_cast<const float*>(items.buffers[1]);
        for (std::int64_t i = 0; i < b.length; ++i) {
            std::int64_t ir = b.offset + idc.offset + i;
            std::int64_t er = b.offset + fsl.offset + i;
            double d = 0;
            for (std::size_t j = 0; j < dim; ++j) {
                double diff = static_cast<double>(vals[items.offset + er * static_cast<std::int64_t>(dim) + j]) -
                              static_cast<double>(query[j]);
                d += diff * diff;
            }
            all.emplace_back(d, ids[ir]);
        }
    }
    cleanup();
    std::stable_sort(all.begin(), all.end(),
                     [](const auto& a, const auto& b) { return a.first < b.first; });
    for (std::size_t i = 0; i < all.size() && i < k; ++i) result.push_back(all[i].second);
    return result;
}
