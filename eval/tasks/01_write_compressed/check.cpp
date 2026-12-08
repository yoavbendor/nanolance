// SPDX-License-Identifier: Apache-2.0
#include "check.hpp"
#include "solution.hpp"

using namespace evalchk;

int main() {
    std::vector<Column> cols = {{"id", NANOARROW_TYPE_INT64}, {"text", NANOARROW_TYPE_STRING}};
    for (int i = 0; i < 20000; ++i) {
        cols[0].i64.push_back(i);
        cols[1].str.push_back("sensor " + std::to_string(i) + " reported status nominal, all channels ok, temperature within limits");
    }
    const auto dir = temp_dir("t01");
    CHECK(write_reference(dir / "plain.lance", cols));  // the same rows, no compression

    ArrowArray a{};
    ArrowSchema s{};
    make_batch(cols, &a, &s);
    CHECK(write_dataset((dir / "out.lance").string(), &a, &s));
    release(a, s);

    Table t;
    CHECK(read_table(dir / "out.lance", t));
    CHECK_EQ(t.rows, std::size_t(20000));
    const int id = column_index(t, "id"), text = column_index(t, "text");
    CHECK(id >= 0 && text >= 0);
    if (id >= 0 && text >= 0 && t.rows == 20000) {
        CHECK_EQ(t.i64[id][12345], std::int64_t(12345));
        CHECK_EQ(t.str[text][12345], cols[1].str[12345]);
    }
    const auto plain = dir_bytes(dir / "plain.lance"), packed = dir_bytes(dir / "out.lance");
    std::printf("bytes: plain %ju, solution %ju\n", plain, packed);
    CHECK(packed * 2 < plain);  // compression must at least halve this column
    std::filesystem::remove_all(dir);
    return finish();
}
