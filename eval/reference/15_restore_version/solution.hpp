#pragma once
#include <cstdint>
#include <string>

#include "nanolance/dataset.hpp"

inline std::uint64_t roll_back(const std::string& path, std::uint64_t good_version) {
    std::uint64_t new_version = 0;
    std::string error;
    return nano_lance::dataset_restore(path, good_version, new_version, error) ? new_version : 0;
}
