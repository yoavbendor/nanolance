// SPDX-License-Identifier: Apache-2.0
// Small helpers the task examples share: a scratch directory, a failure message, and a read's
// result that releases itself. Each example is otherwise complete; copy these with it.
#pragma once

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

// The result of a read: one schema and the batches, released when it goes out of scope. Each batch is
// a struct array whose children are the projected columns in the dataset's schema order -- not the
// order of `columns` -- so look a column up by name with column().
struct Result {
    ArrowSchema schema{};
    std::vector<ArrowArray> batches;

    Result() = default;
    Result(const Result&) = delete;
    Result& operator=(const Result&) = delete;
    ~Result() { clear(); }
    void clear() {
        for (ArrowArray& b : batches)
            if (b.release) b.release(&b);
        batches.clear();
        if (schema.release) schema.release(&schema);
    }

    std::size_t rows() const {
        std::size_t n = 0;
        for (const ArrowArray& b : batches) n += std::size_t(b.length);
        return n;
    }
    // The position of a column in schema.children (and in every batch), or -1.
    int column(const std::string& name) const {
        for (std::int64_t i = 0; i < schema.n_children; ++i)
            if (name == schema.children[i]->name) return int(i);
        return -1;
    }
    // A column of every batch, by name, as integers or as text.
    std::vector<std::int64_t> ints(const std::string& name) const {
        std::vector<std::int64_t> out;
        each(column(name), [&](const ArrowArrayView& v, std::int64_t i) { out.push_back(ArrowArrayViewGetIntUnsafe(&v, i)); });
        return out;
    }
    std::vector<std::string> strings(const std::string& name) const {
        std::vector<std::string> out;
        each(column(name), [&](const ArrowArrayView& v, std::int64_t i) {
            const ArrowStringView s = ArrowArrayViewGetStringUnsafe(&v, i);
            out.emplace_back(s.data, std::size_t(s.size_bytes));
        });
        return out;
    }

private:
    template <typename F>
    void each(int child, F&& f) const {
        if (child < 0) return;
        for (const ArrowArray& batch : batches) {
            ArrowArrayView view;
            if (ArrowArrayViewInitFromSchema(&view, schema.children[child], nullptr) == NANOARROW_OK &&
                ArrowArrayViewSetArray(&view, batch.children[child], nullptr) == NANOARROW_OK)
                for (std::int64_t i = 0; i < batch.length; ++i) f(view, i);
            ArrowArrayViewReset(&view);
        }
    }
};

inline std::uint64_t dir_bytes(const std::filesystem::path& dir) {
    std::uint64_t n = 0;
    for (const auto& e : std::filesystem::recursive_directory_iterator(dir))
        if (e.is_regular_file()) n += e.file_size();
    return n;
}

}  // namespace example
