#pragma once
#include <cstdint>
#include <string>
#include "nanolance/dataset.hpp"

inline std::uint64_t roll_back(const std::string& path, std::uint64_t good_version) {
    std::uint64_t nv = 0;
    std::string error;
    if (!nano_lance::dataset_restore(path, good_version, nv, error)) return 0;
    return nv;
}
