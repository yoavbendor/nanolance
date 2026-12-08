#pragma once
#include <cstdint>
#include <string>
#include <filesystem>
#include "nanolance/dataset_ops.hpp"

inline bool compact(const std::string& path) {
    nano_lance::CompactionOptions options;
    options.target_rows_per_fragment = 1ULL << 40;
    options.materialize_deletions = true;
    options.materialize_deletions_threshold = 0.0;
    nano_lance::CompactionMetrics metrics;
    std::uint64_t new_version = 0;
    std::string error;
    return nano_lance::dataset_compact_files(std::filesystem::path(path), options, metrics, new_version, error);
}
