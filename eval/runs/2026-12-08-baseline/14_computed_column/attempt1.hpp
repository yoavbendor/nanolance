#pragma once
#include <nanoarrow/nanoarrow.h>

#include <cstdint>
#include <string>

#include "nanolance/dataset_ops.hpp"

inline bool add_total(const std::string& path) {
    std::uint64_t v = 0;
    std::string error;
    return nano_lance::dataset_add_columns_sql(path, {{"total", "price * qty"}}, v, error);
}
