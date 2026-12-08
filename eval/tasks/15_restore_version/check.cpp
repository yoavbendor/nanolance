// SPDX-License-Identifier: Apache-2.0
#include "check.hpp"
#include "nanolance/dataset.hpp"
#include "nanolance/dataset_ops.hpp"
#include "solution.hpp"

using namespace evalchk;

int main() {
    const auto dir = temp_dir("t15");
    const auto path = dir / "ds.lance";
    std::vector<Column> good = {{"id", NANOARROW_TYPE_INT64}}, bad = {{"id", NANOARROW_TYPE_INT64}};
    for (int i = 0; i < 50; ++i) good[0].i64.push_back(i);
    for (int i = 0; i < 30; ++i) bad[0].i64.push_back(-1);
    CHECK(write_reference(path, good));       // version 1
    CHECK(write_reference(path, bad, true));  // version 2
    std::uint64_t deleted = 0, version = 0;
    std::string error;
    CHECK(nano_lance::dataset_delete(path, "id < 20 AND id >= 0", deleted, version, error));  // version 3
    CHECK_EQ(roll_back(path.string(), 1), std::uint64_t(4));
    std::uint64_t latest = 0;
    CHECK(nano_lance::dataset_latest_version(path, latest, error));
    CHECK_EQ(latest, std::uint64_t(4));
    Table now, v3;
    CHECK(read_table(path, now));
    CHECK_EQ(now.rows, std::size_t(50));
    if (now.rows == 50 && column_index(now, "id") == 0) CHECK_EQ(now.i64[0][7], std::int64_t(7));
    CHECK(read_table(path, v3, 3));
    CHECK_EQ(v3.rows, std::size_t(60));
    std::filesystem::remove_all(dir);
    return finish();
}
