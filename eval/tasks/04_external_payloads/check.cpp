// SPDX-License-Identifier: Apache-2.0
#include "check.hpp"
#include "solution.hpp"

using namespace evalchk;

int main() {
    const auto dir = temp_dir("t04");
    const auto payloads = std::filesystem::absolute(dir / "payloads.bin");
    std::vector<std::uint8_t> bytes;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> spans;
    std::mt19937 rng(7);
    for (int i = 0; i < 50; ++i) {
        const std::uint64_t size = 20000 + (i * 997) % 13000;
        spans.emplace_back(bytes.size(), size);
        for (std::uint64_t k = 0; k < size; ++k) bytes.push_back(std::uint8_t(rng()));
    }
    std::ofstream(payloads, std::ios::binary).write(reinterpret_cast<const char*>(bytes.data()),
                                                    std::streamsize(bytes.size()));
    const auto path = (dir / "refs.lance").string();
    CHECK(write_payload_refs(path, payloads.string(), spans));
    const auto size = dir_bytes(dir / "refs.lance");
    std::printf("dataset %ju bytes for %zu payload bytes\n", size, bytes.size());
    CHECK(size < 64 * 1024);  // the payloads (about 1.3 MB) were not copied in
    Table t;
    CHECK(read_table(dir / "refs.lance", t));
    CHECK_EQ(t.rows, std::size_t(50));
    for (std::size_t row : {std::size_t(0), std::size_t(17), std::size_t(49)}) {
        const auto got = fetch_payload(path, row);
        const auto [off, len] = spans[row];
        CHECK(got == std::vector<std::uint8_t>(bytes.begin() + std::ptrdiff_t(off),
                                               bytes.begin() + std::ptrdiff_t(off + len)));
    }
    CHECK(fetch_payload((dir / "missing.lance").string(), 0).empty());
    std::filesystem::remove_all(dir);
    return finish();
}
