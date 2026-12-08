#pragma once
#include <nanoarrow/nanoarrow.h>

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "nanolance/lance_table_reader.hpp"

inline std::vector<std::int64_t> ids_with_score_above(const std::string& path, double threshold) {
    char buf[64];
    std::snprintf(buf, sizeof buf, "score > %.17g", threshold);
    const std::string filter = buf;
    const std::vector<std::string> columns = {"id"};
    nano_lance::LanceScanRequest request;
    request.columns = &columns;
    request.filter = &filter;
    ArrowSchema schema{};
    std::vector<ArrowArray> batches;
    std::string error;
    std::vector<std::int64_t> ids;
    if (!nano_lance::lance_dataset_scan(path, request, schema, batches, error)) return ids;
    for (auto& batch : batches) {
        ArrowArrayView view;
        if (ArrowArrayViewInitFromSchema(&view, schema.children[0], nullptr) == NANOARROW_OK &&
            ArrowArrayViewSetArray(&view, batch.children[0], nullptr) == NANOARROW_OK) {
            for (int64_t i = 0; i < batch.length; ++i) ids.push_back(ArrowArrayViewGetIntUnsafe(&view, i));
        }
        ArrowArrayViewReset(&view);
        batch.release(&batch);
    }
    schema.release(&schema);
    return ids;
}
