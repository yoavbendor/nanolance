#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "nanolance/lance_table_reader.hpp"

// The default read (trusted_input = false) is the hardened path: bounds-checked, never trusting sizes
// from disk. Reading every column decodes every page.
inline bool count_rows_safely(const std::string& path, std::uint64_t& rows, std::string& error) {
    ArrowSchema schema{};
    std::vector<ArrowArray> batches;
    rows = 0;
    if (!nano_lance::lance_table_read_dataset(path, schema, batches, error)) return false;
    for (auto& b : batches) {
        rows += std::uint64_t(b.length);
        b.release(&b);
    }
    schema.release(&schema);
    return true;
}
