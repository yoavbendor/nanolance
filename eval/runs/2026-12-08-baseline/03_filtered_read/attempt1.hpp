#pragma once
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include <nanoarrow/nanoarrow.h>

#include "nanolance/lance_table_reader.hpp"

inline std::vector<std::int64_t> ids_with_score_above(const std::string& path, double threshold) {
    std::vector<std::int64_t> out;
    if (std::isnan(threshold) || (std::isinf(threshold) && threshold > 0)) {
        return out;
    }
    char buf[64];
    if (std::isinf(threshold)) {
        std::snprintf(buf, sizeof buf, "-1e308");
    } else {
        std::snprintf(buf, sizeof buf, "%.17g", threshold);
    }
    const std::string filter = std::string("score > ") + buf;
    const std::vector<std::string> columns{"id"};
    nano_lance::LanceScanRequest request;
    request.columns = &columns;
    request.filter = &filter;
    ArrowSchema schema{};
    std::vector<ArrowArray> batches;
    std::string error;
    if (!nano_lance::lance_dataset_scan(path, request, schema, batches, error)) {
        return {};
    }
    bool ok = true;
    for (const auto& batch : batches) {
        ArrowArrayView view;
        ArrowArrayViewInitFromSchema(&view, &schema, nullptr);
        if (ArrowArrayViewSetArray(&view, const_cast<ArrowArray*>(&batch), nullptr) != NANOARROW_OK) {
            ArrowArrayViewReset(&view);
            ok = false;
            break;
        }
        for (std::int64_t r = 0; r < batch.length; ++r) {
            if (ArrowArrayViewIsNull(view.children[0], r)) {
                continue;
            }
            out.push_back(ArrowArrayViewGetIntUnsafe(view.children[0], r));
        }
        ArrowArrayViewReset(&view);
    }
    for (auto& batch : batches) {
        if (batch.release != nullptr) {
            ArrowArrayRelease(&batch);
        }
    }
    if (schema.release != nullptr) {
        ArrowSchemaRelease(&schema);
    }
    if (!ok) {
        return {};
    }
    return out;
}
