#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "nanolance/lance_table_reader.hpp"

inline std::uint64_t rows_at_version(const std::string& path, std::uint64_t version) {
    nano_lance::LanceScanRequest request;
    request.has_version = true;
    request.version = version;
    const std::vector<std::string> columns = {"id"};
    request.columns = &columns;
    ArrowSchema schema{};
    std::vector<ArrowArray> batches;
    std::string error;
    if (!nano_lance::lance_dataset_scan(path, request, schema, batches, error)) return 0;
    std::uint64_t rows = 0;
    for (auto& b : batches) {
        rows += std::uint64_t(b.length);
        b.release(&b);
    }
    schema.release(&schema);
    return rows;
}
