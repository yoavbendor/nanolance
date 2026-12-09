// SPDX-License-Identifier: Apache-2.0
#include "check.hpp"
#include "solution.hpp"

using namespace evalchk;

namespace {
std::filesystem::path only_data_file(const std::filesystem::path& ds) {
    for (const auto& e : std::filesystem::directory_iterator(ds / "data"))
        if (e.path().extension() == ".lance") return e.path();
    return {};
}
}  // namespace

int main() {
    const auto dir = temp_dir("t10");
    std::vector<Column> cols = {{"id", NANOARROW_TYPE_INT64}, {"text", NANOARROW_TYPE_STRING}};
    for (int i = 0; i < 4000; ++i) {
        cols[0].i64.push_back(i);
        cols[1].str.push_back("value " + std::to_string(i * 31));
    }
    for (const char* name : {"good.lance", "truncated.lance", "garbage.lance"})
        CHECK(write_reference(dir / name, cols));

    std::uint64_t rows = 0;
    std::string error;
    CHECK(count_rows_safely((dir / "good.lance").string(), rows, error));
    CHECK_EQ(rows, std::uint64_t(4000));

    const auto cut = only_data_file(dir / "truncated.lance");
    std::filesystem::resize_file(cut, std::filesystem::file_size(cut) / 2);
    error.clear();
    CHECK(!count_rows_safely((dir / "truncated.lance").string(), rows, error));
    CHECK(!error.empty());

    const auto bad = only_data_file(dir / "garbage.lance");
    {
        std::fstream f(bad, std::ios::in | std::ios::out | std::ios::binary);
        f.seekp(-48, std::ios::end);  // the footer: offsets and sizes a reader must not trust
        const char junk[48] = {'\x7f', '\x7f', '\x7f', '\x7f', '\xff', '\xff', '\xff', '\xff'};
        f.write(junk, sizeof junk);
    }
    error.clear();
    CHECK(!count_rows_safely((dir / "garbage.lance").string(), rows, error));
    CHECK(!error.empty());
    std::filesystem::remove_all(dir);
    return finish();
}
