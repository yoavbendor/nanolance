// SPDX-License-Identifier: Apache-2.0
#include <algorithm>

#include "check.hpp"
#include "solution.hpp"

using namespace evalchk;

int main() {
    const auto dir = temp_dir("t08");
    const auto path = dir / "ds.lance";
    std::vector<Column> cols = {{"id", NANOARROW_TYPE_INT64}, {"emb", NANOARROW_TYPE_FIXED_SIZE_LIST, 4}};
    std::mt19937 rng(11);
    std::uniform_real_distribution<float> u(-1.0F, 1.0F);
    const int n = 3000;
    for (int i = 0; i < n; ++i) {
        cols[0].i64.push_back(100000 + i * 7);
        for (int d = 0; d < 4; ++d) cols[1].floats.push_back(u(rng));
    }
    CHECK(write_reference(path, cols));
    const std::vector<float> q = {0.25F, -0.5F, 0.125F, 0.75F};
    std::vector<std::pair<double, std::int64_t>> all;
    for (int i = 0; i < n; ++i) {
        double d2 = 0;
        for (int d = 0; d < 4; ++d) {
            const double x = cols[1].floats[std::size_t(i * 4 + d)] - q[std::size_t(d)];
            d2 += x * x;
        }
        all.emplace_back(d2, cols[0].i64[std::size_t(i)]);
    }
    std::sort(all.begin(), all.end());
    std::vector<std::int64_t> expect;
    for (int i = 0; i < 10; ++i) expect.push_back(all[std::size_t(i)].second);
    const auto got = nearest_ids(path.string(), q, 10);
    CHECK(got == expect);
    if (got != expect && !got.empty()) std::printf("note: first id got %lld, expected %lld\n",
                                                   (long long)got[0], (long long)expect[0]);
    CHECK(nearest_ids((dir / "missing.lance").string(), q, 3).empty());
    std::filesystem::remove_all(dir);
    return finish();
}
