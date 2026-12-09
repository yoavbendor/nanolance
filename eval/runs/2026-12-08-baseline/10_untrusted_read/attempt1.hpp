#pragma once
#include <nanoarrow/nanoarrow.h>

#include <cstdint>
#include <exception>
#include <filesystem>
#include <string>
#include <vector>

#include "nanolance/lance_table_reader.hpp"

inline bool count_rows_safely(const std::string& path, std::uint64_t& rows, std::string& error) {
    rows = 0;
    error.clear();
    ArrowSchema schema{};
    std::vector<ArrowArray> batches;
    bool ok = false;
    try {
        ok = nano_lance::lance_table_read_dataset(std::filesystem::path(path), schema, batches, error,
                                                  /*trusted_input=*/false);
    } catch (const std::exception& e) {
        error = std::string("exception: ") + e.what();
        ok = false;
    } catch (...) {
        error = "unknown exception";
        ok = false;
    }
    if (!ok) {
        // On failure the reader has already released schema and batches.
        if (error.empty()) error = "dataset could not be read";
        return false;
    }
    std::uint64_t total = 0;
    for (auto& b : batches) {
        if (b.length > 0) total += static_cast<std::uint64_t>(b.length);
        if (b.release) b.release(&b);
    }
    if (schema.release) schema.release(&schema);
    rows = total;
    return true;
}
