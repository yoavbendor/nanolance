// SPDX-License-Identifier: Apache-2.0
#include "check.hpp"
#include "nanolance/dataset.hpp"
#include "nanolance/dataset_ops.hpp"
#include "solution.hpp"

using namespace evalchk;

int main() {
    const auto dir = temp_dir("t12");
    const auto path = dir / "ds.lance";
    for (int f = 0; f < 25; ++f) {
        std::vector<Column> cols = {{"id", NANOARROW_TYPE_INT64}};
        for (int i = 0; i < 40; ++i) cols[0].i64.push_back(f * 40 + i);
        CHECK(write_reference(path, cols, f > 0));
    }
    std::uint64_t deleted = 0, version = 0;
    std::string error;
    CHECK(nano_lance::dataset_delete(path, "id % 3 = 0", deleted, version, error));
    CHECK(compact(path.string()));
    nano_lance::DatasetInfo info;
    CHECK(nano_lance::dataset_info(path, false, 0, info, error));
    CHECK_EQ(info.fragments.size(), std::size_t(1));
    if (info.fragments.size() == 1) {
        CHECK_EQ(info.fragments[0].deleted_rows, std::uint64_t(0));
        CHECK(!info.fragments[0].has_deletion_file);
    }
    Table t;
    CHECK(read_table(path, t));
    CHECK_EQ(t.rows, std::size_t(1000 - 334));
    Table v25;
    CHECK(read_table(path, v25, 25));
    CHECK_EQ(v25.rows, std::size_t(1000));
    std::filesystem::remove_all(dir);
    return finish();
}
