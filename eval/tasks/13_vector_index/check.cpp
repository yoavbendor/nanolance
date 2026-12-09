// SPDX-License-Identifier: Apache-2.0
#include <algorithm>
#include <set>

#include "check.hpp"
#include "nanolance/scalar_index.hpp"
#include "solution.hpp"

using namespace evalchk;

int main() {
    const auto dir = temp_dir("t13");
    const auto path = dir / "ds.lance";
    constexpr int n = 4000, dim = 32;
    std::vector<Column> cols = {{"id", NANOARROW_TYPE_INT64}, {"emb", NANOARROW_TYPE_FIXED_SIZE_LIST, dim}};
    std::mt19937 rng(5);
    std::normal_distribution<float> g(0.0F, 1.0F);
    for (int i = 0; i < n; ++i) {
        cols[0].i64.push_back(i * 2 + 1);
        for (int d = 0; d < dim; ++d) cols[1].floats.push_back(g(rng));
    }
    CHECK(write_reference(path, cols));
    CHECK(build_vector_index(path.string()));
    std::vector<nano_lance::IndexInfo> indices;
    std::string error;
    CHECK(nano_lance::dataset_list_indices(path, false, 0, indices, error));
    bool vector_on_emb = false;
    for (const auto& ix : indices) {
        std::printf("index %s type %s\n", ix.name.c_str(), ix.type.c_str());
        vector_on_emb = vector_on_emb || (ix.fields == std::vector<std::string>{"emb"});
    }
    CHECK(vector_on_emb);
    int found = 0;
    for (int q = 0; q < 5; ++q) {
        std::vector<float> query(dim);
        for (auto& x : query) x = g(rng);
        std::vector<std::pair<double, std::int64_t>> all;
        for (int i = 0; i < n; ++i) {
            double d2 = 0;
            for (int d = 0; d < dim; ++d) {
                const double x = cols[1].floats[std::size_t(i * dim + d)] - query[std::size_t(d)];
                d2 += x * x;
            }
            all.emplace_back(d2, cols[0].i64[std::size_t(i)]);
        }
        std::sort(all.begin(), all.end());
        std::set<std::int64_t> truth;
        for (int i = 0; i < 10; ++i) truth.insert(all[std::size_t(i)].second);
        const auto got = ann_ids(path.string(), query, 10);
        CHECK_EQ(got.size(), std::size_t(10));
        for (auto id : got) found += int(truth.count(id));
    }
    std::printf("recall@10: %d of 50\n", found);
    CHECK(found >= 35);
    std::filesystem::remove_all(dir);
    return finish();
}
