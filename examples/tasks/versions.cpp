// SPDX-License-Identifier: Apache-2.0
// Versions: every commit is a version. Append a day of orders twice, tag the good state, then a bad
// delete; read the tagged version back (time travel), and roll the dataset back to it with a
// restore, which is itself a new version, so nothing in the history is lost.
//
// Run: ctest --test-dir build -R nano_lance_example_task_versions --output-on-failure

#include "example.hpp"
#include "nanolance/dataset.hpp"
#include "nanolance/dataset_ops.hpp"
#include "nanolance/dataset_refs.hpp"
#include "nanolance/lance_table_reader.hpp"
#include "nanolance/typed_writer.hpp"

#include <span>

namespace tw = nano_lance::typed;
using Orders = tw::schema<tw::column<std::int64_t, "order_id">, tw::column<double, "amount">>;

static bool append_orders(const std::filesystem::path& path, std::int64_t first, int n, bool append) {
    std::vector<std::int64_t> ids;
    std::vector<double> amounts;
    for (int i = 0; i < n; ++i) {
        ids.push_back(first + i);
        amounts.push_back(10.0 + i);
    }
    tw::writer<Orders> w(path.c_str(), {.append = append});
    return w.write_batch(std::span(ids), std::span(amounts)) && w.commit();
}

static std::size_t rows_at(const std::filesystem::path& path, std::uint64_t version) {
    nano_lance::LanceScanRequest request;
    request.has_version = version != 0;  // 0 here: the latest
    request.version = version;
    nano_lance::ReadResult r;
    std::string error;
    return nano_lance::lance_dataset_scan(path, request, r.schema, r.batches, error) ? r.num_rows() : 0;
}

int main() {
    example::ScratchDir dir("nanolance_example_versions");
    const auto path = dir.path / "orders.lance";
    std::string error;

    if (!append_orders(path, 0, 100, false)) return example::fail("create");     // version 1
    if (!append_orders(path, 100, 100, true)) return example::fail("append");    // version 2
    if (!nano_lance::create_tag(path, "end-of-day", "", 2, error)) return example::fail("tag", error);

    std::uint64_t deleted = 0, version = 0;
    if (!nano_lance::dataset_delete(path, "amount > 0", deleted, version, error))  // version 3: oops, all of it
        return example::fail("delete", error);
    if (rows_at(path, 0) != 0) return example::fail("the bad delete should have removed every row");

    // Time travel: the tagged version is still there, untouched.
    if (rows_at(path, 2) != 200) return example::fail("version 2 should still have 200 rows");

    // Roll back: version 2's state becomes the latest, as version 4. Version 3 stays readable.
    std::uint64_t restored = 0;
    if (!nano_lance::dataset_restore(path, 2, restored, error)) return example::fail("restore", error);
    std::vector<nano_lance::DatasetVersionInfo> history;
    if (!nano_lance::dataset_versions(path, history, error)) return example::fail("versions", error);
    if (restored != 4 || rows_at(path, 0) != 200 || rows_at(path, 3) != 0 || history.size() != 4)
        return example::fail("restore did not give the expected history");
    std::printf("versions: 1 create, 2 append (tagged end-of-day), 3 bad delete, 4 restore of 2: %zu rows\n",
                rows_at(path, 0));
    return 0;
}
