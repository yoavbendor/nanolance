// SPDX-License-Identifier: Apache-2.0
#include <cmath>

#include "check.hpp"
#include "nanolance/dataset.hpp"
#include "solution.hpp"

using namespace evalchk;

int main() {
    const auto dir = temp_dir("t14");
    const auto path = dir / "ds.lance";
    std::vector<Column> cols = {{"sku", NANOARROW_TYPE_STRING}, {"price", NANOARROW_TYPE_DOUBLE},
                                {"qty", NANOARROW_TYPE_INT64}};
    for (int i = 0; i < 700; ++i) {
        cols[0].str.push_back("sku-" + std::to_string(i));
        cols[1].f64.push_back(0.25 * (i % 40) + 1.5);
        cols[2].i64.push_back(i % 9);
    }
    CHECK(write_reference(path, cols));
    CHECK(add_total(path.string()));
    std::uint64_t latest = 0;
    std::string error;
    CHECK(nano_lance::dataset_latest_version(path, latest, error));
    CHECK_EQ(latest, std::uint64_t(2));
    Table t;
    CHECK(read_table(path, t));
    CHECK_EQ(t.rows, std::size_t(700));
    const int total = column_index(t, "total"), sku = column_index(t, "sku");
    CHECK(total >= 0 && sku >= 0);
    if (total >= 0 && t.rows == 700) {
        const auto& v = t.f64[std::size_t(total)].empty() ? std::vector<double>() : t.f64[std::size_t(total)];
        std::vector<double> got = v;
        if (got.empty())  // an integer total is fine too when every value is whole
            for (auto x : t.i64[std::size_t(total)]) got.push_back(double(x));
        CHECK_EQ(got.size(), std::size_t(700));
        bool all_right = got.size() == 700;
        for (std::size_t r = 0; all_right && r < 700; ++r)
            all_right = std::fabs(got[r] - cols[1].f64[r] * double(cols[2].i64[r])) < 1e-9;
        CHECK(all_right);
        CHECK_EQ(t.str[std::size_t(sku)][123], std::string("sku-123"));
    }
    std::filesystem::remove_all(dir);
    return finish();
}
