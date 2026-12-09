// SPDX-License-Identifier: Apache-2.0
// Small helpers the task examples share: a scratch directory, a failure message, and a column of a
// nano_lance::ReadResult by name that reports its error. Each example is otherwise complete; copy these with it.
#pragma once

#include "nanolance/read_result.hpp"

#include <nanoarrow/nanoarrow.h>

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

namespace example {

// A fresh directory under the temp directory, removed at the end (also on an early return).
struct ScratchDir {
    std::filesystem::path path;
    explicit ScratchDir(const std::string& name) : path(std::filesystem::temp_directory_path() / name) {
        std::filesystem::remove_all(path);
        std::filesystem::create_directories(path);
    }
    ~ScratchDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

inline int fail(const std::string& what, const std::string& error = {}) {
    std::fprintf(stderr, "FAIL: %s%s%s\n", what.c_str(), error.empty() ? "" : ": ", error.c_str());
    return 1;
}

// A column of a read by name (nano_lance::ReadResult, read_result.hpp). On an error it says so and returns
// an empty column, which the example's own checks then report.
inline std::vector<std::int64_t> ints(const nano_lance::ReadResult& r, const char* name) {
    std::vector<std::int64_t> out;
    std::string error;
    if (!r.int64_column(name, out, error)) std::fprintf(stderr, "column %s: %s\n", name, error.c_str());
    return out;
}
inline std::vector<std::string> strings(const nano_lance::ReadResult& r, const char* name) {
    std::vector<std::string> out;
    std::string error;
    if (!r.string_column(name, out, error)) std::fprintf(stderr, "column %s: %s\n", name, error.c_str());
    return out;
}

inline std::uint64_t dir_bytes(const std::filesystem::path& dir) {
    std::uint64_t n = 0;
    for (const auto& e : std::filesystem::recursive_directory_iterator(dir))
        if (e.is_regular_file()) n += e.file_size();
    return n;
}

}  // namespace example
