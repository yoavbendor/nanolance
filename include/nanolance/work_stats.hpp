// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Yoav Bendor

#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <system_error>
#include <utility>

/// Counters of the work nanolance did -- bytes read from data files, page windows decoded, row ranges
/// a read was cut into, bytes a write buffered -- for tests that guard HOW a result was produced, not
/// only what it is: a take of 64 rows from a 150 MB audio page must read a few MB, not the page.
/// Timings flake on shared machines; these do not. Process-wide, relaxed atomics: a count costs
/// one uncontended increment. Read and reset through nano_lance_work_stats / nano_lance_reset_work_stats
/// (Python: nanolance._work_stats / _reset_work_stats). Not a stable API.
namespace nano_lance::work_stats {

struct Counters {
    std::atomic<std::uint64_t> data_bytes_read{0};      // bytes read from Lance data files
    std::atomic<std::uint64_t> data_reads{0};           // reads issued
    std::atomic<std::uint64_t> largest_read{0};         // the biggest single read, in bytes
    std::atomic<std::uint64_t> page_windows{0};         // parts of pages decoded instead of the page
    std::atomic<std::uint64_t> read_morsels{0};         // row ranges fragment reads were cut into
    std::atomic<std::uint64_t> fragment_reads{0};       // fragment reads (each one or more morsels)
    std::atomic<std::uint64_t> parallel_column_writes{0};  // data files written column-parallel
    std::atomic<std::uint64_t> write_buffered_bytes{0};    // bytes those buffered before the file
    std::atomic<std::uint64_t> buffer_pool_hits{0};     // output buffers reused from the pool
    std::atomic<std::uint64_t> buffer_pool_misses{0};   // large ones it could not supply
    std::atomic<std::uint64_t> take_cache_hits{0};      // take() columns served from a decoded copy
    std::atomic<std::uint64_t> indexed_fragments{0};    // fragments a scalar index narrowed a filter to
    std::atomic<std::uint64_t> index_evaluations{0};    // predicate evaluations over index values (one bind each)
    std::atomic<std::uint64_t> dict_rows_expanded{0};   // rows a dictionary page copied its values out for
    std::atomic<std::uint64_t> index_page_cache_hits{0};    // BTREE windows served from the decoded-window cache
    std::atomic<std::uint64_t> index_page_cache_misses{0};  // BTREE windows read from the index file
    std::atomic<std::uint64_t> dictionary_blocks_decoded{0};  // dictionary blocks decompressed and parsed
    std::atomic<std::uint64_t> dictionary_cache_hits{0};      // dictionary blocks served from the decoded-block cache
    std::atomic<std::uint64_t> merge_keys_held{0};  // dataset rows a merge_insert kept by key (those a source key matches)
    std::atomic<std::uint64_t> merge_keys_encoded{0};  // dataset rows whose key a merge_insert encoded to compare
};

inline Counters& counters() {
    static Counters c;
    return c;
}

inline void add(std::atomic<std::uint64_t>& counter, std::uint64_t n) {
    counter.fetch_add(n, std::memory_order_relaxed);
}

inline void raise_to(std::atomic<std::uint64_t>& counter, std::uint64_t n) {
    auto seen = counter.load(std::memory_order_relaxed);
    while (seen < n && !counter.compare_exchange_weak(seen, n, std::memory_order_relaxed)) {
    }
}

inline void reset() {
    auto& c = counters();
    for (auto* x : {&c.data_bytes_read, &c.data_reads, &c.largest_read, &c.page_windows, &c.read_morsels,
                    &c.fragment_reads, &c.parallel_column_writes, &c.write_buffered_bytes, &c.buffer_pool_hits,
                    &c.buffer_pool_misses, &c.take_cache_hits, &c.indexed_fragments, &c.index_evaluations,
                    &c.dict_rows_expanded, &c.index_page_cache_hits, &c.index_page_cache_misses,
                    &c.dictionary_blocks_decoded, &c.dictionary_cache_hits, &c.merge_keys_held,
                    &c.merge_keys_encoded}) {
        x->store(0, std::memory_order_relaxed);
    }
}

/// Object-store style I/O counters (what pylance reports as IOStats): every file read or write nanolance
/// issues, data, index, manifest, deletion and transaction files alike. A read is one ranged read call
/// (a file open is not counted). Process-wide and never reset: a LanceDataset reports the difference
/// since its last io_stats_incremental() call, so the counts are independent of reset().
struct IoCounters {
    std::atomic<std::uint64_t> read_iops{0};
    std::atomic<std::uint64_t> read_bytes{0};
    std::atomic<std::uint64_t> write_iops{0};
    std::atomic<std::uint64_t> written_bytes{0};
};

inline IoCounters& io_counters() {
    static IoCounters c;
    return c;
}

/// One read of \p bytes bytes. Relaxed atomics: a read costs two uncontended increments.
inline void count_read(std::uint64_t bytes) {
    auto& c = io_counters();
    add(c.read_iops, 1U);
    add(c.read_bytes, bytes);
}

/// One write of \p bytes bytes.
inline void count_write(std::uint64_t bytes) {
    auto& c = io_counters();
    add(c.write_iops, 1U);
    add(c.written_bytes, bytes);
}

/// One written file, counted by its size once it is complete (call it after the file is closed, or after
/// a flush of the stream that wrote it).
inline void count_written_file(const std::filesystem::path& path) {
    std::error_code ec;
    const auto size = std::filesystem::file_size(path, ec);
    if (!ec) {
        count_write(static_cast<std::uint64_t>(size));
    }
}

/// Counts a file once it is complete: declare it before the stream that writes the file, so the stream
/// is closed (and flushed) before the size is taken.
struct WrittenFileTally {
    std::filesystem::path path;
    explicit WrittenFileTally(std::filesystem::path file) : path(std::move(file)) {}
    WrittenFileTally(const WrittenFileTally&) = delete;
    WrittenFileTally& operator=(const WrittenFileTally&) = delete;
    ~WrittenFileTally() { count_written_file(path); }
};

/// Index cache lookups, process-wide: a lookup answered by a loaded index (or a loaded IVF partition) is a
/// hit, one that had to load it from the index files a miss. Scalar indices count one lookup per index
/// part a query needed (a B-tree page, one bitmap value, an inverted index), vector search one per partition.
/// Never reset: a scan reports the difference between two reads (see nanolance._index_cache_counters).
struct IndexCacheCounters {
    std::atomic<std::uint64_t> hits{0};
    std::atomic<std::uint64_t> misses{0};
};

inline IndexCacheCounters& index_cache_counters() {
    static IndexCacheCounters c;
    return c;
}

/// One index cache lookup: \p hit when the index was already loaded. Relaxed atomics, one increment.
inline void count_index_cache(bool hit) {
    auto& c = index_cache_counters();
    add(hit ? c.hits : c.misses, 1U);
}

}  // namespace nano_lance::work_stats
