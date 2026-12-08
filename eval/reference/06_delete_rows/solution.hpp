#pragma once
#include <cstdint>
#include <string>

#include "nanolance/dataset_ops.hpp"

inline std::uint64_t delete_even_ids(const std::string& path) {
    std::uint64_t deleted = 0, version = 0;
    std::string error;
    return nano_lance::dataset_delete(path, "id % 2 = 0", deleted, version, error) ? deleted : 0;
}
