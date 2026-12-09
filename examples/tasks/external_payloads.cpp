// SPDX-License-Identifier: Apache-2.0
// External payloads: a table of small rows that point at large bytes in another file, which stay
// where they are. Here: captured "packets" appended to one payload file, a Lance table with
// uri / position / size / port per packet, a filtered read of the table, and the payloads of the
// matching rows fetched back through the reader, which checks the path and the bounds.
//
// Run: ctest --test-dir build -R nano_lance_example_task_external_payloads --output-on-failure

#include "example.hpp"
#include "nanolance/lance_table_reader.hpp"
#include "nanolance/nano_lance_reader.h"
#include "nanolance/typed_writer.hpp"

#include <fstream>
#include <span>
#include <string_view>

namespace tw = nano_lance::typed;
using PacketRefs = tw::schema<tw::column<std::string_view, "uri">, tw::column<std::uint64_t, "position">,
                              tw::column<std::uint64_t, "size">, tw::column<std::int64_t, "port">>;

int main() {
    example::ScratchDir dir("nanolance_example_external_payloads");
    const auto payload_file = std::filesystem::absolute(dir.path / "capture.bin");
    const std::string uri = "file://" + payload_file.string();  // an absolute file:// (or s3://) URI

    // 1. The payloads: 200 packets of different sizes, back to back in one file.
    std::vector<std::string_view> uris;
    std::vector<std::uint64_t> positions, sizes;
    std::vector<std::int64_t> ports;
    std::vector<std::string> payloads;
    {
        std::ofstream out(payload_file, std::ios::binary);
        std::uint64_t at = 0;
        for (int i = 0; i < 200; ++i) {
            payloads.push_back("packet " + std::to_string(i) + " " + std::string(std::size_t(50 + i % 7 * 100), 'x'));
            out << payloads.back();
            uris.push_back(uri);
            positions.push_back(at);
            sizes.push_back(payloads.back().size());
            ports.push_back(i % 4 == 0 ? 53 : 443);
            at += payloads.back().size();
        }
    }

    // 2. The table of references: a few bytes a row, whatever the payload size.
    const auto table = dir.path / "packets.lance";
    {
        tw::writer<PacketRefs> w(table.c_str());
        if (!w.write_batch(std::span(uris), std::span(positions), std::span(sizes), std::span(ports)) || !w.commit())
            return example::fail("write", w.last_error());
    }

    // 3. Which packets went to port 53? A filtered read of the reference columns only.
    const std::vector<std::string> columns = {"uri", "position", "size"};
    const std::string filter = "port = 53";
    nano_lance::LanceScanRequest request;
    request.columns = &columns;
    request.filter = &filter;
    nano_lance::ReadResult hits;
    std::string error;
    if (!nano_lance::lance_dataset_scan(table, request, hits.schema, hits.batches, error))
        return example::fail("scan", error);
    const auto hit_uris = example::strings(hits, "uri");
    const auto hit_positions = example::ints(hits, "position");
    const auto hit_sizes = example::ints(hits, "size");
    if (hit_uris.size() != 50) return example::fail("expected 50 packets to port 53");

    // 4. Fetch each matching payload through the reader and check it.
    for (std::size_t r = 0; r < hit_uris.size(); ++r) {
        std::vector<std::uint8_t> bytes(static_cast<std::size_t>(hit_sizes[r]));
        std::size_t read = 0;
        char err[256];
        if (nano_lance_fetch_external_blob(hit_uris[r].c_str(), std::uint64_t(hit_positions[r]), bytes.size(),
                                           bytes.data(), bytes.size(), &read, err, sizeof err) != NANO_LANCE_READER_OK)
            return example::fail("fetch", err);
        if (std::string(bytes.begin(), bytes.end()) != payloads[r * 4])
            return example::fail("payload " + std::to_string(r) + " differs");
    }
    std::printf("200 packets: table %llu bytes, payload file %llu bytes; the 50 to port 53 fetched back intact\n",
                (unsigned long long)example::dir_bytes(table),
                (unsigned long long)std::filesystem::file_size(payload_file));
    return 0;
}
