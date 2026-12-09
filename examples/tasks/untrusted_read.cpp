// SPDX-License-Identifier: Apache-2.0
// Reading files you did not write: a dataset whose data file was damaged in transit. The manifest
// still says how many rows there are, so a metadata count looks fine; reading the pages is what
// finds the damage, and the hardened reader (the default) reports it as an error instead of
// crashing or returning garbage.
//
// Run: ctest --test-dir build -R nano_lance_example_task_untrusted_read --output-on-failure

#include "example.hpp"
#include "nanolance/lance_table_reader.hpp"
#include "nanolance/typed_writer.hpp"

#include <fstream>
#include <span>

namespace tw = nano_lance::typed;
using Rows = tw::schema<tw::column<std::int64_t, "id">, tw::column<double, "x">>;

// Read every page; false (with a message) on damage. trusted_input is false by default.
static bool read_everything(const std::filesystem::path& path, std::size_t& rows, std::string& error) {
    nano_lance::ReadResult r;
    if (!nano_lance::lance_table_read_dataset(path, r.schema, r.batches, error)) return false;
    rows = r.num_rows();
    return true;
}

int main() {
    example::ScratchDir dir("nanolance_example_untrusted_read");
    const auto path = dir.path / "received.lance";
    {
        std::vector<std::int64_t> id;
        std::vector<double> x;
        for (int i = 0; i < 50000; ++i) {
            id.push_back(i);
            x.push_back(i * 0.25);
        }
        tw::writer<Rows> w(path.c_str());
        if (!w.write_batch(std::span(id), std::span(x)) || !w.commit()) return example::fail("write", w.last_error());
    }
    std::size_t rows = 0;
    std::string error;
    if (!read_everything(path, rows, error) || rows != 50000) return example::fail("intact read", error);

    // Damage the data file: cut off its second half, footer included.
    std::filesystem::path data_file;
    for (const auto& e : std::filesystem::directory_iterator(path / "data")) data_file = e.path();
    std::filesystem::resize_file(data_file, std::filesystem::file_size(data_file) / 2);

    std::uint64_t counted = 0;
    if (!nano_lance::lance_table_count_rows(path, counted, error) || counted != 50000)
        return example::fail("the metadata count should still say 50000", error);
    if (read_everything(path, rows, error)) return example::fail("the damaged file read without an error");
    std::printf("metadata still says %llu rows; reading the pages reports: %s\n", (unsigned long long)counted,
                error.c_str());
    return 0;
}
