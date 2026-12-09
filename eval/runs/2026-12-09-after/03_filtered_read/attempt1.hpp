#pragma once
#include <nanoarrow/nanoarrow.h>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>
#include "nanolance/lance_table_reader.hpp"

inline std::vector<std::int64_t> ids_with_score_above(const std::string& path, double threshold) {
    std::vector<std::int64_t> out;
    char buf[64];
    std::snprintf(buf, sizeof buf, "%.17g", threshold);
    const std::string filter = std::string("score > ") + buf;
    const std::vector<std::string> columns = {"id", "score"};
    nano_lance::LanceScanRequest request;
    request.columns = &columns;
    request.filter = &filter;

    ArrowSchema schema{};
    std::vector<ArrowArray> batches;
    std::string error;
    if (!nano_lance::lance_dataset_scan(path, request, schema, batches, error)) {
        for (ArrowArray& b : batches) if (b.release) b.release(&b);
        if (schema.release) schema.release(&schema);
        return {};
    }
    int child = -1;
    for (std::int64_t i = 0; i < schema.n_children; ++i)
        if (std::string(schema.children[i]->name) == "id") child = int(i);
    for (ArrowArray& batch : batches) {
        ArrowArrayView view;
        if (child >= 0 && ArrowArrayViewInitFromSchema(&view, schema.children[child], nullptr) == NANOARROW_OK) {
            if (ArrowArrayViewSetArray(&view, batch.children[child], nullptr) == NANOARROW_OK)
                for (std::int64_t i = 0; i < batch.length; ++i) out.push_back(ArrowArrayViewGetIntUnsafe(&view, i));
            ArrowArrayViewReset(&view);
        }
        batch.release(&batch);
    }
    batches.clear();
    if (schema.release) schema.release(&schema);
    return out;
}
