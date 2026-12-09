// SPDX-License-Identifier: Apache-2.0
// Scalar index: look users up by id in a table of 200k rows. A BTREE index on `id` makes the same
// filtered scan answer from the index; the result is the same with and without it, which this
// example checks, along with what the index list says.
//
// Run: ctest --test-dir build -R nano_lance_example_task_scalar_index --output-on-failure

#include "example.hpp"
#include "nanolance/lance_table_reader.hpp"
#include "nanolance/scalar_index.hpp"
#include "nanolance/typed_writer.hpp"

#include <span>
#include <string_view>

namespace tw = nano_lance::typed;
using Users = tw::schema<tw::column<std::int64_t, "id">, tw::column<std::string_view, "email">>;

static std::vector<std::string> lookup(const std::filesystem::path& path, std::int64_t id, bool use_index) {
    const std::vector<std::string> columns = {"email"};
    const std::string filter = "id = " + std::to_string(id);
    nano_lance::LanceScanRequest request;
    request.columns = &columns;
    request.filter = &filter;
    request.use_scalar_index = use_index;
    nano_lance::ReadResult r;
    std::string error;
    if (!nano_lance::lance_dataset_scan(path, request, r.schema, r.batches, error)) return {};
    return example::strings(r, "email");
}

int main() {
    example::ScratchDir dir("nanolance_example_scalar_index");
    const auto path = dir.path / "users.lance";
    std::vector<std::int64_t> ids;
    std::vector<std::string> emails;
    for (std::int64_t i = 0; i < 200000; ++i) {
        ids.push_back(i * 7919 % 1000003);  // unique, not in order
        emails.push_back("user" + std::to_string(ids.back()) + "@example.com");
    }
    std::vector<std::string_view> email_views(emails.begin(), emails.end());
    {
        tw::writer<Users> w(path.c_str());
        if (!w.write_batch(std::span(ids), std::span(email_views)) || !w.commit())
            return example::fail("write", w.last_error());
    }

    std::uint64_t version = 0;
    std::string error;
    if (!nano_lance::dataset_create_scalar_index(path, "id", nano_lance::ScalarIndexType::BTree, {}, version, error))
        return example::fail("create index", error);
    std::vector<nano_lance::IndexInfo> indices;
    if (!nano_lance::dataset_list_indices(path, false, 0, indices, error) || indices.size() != 1)
        return example::fail("list indices", error);

    for (std::int64_t id : {ids[0], ids[123456], ids[199999]}) {
        const auto with = lookup(path, id, true), without = lookup(path, id, false);
        if (with.size() != 1 || with != without || with[0] != "user" + std::to_string(id) + "@example.com")
            return example::fail("lookup of id " + std::to_string(id));
    }
    if (!lookup(path, -1, true).empty()) return example::fail("a missing id should find nothing");
    std::printf("index %s (%s) on id; 3 lookups agree with a full scan\n", indices[0].name.c_str(),
                indices[0].type.c_str());
    return 0;
}
