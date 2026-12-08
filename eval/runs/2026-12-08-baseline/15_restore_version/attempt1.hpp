#pragma once
#include "nanolance/dataset.hpp"
#include <cstdint>
#include <string>

inline std::uint64_t roll_back(const std::string& path, std::uint64_t good_version) {
    std::uint64_t nv = 0;
    std::string err;
    if (!nano_lance::dataset_restore(path, good_version, nv, err)) return 0;
    return nv;
}
