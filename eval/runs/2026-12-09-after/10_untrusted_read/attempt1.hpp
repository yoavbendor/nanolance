#pragma once
#include <nanoarrow/nanoarrow.h>

#include <cstdint>
#include <exception>
#include <string>
#include <vector>

#include "nanolance/lance_table_reader.hpp"

inline bool count_rows_safely(const std::string& path, std::uint64_t& rows, std::string& error) {
    rows = 0;
    try {
        ArrowSchema schema{};
        std::vector<ArrowArray> batches;
        std::string err;
        if (!nano_lance::lance_table_read_dataset(path, schema, batches, err)) {
            error = err.empty() ? "unreadable dataset" : err;
            return false;
        }
        std::uint64_t n = 0;
        for (auto& b : batches) {
            n += std::uint64_t(b.length);
            if (b.release) b.release(&b);
        }
        if (schema.release) schema.release(&schema);
        rows = n;
        return true;
    } catch (const std::exception& e) {
        error = e.what();
        return false;
    } catch (...) {
        error = "unknown exception";
        return false;
    }
}
