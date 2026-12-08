#pragma once
#include <string>

#include "nanolance/dataset_ops.hpp"

inline bool compact(const std::string& path) {
    nano_lance::CompactionOptions options;
    options.materialize_deletions = true;
    options.materialize_deletions_threshold = 0.0;  // any deleted row
    nano_lance::CompactionMetrics metrics;
    std::uint64_t version = 0;
    std::string error;
    return nano_lance::dataset_compact_files(path, options, metrics, version, error);
}
