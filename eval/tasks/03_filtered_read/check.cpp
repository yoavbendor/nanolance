// SPDX-License-Identifier: Apache-2.0
#include "check.hpp"
#include "solution.hpp"

using namespace evalchk;

int main() {
    std::vector<Column> cols = {{"id", NANOARROW_TYPE_INT64}, {"score", NANOARROW_TYPE_DOUBLE},
                                {"note", NANOARROW_TYPE_STRING}};
    std::vector<std::int64_t> expect;
    for (int i = 0; i < 5000; ++i) {
        const double score = double((i * 37) % 1000) / 10.0;  // 0.0 .. 99.9
        cols[0].i64.push_back(10000 + i);
        cols[1].f64.push_back(score);
        cols[2].str.push_back("row " + std::to_string(i));
        if (score > 87.5) expect.push_back(10000 + i);
    }
    const auto dir = temp_dir("t03");
    CHECK(write_reference(dir / "ds.lance", cols));
    CHECK(ids_with_score_above((dir / "ds.lance").string(), 87.5) == expect);
    CHECK(ids_with_score_above((dir / "ds.lance").string(), 1000.0).empty());
    CHECK(ids_with_score_above((dir / "missing.lance").string(), 1.0).empty());
    std::filesystem::remove_all(dir);
    return finish();
}
