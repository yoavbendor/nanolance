// SPDX-License-Identifier: Apache-2.0
#include "check.hpp"
#include "nanolance/scalar_index.hpp"
#include "solution.hpp"

using namespace evalchk;

int main() {
    const auto dir = temp_dir("t07");
    const auto path = dir / "ds.lance";
    std::vector<Column> cols = {{"id", NANOARROW_TYPE_INT64}, {"name", NANOARROW_TYPE_STRING}};
    for (int i = 0; i < 20000; ++i) {
        cols[0].i64.push_back(std::int64_t(i) * 3 + 1);
        cols[1].str.push_back("customer-" + std::to_string(i));
    }
    CHECK(write_reference(path, cols));
    std::string name;
    CHECK(index_and_lookup(path.string(), 3 * 4242 + 1, name));
    CHECK_EQ(name, std::string("customer-4242"));
    std::vector<nano_lance::IndexInfo> indices;
    std::string error;
    CHECK(nano_lance::dataset_list_indices(path, false, 0, indices, error));
    bool btree_on_id = false;
    for (const auto& ix : indices)
        btree_on_id = btree_on_id || (ix.type == "BTree" && ix.fields == std::vector<std::string>{"id"});
    CHECK(btree_on_id);
    std::string other;
    CHECK(!index_and_lookup(path.string(), 2, other));  // no row has id 2
    std::filesystem::remove_all(dir);
    return finish();
}
