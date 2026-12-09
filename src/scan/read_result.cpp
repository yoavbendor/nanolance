// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Yoav Bendor
//
// ReadResult: ownership of a read's schema and batches, and its columns by name.

#include "nanolance/read_result.hpp"

#include <limits>
#include <utility>

namespace nano_lance {
namespace {

enum class Kind { integer, floating, text };

bool kind_accepts(Kind kind, ArrowType type) {
    struct Accepted {
        ArrowType type;
        Kind kind;
    };
    static constexpr Accepted accepted[] = {
        {NANOARROW_TYPE_INT8, Kind::integer},        {NANOARROW_TYPE_INT16, Kind::integer},
        {NANOARROW_TYPE_INT32, Kind::integer},       {NANOARROW_TYPE_INT64, Kind::integer},
        {NANOARROW_TYPE_UINT8, Kind::integer},       {NANOARROW_TYPE_UINT16, Kind::integer},
        {NANOARROW_TYPE_UINT32, Kind::integer},      {NANOARROW_TYPE_UINT64, Kind::integer},
        {NANOARROW_TYPE_HALF_FLOAT, Kind::floating}, {NANOARROW_TYPE_FLOAT, Kind::floating},
        {NANOARROW_TYPE_DOUBLE, Kind::floating},     {NANOARROW_TYPE_STRING, Kind::text},
        {NANOARROW_TYPE_LARGE_STRING, Kind::text},   {NANOARROW_TYPE_BINARY, Kind::text},
        {NANOARROW_TYPE_LARGE_BINARY, Kind::text},
    };
    for (const Accepted& a : accepted) {
        if (a.type == type) {
            return a.kind == kind;
        }
    }
    return false;
}

const char* kind_name(Kind kind) {
    switch (kind) {
        case Kind::integer:
            return "an integer";
        case Kind::floating:
            return "a floating-point";
        case Kind::text:
            return "a string or binary";
    }
    return "";
}

// The column `name` of `r`, checked to be of `kind`: its index, and its type. False with `error` set.
bool find_column(const ReadResult& r, std::string_view name, Kind kind, int& index, ArrowType& type,
                 std::string& error) {
    index = r.column_index(name);
    if (index < 0) {
        error = "no column named '" + std::string(name) + "' in the result";
        return false;
    }
    ArrowSchemaView view;
    ArrowError arrow_error;
    if (ArrowSchemaViewInit(&view, r.schema.children[index], &arrow_error) != NANOARROW_OK) {
        error = "column '" + std::string(name) + "': " + arrow_error.message;
        return false;
    }
    type = view.type;
    if (!kind_accepts(kind, type)) {
        error = "column '" + std::string(name) + "' is " + ArrowTypeString(type) + ", not " + kind_name(kind) +
                " column";
        return false;
    }
    return true;
}

// Calls `value(child_view, row)` for every row of column `name` over every batch; handles nulls per `nulls`.
// `row` already includes the batch's own offset. `empty` is appended for a null.
template <typename T, typename Value>
bool each_value(const ReadResult& r, std::string_view name, Kind kind, std::vector<T>& out, std::string& error,
                std::vector<bool>* nulls, const T& empty, Value&& value) {
    int index = -1;
    ArrowType type = NANOARROW_TYPE_UNINITIALIZED;
    if (!find_column(r, name, kind, index, type, error)) {
        return false;
    }
    ArrowArrayView view;
    ArrowError arrow_error;
    if (ArrowArrayViewInitFromSchema(&view, r.schema.children[index], &arrow_error) != NANOARROW_OK) {
        error = "column '" + std::string(name) + "': " + arrow_error.message;
        return false;
    }
    bool ok = true;
    for (const ArrowArray& batch : r.batches) {
        if (ArrowArrayViewSetArray(&view, batch.children[index], &arrow_error) != NANOARROW_OK) {
            error = "column '" + std::string(name) + "': " + arrow_error.message;
            ok = false;
            break;
        }
        for (std::int64_t i = 0; ok && i < batch.length; ++i) {
            const std::int64_t row = batch.offset + i;
            const bool is_null = ArrowArrayViewIsNull(&view, row);
            if (is_null && !nulls) {
                error = "column '" + std::string(name) + "' has a null at row " + std::to_string(out.size()) +
                        "; pass `nulls` to accept them";
                ok = false;
            } else if (nulls) {
                nulls->push_back(is_null);
            }
            if (ok) {
                ok = is_null ? (out.push_back(empty), true) : value(view, row, type, out);
            }
        }
        if (!ok) {
            break;
        }
    }
    ArrowArrayViewReset(&view);
    return ok;
}

}  // namespace

ReadResult::~ReadResult() { reset(); }

ReadResult::ReadResult(ReadResult&& other) noexcept
    : schema(other.schema), batches(std::move(other.batches)) {
    other.schema.release = nullptr;
    other.batches.clear();
}

ReadResult& ReadResult::operator=(ReadResult&& other) noexcept {
    if (this != &other) {
        reset();
        schema = other.schema;
        batches = std::move(other.batches);
        other.schema.release = nullptr;
        other.batches.clear();
    }
    return *this;
}

void ReadResult::reset() {
    for (ArrowArray& batch : batches) {
        if (batch.release) {
            batch.release(&batch);
        }
    }
    batches.clear();
    if (schema.release) {
        schema.release(&schema);
    }
    schema = ArrowSchema{};
}

std::size_t ReadResult::num_rows() const {
    std::size_t n = 0;
    for (const ArrowArray& batch : batches) {
        n += static_cast<std::size_t>(batch.length);
    }
    return n;
}

int ReadResult::column_index(std::string_view name) const {
    if (!schema.release) {
        return -1;
    }
    for (std::int64_t i = 0; i < schema.n_children; ++i) {
        if (schema.children[i]->name && name == schema.children[i]->name) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

bool ReadResult::int64_column(std::string_view name, std::vector<std::int64_t>& out, std::string& error,
                              std::vector<bool>* nulls) const {
    return each_value(*this, name, Kind::integer, out, error, nulls, std::int64_t{0},
                      [&](const ArrowArrayView& view, std::int64_t row, ArrowType type, std::vector<std::int64_t>& o) {
                          if (type == NANOARROW_TYPE_UINT64) {
                              const std::uint64_t u = ArrowArrayViewGetUIntUnsafe(&view, row);
                              if (u > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
                                  error = "column '" + std::string(name) + "' holds " + std::to_string(u) +
                                          ", more than an int64 holds";
                                  return false;
                              }
                          }
                          o.push_back(ArrowArrayViewGetIntUnsafe(&view, row));
                          return true;
                      });
}

bool ReadResult::double_column(std::string_view name, std::vector<double>& out, std::string& error,
                               std::vector<bool>* nulls) const {
    return each_value(*this, name, Kind::floating, out, error, nulls, 0.0,
                      [](const ArrowArrayView& view, std::int64_t row, ArrowType, std::vector<double>& o) {
                          o.push_back(ArrowArrayViewGetDoubleUnsafe(&view, row));
                          return true;
                      });
}

bool ReadResult::string_column(std::string_view name, std::vector<std::string>& out, std::string& error,
                               std::vector<bool>* nulls) const {
    return each_value(*this, name, Kind::text, out, error, nulls, std::string(),
                      [](const ArrowArrayView& view, std::int64_t row, ArrowType, std::vector<std::string>& o) {
                          const ArrowStringView s = ArrowArrayViewGetStringUnsafe(&view, row);
                          o.emplace_back(s.data, static_cast<std::size_t>(s.size_bytes));
                          return true;
                      });
}

}  // namespace nano_lance
