// SPDX-License-Identifier: Apache-2.0
#include "check.hpp"
#include "nanolance/dataset.hpp"
#include "solution.hpp"

using namespace evalchk;

int main() {
    const auto dir = temp_dir("t06");
    const auto path = dir / "ds.lance";
    std::vector<Column> cols = {{"id", NANOARROW_TYPE_INT64}, {"name", NANOARROW_TYPE_STRING}};
    for (int i = 0; i < 101; ++i) {
        cols[0].i64.push_back(i);
        cols[1].str.push_back("n" + std::to_string(i));
    }
    CHECK(write_reference(path, cols));
    CHECK_EQ(delete_even_ids(path.string()), std::uint64_t(51));
    std::uint64_t latest = 0;
    std::string error;
    CHECK(nano_lance::dataset_latest_version(path, latest, error));
    CHECK_EQ(latest, std::uint64_t(2));
    Table t;
    CHECK(read_table(path, t));
    CHECK_EQ(t.rows, std::size_t(50));
    const int id = column_index(t, "id");
    bool all_odd = id >= 0;
    if (id >= 0)
        for (auto v : t.i64[std::size_t(id)]) all_odd = all_odd && v % 2 == 1;
    CHECK(all_odd);
    Table v1;
    CHECK(read_table(path, v1, 1));
    CHECK_EQ(v1.rows, std::size_t(101));  // the old version still has every row
    std::filesystem::remove_all(dir);
    return finish();
}
