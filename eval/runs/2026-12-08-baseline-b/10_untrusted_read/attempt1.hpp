#pragma once

#include <nanoarrow/nanoarrow.h>

#include <cstdint>
#include <exception>
#include <string>
#include <vector>

#include "nanolance/lance_table_reader.hpp"

inline bool count_rows_safely(const std::string& path, std::uint64_t& rows, std::string& error) {
    rows = 0;
    error.clear();
    try {
        nano_lance::LanceScanRequest request;  // default: latest version, every column, every row
        ArrowSchema schema{};
        std::vector<ArrowArray> batches;
        std::string err;
        // trusted_input=false: keep the untrusted-input budget checks on.
        const bool ok = nano_lance::lance_dataset_scan(path, request, schema, batches, err, false);
        if (!ok) {
            // On failure the schema is already released and batches empty; release leftovers defensively.
            for (auto& b : batches) {
                if (b.release != nullptr) ArrowArrayRelease(&b);
            }
            error = err.empty() ? std::string("read failed") : err;
            return false;
        }
        std::uint64_t total = 0;
        for (auto& b : batches) {
            if (b.length > 0) total += static_cast<std::uint64_t>(b.length);
            if (b.release != nullptr) ArrowArrayRelease(&b);
        }
        if (schema.release != nullptr) ArrowSchemaRelease(&schema);
        rows = total;
        return true;
    } catch (const std::exception& e) {
        error = std::string("exception: ") + e.what();
    } catch (...) {
        error = "unknown exception";
    }
    rows = 0;
    return false;
}
