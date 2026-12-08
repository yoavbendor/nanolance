// SPDX-License-Identifier: Apache-2.0
#include "check.hpp"
#include "nanolance/dataset_ops.hpp"
#include "solution.hpp"

using namespace evalchk;

int main() {
    const auto dir = temp_dir("t05");
    const auto path = dir / "ds.lance";
    std::vector<Column> a = {{"id", NANOARROW_TYPE_INT64}}, b = {{"id", NANOARROW_TYPE_INT64}};
    for (int i = 0; i < 40; ++i) a[0].i64.push_back(i);
    for (int i = 40; i < 65; ++i) b[0].i64.push_back(i);
    CHECK(write_reference(path, a));        // version 1: 40 rows
    CHECK(write_reference(path, b, true));  // version 2: 65 rows
    std::uint64_t deleted = 0, version = 0;
    std::string error;
    CHECK(nano_lance::dataset_delete(path, "id < 10", deleted, version, error));  // version 3: 55 rows
    CHECK_EQ(version, std::uint64_t(3));
    CHECK_EQ(rows_at_version(path.string(), 1), std::uint64_t(40));
    CHECK_EQ(rows_at_version(path.string(), 2), std::uint64_t(65));
    CHECK_EQ(rows_at_version(path.string(), 3), std::uint64_t(55));
    CHECK_EQ(rows_at_version(path.string(), 9), std::uint64_t(0));
    std::filesystem::remove_all(dir);
    return finish();
}
