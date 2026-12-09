// SPDX-License-Identifier: Apache-2.0
#include "check.hpp"
#include "nanolance/dataset.hpp"
#include "solution.hpp"

using namespace evalchk;

int main() {
    std::vector<Column> a = {{"id", NANOARROW_TYPE_INT64}}, b = {{"id", NANOARROW_TYPE_INT64}};
    for (int i = 0; i < 300; ++i) a[0].i64.push_back(i);
    for (int i = 300; i < 500; ++i) b[0].i64.push_back(i);
    ArrowArray aa{}, ba{};
    ArrowSchema as{}, bs{};
    make_batch(a, &aa, &as);
    make_batch(b, &ba, &bs);
    const auto dir = temp_dir("t02");
    const auto path = dir / "ds.lance";
    CHECK(write_two_versions(path.string(), &aa, &as, &ba, &bs));
    release(aa, as);
    release(ba, bs);

    std::uint64_t latest = 0;
    std::string error;
    CHECK(nano_lance::dataset_latest_version(path, latest, error));
    CHECK_EQ(latest, std::uint64_t(2));
    Table v1, v2;
    CHECK(read_table(path, v1, 1));
    CHECK(read_table(path, v2, 2));
    CHECK_EQ(v1.rows, std::size_t(300));
    CHECK_EQ(v2.rows, std::size_t(500));
    if (v2.rows == 500 && column_index(v2, "id") == 0) {
        std::int64_t sum = 0;
        for (auto v : v2.i64[0]) sum += v;
        CHECK_EQ(sum, std::int64_t(499 * 500 / 2));
    }
    std::filesystem::remove_all(dir);
    return finish();
}
