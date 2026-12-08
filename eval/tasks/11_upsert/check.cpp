// SPDX-License-Identifier: Apache-2.0
#include <map>

#include "check.hpp"
#include "nanolance/dataset.hpp"
#include "solution.hpp"

using namespace evalchk;

int main() {
    const auto dir = temp_dir("t11");
    const auto path = dir / "ds.lance";
    std::vector<Column> base = {{"id", NANOARROW_TYPE_INT64}, {"value", NANOARROW_TYPE_STRING}};
    for (int i = 0; i < 100; ++i) {
        base[0].i64.push_back(i);
        base[1].str.push_back("old-" + std::to_string(i));
    }
    CHECK(write_reference(path, base));
    std::vector<Column> change = {{"id", NANOARROW_TYPE_INT64}, {"value", NANOARROW_TYPE_STRING}};
    for (int i = 90; i < 110; ++i) {  // 90..99 exist, 100..109 are new
        change[0].i64.push_back(i);
        change[1].str.push_back("new-" + std::to_string(i));
    }
    ArrowArray a{};
    ArrowSchema s{};
    make_batch(change, &a, &s);
    std::uint64_t inserted = 0, updated = 0;
    CHECK(upsert(path.string(), &a, &s, inserted, updated));
    release(a, s);
    CHECK_EQ(inserted, std::uint64_t(10));
    CHECK_EQ(updated, std::uint64_t(10));
    std::uint64_t latest = 0;
    std::string error;
    CHECK(nano_lance::dataset_latest_version(path, latest, error));
    CHECK_EQ(latest, std::uint64_t(2));  // one commit
    Table t;
    CHECK(read_table(path, t));
    CHECK_EQ(t.rows, std::size_t(110));
    const int id = column_index(t, "id"), value = column_index(t, "value");
    if (id >= 0 && value >= 0 && t.rows == 110) {
        std::map<std::int64_t, std::string> by_id;
        for (std::size_t r = 0; r < t.rows; ++r) by_id[t.i64[std::size_t(id)][r]] = t.str[std::size_t(value)][r];
        CHECK_EQ(by_id.size(), std::size_t(110));
        CHECK_EQ(by_id[5], std::string("old-5"));
        CHECK_EQ(by_id[95], std::string("new-95"));
        CHECK_EQ(by_id[105], std::string("new-105"));
    }
    std::filesystem::remove_all(dir);
    return finish();
}
