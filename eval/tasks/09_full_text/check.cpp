// SPDX-License-Identifier: Apache-2.0
#include <algorithm>

#include "check.hpp"
#include "nanolance/scalar_index.hpp"
#include "solution.hpp"

using namespace evalchk;

int main() {
    const auto dir = temp_dir("t09");
    const auto path = dir / "ds.lance";
    const char* subjects[] = {"the falcon", "a heron", "the old fox", "a quiet river", "the harbor crane"};
    const char* verbs[] = {"watched", "crossed", "circled", "followed", "ignored"};
    const char* objects[] = {"the valley", "a distant falcon", "the morning tide", "an empty road", "the reeds"};
    std::vector<Column> cols = {{"id", NANOARROW_TYPE_INT64}, {"text", NANOARROW_TYPE_STRING}};
    std::vector<std::int64_t> expect;
    for (int i = 0; i < 500; ++i) {
        const int s = i % 5, v = (i / 5) % 5, o = (i / 25) % 5;
        const std::string text = std::string(subjects[s]) + " " + verbs[v] + " " + objects[o] + ".";
        cols[0].i64.push_back(i + 1);
        cols[1].str.push_back(text);
        if (s == 0 || o == 1) expect.push_back(i + 1);  // the rows that contain "falcon"
    }
    CHECK(write_reference(path, cols));
    CHECK(ids_matching(path.string(), "falcon") == expect);
    std::vector<nano_lance::IndexInfo> indices;
    std::string error;
    CHECK(nano_lance::dataset_list_indices(path, false, 0, indices, error));
    bool inverted = false;
    for (const auto& ix : indices) inverted = inverted || (ix.type == "Inverted" && ix.fields == std::vector<std::string>{"text"});
    CHECK(inverted);
    std::filesystem::remove_all(dir);
    return finish();
}
