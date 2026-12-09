#pragma once
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <string>
#include <vector>
#include <nanoarrow/nanoarrow.h>
#include "nanolance/lance_table_reader.hpp"

inline std::vector<std::int64_t> ids_with_score_above(const std::string& path, double threshold) {
    std::vector<std::int64_t> out;
    if (std::isnan(threshold) || threshold == std::numeric_limits<double>::infinity()) {
        return out;
    }
    if (threshold == -std::numeric_limits<double>::infinity()) {
        threshold = -std::numeric_limits<double>::max();
    }
    char buf[64];
    std::snprintf(buf, sizeof buf, "%.17g", threshold);
    std::string num = buf;
    if (num.find_first_of(".eE") == std::string::npos) {
        num += ".0";
    }
    const std::string filter = "score > " + num;
    const std::vector<std::string> columns = {"id"};

    nano_lance::LanceScanRequest request;
    request.columns = &columns;
    request.filter = &filter;

    ArrowSchema schema{};
    std::vector<ArrowArray> batches;
    std::string error;
    const bool ok = nano_lance::lance_dataset_scan(path, request, schema, batches, error);
    if (ok) {
        std::int64_t index = -1;
        for (std::int64_t i = 0; i < schema.n_children; ++i) {
            if (std::string(schema.children[i]->name) == "id") {
                index = i;
            }
        }
        if (index >= 0) {
            for (const auto& batch : batches) {
                const ArrowArray* col = batch.children[index];
                const auto* data = static_cast<const std::int64_t*>(col->buffers[1]);
                const auto* valid = static_cast<const std::uint8_t*>(col->buffers[0]);
                for (std::int64_t r = 0; r < col->length; ++r) {
                    const std::int64_t k = col->offset + r;
                    if (valid != nullptr && col->null_count != 0 && !((valid[k >> 3] >> (k & 7)) & 1)) {
                        continue;
                    }
                    out.push_back(data[k]);
                }
            }
        }
    }
    for (auto& b : batches) {
        if (b.release != nullptr) {
            b.release(&b);
        }
    }
    if (ok && schema.release != nullptr) {
        schema.release(&schema);
    }
    if (!ok || out.empty()) {
        if (!ok) {
            out.clear();
        }
    }
    return out;
}
