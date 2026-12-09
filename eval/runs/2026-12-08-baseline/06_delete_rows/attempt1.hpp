#pragma once
#include <cstdint>
#include <filesystem>
#include <string>

#include "nanolance/dataset_ops.hpp"

inline std::uint64_t delete_even_ids(const std::string& path) {
    std::uint64_t deleted = 0, new_version = 0;
    std::string error;
    if (!nano_lance::dataset_delete(std::filesystem::path(path), "id % 2 = 0", deleted, new_version, error)) return 0;
    return deleted;
}
