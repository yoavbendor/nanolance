// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Yoav Bendor
//
// What a read returns, owned, and its columns by name.
//
// Every reader call (lance_dataset_scan, lance_dataset_take_rows, lance_table_read_dataset, ...) fills one
// ArrowSchema and a vector of struct batches. ReadResult holds both and releases them; pass its `schema` and
// `batches` to the call. The columns are the struct's children in the dataset's schema order (not the order a
// projection names them), so get them by name:
//
//     nano_lance::ReadResult r;
//     if (!nano_lance::lance_dataset_scan(path, request, r.schema, r.batches, error)) ...
//     std::vector<std::int64_t> ids;
//     if (!r.int64_column("id", ids, error)) ...
#pragma once

#include <nanoarrow/nanoarrow.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace nano_lance {

/// One read's schema and batches, released by the destructor (or reset()). Move-only.
class ReadResult {
public:
    ArrowSchema schema{};
    std::vector<ArrowArray> batches;

    ReadResult() = default;
    ~ReadResult();
    ReadResult(ReadResult&& other) noexcept;
    ReadResult& operator=(ReadResult&& other) noexcept;
    ReadResult(const ReadResult&) = delete;
    ReadResult& operator=(const ReadResult&) = delete;

    /// Releases the schema and every batch; the result is empty again and can be filled by another read.
    void reset();

    /// Rows over every batch.
    std::size_t num_rows() const;

    /// The position of a top-level column in schema.children and in every batch, or -1.
    int column_index(std::string_view name) const;

    /// The values of one top-level column over every batch, in row order, appended to `out`.
    /// int64_column takes any integer column (a uint64 above INT64_MAX fails); double_column float and double;
    /// string_column string and binary, large or not. A null fails the call unless `nulls` is given: then
    /// (*nulls)[i] is true for each null and its value is 0 or empty. False, with `error` set, for an unknown
    /// name or a column of another type.
    bool int64_column(std::string_view name, std::vector<std::int64_t>& out, std::string& error,
                      std::vector<bool>* nulls = nullptr) const;
    bool double_column(std::string_view name, std::vector<double>& out, std::string& error,
                       std::vector<bool>* nulls = nullptr) const;
    bool string_column(std::string_view name, std::vector<std::string>& out, std::string& error,
                       std::vector<bool>* nulls = nullptr) const;
};

}  // namespace nano_lance
