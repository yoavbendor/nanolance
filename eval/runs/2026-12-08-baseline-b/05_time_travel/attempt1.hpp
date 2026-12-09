#pragma once
#include "nanolance/dataset.hpp"
#include <cstdint>
#include <string>

inline std::uint64_t rows_at_version(const std::string& path, std::uint64_t version) {
    try {
        nano_lance::DatasetInfo info;
        std::string error;
        if (!nano_lance::dataset_info(path, true, version, info, error)) return 0;
        return info.num_rows();
    } catch (...) {
        return 0;
    }
}
