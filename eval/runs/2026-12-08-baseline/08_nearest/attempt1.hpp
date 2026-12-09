#pragma once
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include <nanoarrow/nanoarrow.h>

#include "nanolance/lance_table_reader.hpp"

namespace nl_nearest_detail {
inline int find_child(const ArrowSchema& s, const char* name) {
    for (int64_t i = 0; i < s.n_children; ++i) {
        if (s.children[i]->name && std::strcmp(s.children[i]->name, name) == 0) return static_cast<int>(i);
    }
    return -1;
}
}  // namespace nl_nearest_detail

inline std::vector<std::int64_t> nearest_ids(const std::string& path, const std::vector<float>& query,
                                             std::size_t k) {
    std::vector<std::int64_t> result;
    if (query.size() != 4 || k == 0) return result;
    ArrowSchema schema{};
    std::vector<ArrowArray> batches;
    std::string error;
    const std::vector<std::string> cols{"id", "emb"};
    if (!nano_lance::lance_table_read_dataset_projected(path, cols, schema, batches, error)) return result;

    std::vector<std::pair<double, std::int64_t>> scored;
    bool ok = true;
    const int idc = nl_nearest_detail::find_child(schema, "id");
    const int embc = nl_nearest_detail::find_child(schema, "emb");
    if (idc < 0 || embc < 0) ok = false;
    for (auto& batch : batches) {
        if (ok) {
            ArrowArrayView view;
            ArrowArrayViewInitFromType(&view, NANOARROW_TYPE_UNINITIALIZED);
            ArrowError err{};
            if (ArrowArrayViewInitFromSchema(&view, &schema, &err) != NANOARROW_OK) {
                ok = false;
            } else if (ArrowArrayViewSetArray(&view, &batch, &err) != NANOARROW_OK) {
                ok = false;
                ArrowArrayViewReset(&view);
            } else {
                const ArrowArrayView* idv = view.children[idc];
                const ArrowArrayView* embv = view.children[embc];
                const ArrowArrayView* vals = embv->children[0];
                for (int64_t r = 0; r < view.length; ++r) {
                    const int64_t row = view.offset + r;
                    if (ArrowArrayViewIsNull(idv, row) || ArrowArrayViewIsNull(embv, row)) continue;
                    double d = 0;
                    bool bad = false;
                    for (int j = 0; j < 4; ++j) {
                        const int64_t vi = (embv->offset + row) * 4 + j;
                        if (ArrowArrayViewIsNull(vals, vi)) { bad = true; break; }
                        const double diff = ArrowArrayViewGetDoubleUnsafe(vals, vi) - static_cast<double>(query[j]);
                        d += diff * diff;
                    }
                    if (bad) continue;
                    scored.emplace_back(d, ArrowArrayViewGetIntUnsafe(idv, row));
                }
                ArrowArrayViewReset(&view);
            }
        }
        if (batch.release) batch.release(&batch);
    }
    if (schema.release) schema.release(&schema);
    if (!ok) return result;
    const std::size_t n = std::min(k, scored.size());
    std::partial_sort(scored.begin(), scored.begin() + static_cast<std::ptrdiff_t>(n), scored.end(),
                      [](const auto& a, const auto& b) {
                          return a.first != b.first ? a.first < b.first : a.second < b.second;
                      });
    for (std::size_t i = 0; i < n; ++i) result.push_back(scored[i].second);
    return result;
}
