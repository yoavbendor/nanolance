// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Yoav Bendor

#include "nanolance/lance_column_decoder.hpp"
#include "nanolance/lance_v20_decoder.hpp"
#include "nanolance/buffer_pool.hpp"
#include "nanolance/work_stats.hpp"

#include "nanolance/page_layout.hpp"

#include "nanolance/blob_v2_layout.hpp"
#include "nanolance/bool_bitpack.hpp"
#include "encoding/values/bitpack.hpp"
#include "encoding/values/general.hpp"
#include "encoding/values/byte_stream_split.hpp"
#include "encoding/values/rle.hpp"
#include "encoding/values/dictionary.hpp"
#include "encoding/values/scalar_value.hpp"
#include "encoding/layout/miniblock.hpp"
#include "encoding/layout/full_zip.hpp"
#include "nanolance/column_slice.hpp"
#include <nanom/fastlanes.hpp>
#include "nanolance/fsst.hpp"
#include "nanolance/lz4_block.hpp"
#include "nanolance/read_safety.hpp"
#include "nanolance/repdef.hpp"
#include "nanolance/sparse_layout.hpp"
#include "nanolance/child_block.hpp"
#include "nanolance/schema_mapper.hpp"

#include <nanom/columnar.hpp>
#include <nanom/values.hpp>
#include <zstd.h>

#include <bit>
#include <span>
#include <cstring>
#include <limits>
#include <algorithm>
#include <memory>
#include <optional>
#include <memory>
#include <utility>
#include <cstdlib>
#include <unordered_map>
#include <unordered_set>
#include <list>
#include <mutex>
#include <type_traits>
#include <vector>

#if defined(__linux__)
#include <sys/mman.h>
#endif
#if defined(__SSE2__)
#include <emmintrin.h>
#endif

namespace nano_lance {
namespace {

bool field_metadata_is_true(const pb::Field& field, const char* key) {
    const auto it = field.metadata.find(key);
    if (it == field.metadata.end()) {
        return false;
    }
    static const std::vector<std::uint8_t> kTrue{'t', 'r', 'u', 'e'};
    return it->second == kTrue;
}

bool field_metadata_equals(const pb::Field& field, const char* key, const char* value) {
    const auto it = field.metadata.find(key);
    if (it == field.metadata.end()) {
        return false;
    }
    const std::string v(it->second.begin(), it->second.end());
    return v == value;
}

const std::vector<std::uint8_t>* field_metadata_bytes(const pb::Field& field, const char* key) {
    const auto it = field.metadata.find(key);
    return it == field.metadata.end() ? nullptr : &it->second;
}

// Append `count` copies of an vlen-byte value via one resize + tight memcpy loop. Much leaner than
// count separate std::vector::insert calls (whose per-call machinery dominated the read profile).
// Returns false (without touching `out`) if the resulting size would overflow — `count` can derive
// from untrusted on-disk run/row counts, so the multiply must not wrap into a small allocation.
/// Reserve for a column the page table says is `bytes` long -- but never more than 256 MiB up
/// front. The row counts behind `bytes` are the file's own claim: a small file declaring 16 billion
/// int64 rows asked for 128 GiB here before one value was read. Past the cap the vector grows
/// geometrically as real values arrive, which costs one or two copies, not a quadratic.
/// Ask for transparent huge pages behind the untouched part of a large output buffer (Linux).
///
/// A column's output is usually a fresh allocation, which glibc serves from newly mapped memory, so
/// every 4 KiB page of it is faulted in as it is first written -- on a warm, repeated read that was
/// about half the time of a large string or vector column. Backed by 2 MiB pages it takes 512x fewer
/// faults. This is what glibc's own glibc.malloc.hugetlb=1 tunable does for every large allocation,
/// here only for the buffers a read returns, from 8 MiB up. It is advice: where THP is off
/// (/sys/kernel/mm/transparent_hugepage/enabled = never) or on other systems nothing changes. The
/// cost is at most one partly used 2 MiB page at the end of each such buffer.
void advise_huge_pages(std::vector<std::uint8_t>& out) {
#if defined(__linux__) && defined(MADV_HUGEPAGE)
    constexpr std::size_t kMinBytes = std::size_t{8} << 20U;
    constexpr std::uintptr_t kHuge = std::uintptr_t{2} << 20U;
    if (out.capacity() < kMinBytes) {
        return;
    }
    const auto base = reinterpret_cast<std::uintptr_t>(out.data());
    const auto begin = (base + out.size() + kHuge - 1U) & ~(kHuge - 1U);
    const auto end = (base + out.capacity()) & ~(kHuge - 1U);
    if (end > begin) {
        (void)madvise(reinterpret_cast<void*>(begin), end - begin, MADV_HUGEPAGE);
    }
#else
    (void)out;
#endif
}

/// Grow `out`'s capacity to `bytes`: from the buffer pool when it holds a fit (already faulted in),
/// otherwise a fresh reservation advised onto huge pages.
void grow_to(std::vector<std::uint8_t>& out, std::size_t bytes) {
    if (bytes <= out.capacity()) {
        return;
    }
    auto pooled = buffer_pool::take(bytes);
    if (pooled.capacity() >= bytes) {
        pooled.insert(pooled.end(), out.begin(), out.end());
        out.swap(pooled);
        buffer_pool::give(std::move(pooled));
        return;
    }
    out.reserve(bytes);
    advise_huge_pages(out);
}

/// reserve_more for decoded bytes: the same geometric growth, but through grow_to, so a large output
/// takes a buffer the pool kept from an earlier read. A plain reserve left the pool's buffers unused
/// while glibc handed out fresh memory, and the pool, holding the old buffers out of glibc's reach,
/// turned every read of a dictionary-coded string column into new page faults: pcap_ref's URIs
/// faulted ~7 MB in per read (1,765 faults, 3 ms of system time), where the read without the pool
/// faulted 90 pages.
using nano_lance::reserve_more;
void reserve_more(std::vector<std::uint8_t>& v, std::size_t extra) {
    const auto needed = v.size() + extra;
    if (needed > v.capacity()) {
        grow_to(v, needed > v.capacity() * 2U ? needed : v.capacity() * 2U);
    }
}

void reserve_capped(std::vector<std::uint8_t>& out, std::uint64_t bytes) {
    constexpr std::uint64_t kReserveCap = std::uint64_t{256} << 20U;
    grow_to(out, static_cast<std::size_t>(std::min(bytes, kReserveCap)));
}

/// After a page of a column whose final size the page table does not give (strings, list items):
/// when `out` would outgrow its capacity at the rate seen so far, reserve for the whole column --
/// the projection plus an eighth -- instead of letting it double its way there. Each doubling copies
/// everything so far into fresh memory, and with glibc's allocator fresh memory for a large buffer is
/// new pages the kernel has to fault in: a 45 MB string column touched ~105 MB per read. Capped like
/// reserve_capped (the row count is the file's claim); a projection that falls short grows by at
/// least half again, so a bad guess still costs a geometric number of copies.
void reserve_projected(std::vector<std::uint8_t>& out, std::uint64_t rows_done, std::uint64_t rows_total) {
    constexpr std::uint64_t kReserveCap = std::uint64_t{256} << 20U;
    if (rows_done == 0U || rows_done >= rows_total || out.empty()) {
        return;
    }
    const auto per_row = static_cast<double>(out.size()) / static_cast<double>(rows_done);
    const auto projected = per_row * static_cast<double>(rows_total) * 1.125 + 64.0;
    if (projected <= static_cast<double>(out.capacity())) {
        return;
    }
    const auto want = std::max<std::uint64_t>(static_cast<std::uint64_t>(std::min(projected, static_cast<double>(kReserveCap))),
                                              static_cast<std::uint64_t>(out.capacity()) + out.capacity() / 2U);
    if (want > out.capacity() && fits_size_t(want)) {
        grow_to(out, static_cast<std::size_t>(want));
    }
}

[[nodiscard]] bool append_repeated_value(std::vector<std::uint8_t>& out, const std::uint8_t* val,
                                         std::size_t vlen, std::size_t count) {
    if (count == 0U || vlen == 0U) {
        return true;
    }
    std::uint64_t added = 0;
    std::uint64_t new_size = 0;
    if (!checked_mul(vlen, count, added) || !checked_add(out.size(), added, new_size) ||
        !fits_size_t(new_size) || new_size > default_read_limits().max_uncompressed_bytes) {
        return false;
    }
    const std::size_t base = out.size();
    reserve_more(out, static_cast<std::size_t>(added));  // called once per run: grow geometrically
    out.resize(static_cast<std::size_t>(new_size));
    std::uint8_t* dst = out.data() + base;

    // Doubling fill: write the value once, then repeatedly copy everything written so far. That is
    // log2(count) memcpys of geometrically growing size instead of `count` memcpys of `vlen` bytes.
    //
    // Measured on a 4M-row constant column: int64 12.3 ms -> 4.9 ms. A constant STRING barely moves
    // (69 ms -> 66 ms) and that is not a shortcoming of this loop -- the cost there is the bytes
    // themselves. Read time scales linearly with the materialized volume (3.8 MiB 4.0 ms, 91.6 MiB
    // 50.8 ms, 381.5 MiB 224.8 ms: ~1.7 GB/s, i.e. memory bandwidth), so the only way to beat it is
    // to not materialize at all -- Arrow REE or a dictionary, which changes the type the caller
    // gets. See docs/OPTIMIZATION_PLAN.md 4.2.
    std::memcpy(dst, val, vlen);
    std::size_t filled = vlen;
    const std::size_t total = static_cast<std::size_t>(added);
    while (filled < total) {
        const std::size_t chunk = std::min(filled, total - filled);
        std::memcpy(dst + filled, dst, chunk);
        filled += chunk;
    }
    return true;
}

/// One per-value-compressed FullZip value (General{zstd | lz4} around Variable), appended to `out`.
/// zstd values are [u64 raw size][frame] -- or, in files from older Lance, a bare frame -- and lz4 values
/// [u32 raw size][block]; both go through the same bounded decoders the MiniBlock paths use.
bool decompress_full_zip_value(page_layout::BufferScheme scheme, const std::uint8_t* data, std::size_t size,
                               std::vector<std::uint8_t>& out, std::string& error) {
    thread_local std::vector<std::uint8_t> framed;
    thread_local std::vector<std::uint8_t> raw;
    framed.assign(data, data + size);
    if (scheme == page_layout::BufferScheme::kZstd) {
        static constexpr std::uint8_t kZstdMagic[4] = {0x28U, 0xB5U, 0x2FU, 0xFDU};
        if (size >= 4U && std::memcmp(data, kZstdMagic, 4U) == 0) {
            const unsigned long long content = ZSTD_getFrameContentSize(data, size);
            if (content == ZSTD_CONTENTSIZE_UNKNOWN || content == ZSTD_CONTENTSIZE_ERROR) {
                error = "zstd value without a declared content size";
                return false;
            }
            framed.resize(size + 8U);
            std::memmove(framed.data() + 8U, data, size);
            const std::uint64_t declared = content;
            std::memcpy(framed.data(), &declared, 8U);
        }
        if (!general::zstd_unframe(framed, raw, error)) {
            return false;
        }
    } else if (!lz4_block::decompress_sized(framed, raw, error)) {
        return false;
    }
    out.insert(out.end(), raw.begin(), raw.end());
    return true;
}

auto read_list_offset = [](const std::vector<std::uint8_t>& bytes, std::size_t index, bool large) -> std::int64_t {
    const auto offset_width = large ? 8U : 4U;
    const auto* src = bytes.data() + index * offset_width;
    if (large) {
        std::int64_t v = 0;
        std::memcpy(&v, src, sizeof(v));
        return v;
    }
    std::int32_t v = 0;
    std::memcpy(&v, src, sizeof(v));
    return static_cast<std::int64_t>(v);
};

void append_list_offset(std::vector<std::uint8_t>& out_offsets, std::int64_t value, bool large) {
    if (large) {
        const auto write_at = out_offsets.size();
        out_offsets.resize(write_at + 8U);
        std::memcpy(out_offsets.data() + write_at, &value, sizeof(value));
        return;
    }
    const auto write_at = out_offsets.size();
    out_offsets.resize(write_at + 4U);
    const auto stored = static_cast<std::int32_t>(value);
    std::memcpy(out_offsets.data() + write_at, &stored, sizeof(stored));
}

bool decode_variable_width_page(const std::vector<std::uint8_t>& chunk_bytes, const std::uint64_t num_values,
                                const bool large, std::vector<std::uint8_t>& out_offsets,
                                std::vector<std::uint8_t>& out_data, std::string& error) {
    if (num_values == 0U) {
        return true;
    }
    const auto offset_width = large ? 8U : 4U;
    // num_values comes from the untrusted page.length: compute the offset-table size with overflow-safe
    // math so a hostile count can't wrap `(num_values + 1) * offset_width` into a small value that then
    // passes the bounds check below and lets read_list_offset() over-read the chunk.
    std::uint64_t offset_entries = 0;
    std::uint64_t offsets_bytes64 = 0;
    if (!checked_add(num_values, 1U, offset_entries) ||
        !checked_mul(offset_entries, offset_width, offsets_bytes64) ||
        !fits_size_t(offsets_bytes64)) {
        error = "variable-width offset table size overflow";
        return false;
    }
    const auto offsets_bytes = static_cast<std::size_t>(offsets_bytes64);
    if (chunk_bytes.size() < offsets_bytes) {
        error = "variable-width chunk smaller than offset table";
        return false;
    }

    const auto data_base_in_chunk = read_list_offset(chunk_bytes, 0, large);
    if (data_base_in_chunk < 0 ||
        static_cast<std::size_t>(data_base_in_chunk) > chunk_bytes.size()) {
        error = "variable-width chunk data base out of range";
        return false;
    }
    // Append only the value bytes [data_base, terminal_offset); the chunk is padded to 8 bytes at the
    // end, and including that padding would misalign every subsequent page's data.
    const auto data_end_in_chunk = read_list_offset(chunk_bytes, num_values, large);
    if (data_end_in_chunk < data_base_in_chunk ||
        static_cast<std::size_t>(data_end_in_chunk) > chunk_bytes.size()) {
        error = "variable-width chunk terminal offset out of range";
        return false;
    }

    // Validate every row's [start,end) lies within [data_base_in_chunk, data_end_in_chunk) and is
    // non-decreasing (same checks a per-row copy loop would make), as a pre-pass so the actual byte copy
    // below can be one bulk insert instead of one insert per row -- the per-row insert dominated the
    // read profile for every page after a variable-width column's first (only the first page took a
    // bulk-copy fast path; every later page fell into the slow per-row loop).
    std::int64_t prev = data_base_in_chunk;
    for (std::uint64_t i = 1; i <= num_values; ++i) {
        const auto off = read_list_offset(chunk_bytes, i, large);
        if (off < prev || static_cast<std::size_t>(off) > chunk_bytes.size()) {
            error = "variable-width chunk string bounds out of range";
            return false;
        }
        prev = off;
    }

    const auto cumulative_base = static_cast<std::int64_t>(out_data.size());
    out_data.insert(out_data.end(), chunk_bytes.begin() + static_cast<std::ptrdiff_t>(data_base_in_chunk),
                    chunk_bytes.begin() + static_cast<std::ptrdiff_t>(data_end_in_chunk));

    // First page for this column: also emit the leading offset 0 (i=0); later pages continue an
    // already-started offsets buffer, so only the per-row terminal offsets (i=1..num_values) are new.
    //
    // Grown in ONE resize and then written through a typed pointer, rather than one
    // append_list_offset() per row. The per-row shape was 32% of a whole read's instruction count in
    // callgrind -- not the four bytes it copies, but the size/capacity round trip and value-init that
    // vector::resize() does per call. Shifting a run of offsets by a constant is the same work either
    // way; only the bookkeeping around it differs, and here it happens once per page.
    const auto first_index = out_offsets.empty() ? 0U : 1U;
    const auto emit = static_cast<std::size_t>(num_values + 1U - first_index);
    const auto write_at = out_offsets.size();
    out_offsets.resize(write_at + emit * offset_width);
    const auto shift = cumulative_base - data_base_in_chunk;
    const auto* src = chunk_bytes.data() + static_cast<std::size_t>(first_index) * offset_width;
    auto* dst = out_offsets.data() + write_at;
    if (large) {
        for (std::size_t i = 0; i < emit; ++i) {
            std::int64_t v = 0;
            std::memcpy(&v, src + i * 8U, sizeof(v));
            v += shift;
            std::memcpy(dst + i * 8U, &v, sizeof(v));
        }
    } else {
        for (std::size_t i = 0; i < emit; ++i) {
            std::int32_t v = 0;
            std::memcpy(&v, src + i * 4U, sizeof(v));
            const auto out_v = static_cast<std::int32_t>(static_cast<std::int64_t>(v) + shift);
            std::memcpy(dst + i * 4U, &out_v, sizeof(out_v));
        }
    }
    return true;
}

/// Expand one FSST-compressed chunk. `offsets`/`data` are what decode_variable_width_page produced
/// from the COMPRESSED block -- a dense (num_values + 1) offset table starting at 0 -- and this walks
/// them, decompressing each value onto the column's own offsets/data buffers.
///
/// The two offset widths are deliberately separate: the compressed block's offsets index compressed
/// bytes and come from the descriptor (`Fsst.values = Variable{Flat(bits)}`), while the output's
/// index decoded bytes and follow the column's Arrow type.
[[nodiscard]] bool expand_fsst_values(const fsst::SymbolTable& table,
                                      const std::vector<std::uint8_t>& offsets, bool offsets_large,
                                      const std::vector<std::uint8_t>& data, std::uint64_t num_values,
                                      bool out_large, std::vector<std::uint8_t>& out_offsets,
                                      std::vector<std::uint8_t>& out_data, std::string& error) {
    if (num_values == 0U) {
        return true;
    }
    // First chunk of the column also emits the leading 0; later ones continue the buffer.
    if (out_offsets.empty()) {
        append_list_offset(out_offsets, 0, out_large);
    }
    // One pass over the chunk into a scratch buffer sized for the worst case (every code a full
    // 8-byte symbol), recording each value's end; then one copy onto the column. Per value,
    // grow-and-shrink of the column's own buffer was over half the read time of a high-cardinality
    // string column.
    const auto base = read_list_offset(offsets, 0, offsets_large);
    const auto chunk_bytes = read_list_offset(offsets, num_values, offsets_large) - base;
    if (chunk_bytes < 0 || static_cast<std::size_t>(chunk_bytes) > data.size()) {
        error = "FSST value bounds out of range";
        return false;
    }
    thread_local std::vector<std::uint8_t> scratch;
    const auto worst = static_cast<std::size_t>(chunk_bytes) * fsst::kMaxSymbolLength + fsst::kMaxSymbolLength;
    if (scratch.size() < worst) {
        scratch.resize(worst);
    }
    const std::size_t width = out_large ? 8U : 4U;
    const auto offsets_at = out_offsets.size();
    out_offsets.resize(offsets_at + static_cast<std::size_t>(num_values) * width);
    const auto data_start = out_data.size();
    auto* dst = scratch.data();
    for (std::uint64_t i = 0; i < num_values; ++i) {
        // decode_variable_width_page already proved this table is non-decreasing and inside `data`.
        const auto start = read_list_offset(offsets, i, offsets_large) - base;
        const auto end = read_list_offset(offsets, i + 1U, offsets_large) - base;
        if (start < 0 || end < start || end > chunk_bytes) {
            error = "FSST value bounds out of range";
            return false;
        }
        if (!fsst::decode_checked(table, data.data() + start, static_cast<std::size_t>(end - start), dst, error)) {
            return false;
        }
        const auto total = data_start + static_cast<std::size_t>(dst - scratch.data());
        // A 32-bit offsets column cannot address more than 2 GiB of decoded bytes. FSST expands, so
        // this is reachable from a file that was itself well under the limit -- check it per value
        // rather than discovering it as a wrapped negative offset later.
        if (total > default_read_limits().max_uncompressed_bytes ||
            (!out_large && total > static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max()))) {
            error = "FSST-decoded column exceeds the decoded-size limit";
            return false;
        }
        auto* slot = out_offsets.data() + offsets_at + static_cast<std::size_t>(i) * width;
        if (out_large) {
            const auto v = static_cast<std::int64_t>(total);
            std::memcpy(slot, &v, 8U);
        } else {
            const auto v = static_cast<std::int32_t>(total);
            std::memcpy(slot, &v, 4U);
        }
    }
    out_data.insert(out_data.end(), scratch.data(), dst);
    return true;
}






/// Turn `count` decoded levels into validity bits. Rows accumulate across chunks into one contiguous
/// bitmap, so a chunk whose row count is not a multiple of 8 leaves the next chunk starting mid-byte;
/// each bit therefore goes at its ABSOLUTE row index rather than at a per-chunk offset.
/// Eight definition levels as one validity byte: bit k set when level k is 0 (valid). SSE2 compares
/// all eight at once where it is available (every x86-64 CPU); elsewhere the loop is branch-free.
inline std::uint8_t valid_bits8(const std::uint16_t* levels) {
#if defined(__SSE2__)
    const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(levels));
    const __m128i zero = _mm_cmpeq_epi16(v, _mm_setzero_si128());  // 0xFFFF per valid level
    return static_cast<std::uint8_t>(_mm_movemask_epi8(_mm_packs_epi16(zero, zero)) & 0xFF);
#else
    std::uint8_t b = 0;
    for (unsigned k = 0; k < 8U; ++k) {
        b = static_cast<std::uint8_t>(b | ((levels[k] == 0U ? 1U : 0U) << k));
    }
    return b;
#endif
}

bool append_levels_to_validity(const std::uint16_t* levels, std::uint32_t count,
                               std::uint64_t rows_already_appended, std::vector<std::uint8_t>& out_validity,
                               std::uint64_t& out_null_count) {
    const auto total_rows = rows_already_appended + count;
    out_validity.resize(static_cast<std::size_t>((total_rows + 7U) / 8U), 0U);
    std::uint32_t i = 0;
    // Byte-aligned, as nearly every chunk is (1024 levels at a time): eight levels per byte written.
    if ((rows_already_appended & 7U) == 0U) {
        auto* dst = out_validity.data() + static_cast<std::size_t>(rows_already_appended >> 3U);
        std::uint64_t valid = 0;
        for (; i + 8U <= count; i += 8U) {
            const auto b = valid_bits8(levels + i);
            *dst++ = b;
            valid += static_cast<std::uint64_t>(std::popcount(b));
        }
        out_null_count += i - valid;
    }
    for (; i < count; ++i) {
        if (levels[i] != 0U) {
            ++out_null_count;  // level 1 == null; the bit stays clear
            continue;
        }
        const auto row = rows_already_appended + i;
        out_validity[static_cast<std::size_t>(row >> 3U)] |= static_cast<std::uint8_t>(1U << (row & 7U));
    }
    return true;
}

/// Run-length-encoded definition levels, which is what Lance picks when the nulls come in runs or
/// are very sparse -- a column with a single null in 5000 rows takes this path, not the bit-packed
/// one. The block is `[u64 LE values_size][run values][run lengths]`, the two widths named by the
/// descriptor's `Rle{ Flat(value_bits), Flat(length_bits) }`. A run longer than the length type can
/// hold is split into several entries carrying the same value, so decoding is a plain expansion.
[[nodiscard]] bool decode_rle_definition_levels(const std::vector<std::uint8_t>& repdef,
                                                const page_layout::Compressive& encoding,
                                                std::uint32_t count, std::uint16_t* levels,
                                                std::string& error) {
    const auto* values_node = encoding.values.get();
    const auto* lengths_node = encoding.lengths.get();
    if (values_node == nullptr || lengths_node == nullptr ||
        values_node->kind != page_layout::CompressiveKind::kFlat ||
        lengths_node->kind != page_layout::CompressiveKind::kFlat) {
        error = "unsupported definition-level encoding: " + page_layout::describe_encoding(encoding);
        return false;
    }
    return rle::decode_levels(repdef, values_node->bits_per_value, lengths_node->bits_per_value, count, levels,
                              error);
}

/// Decode one chunk's definition-level buffer, appending one bit per row to `out_validity` (an
/// Arrow-convention bitmap: LSB-first, bit SET means VALID) and counting the nulls.
///
/// Lance stores one definition level per value, and for a simple nullable column **level 1 means
/// NULL** -- the opposite polarity to Arrow's validity bit, hence the inversion. The levels are
/// FastLanes-bit-packed at the width named by the descriptor's inner Flat(N), which is 1 when the
/// only levels are 0 and 1. That is the same kernel integer columns already use, so no new decoding
/// happens here; what was missing was knowing where to point it.
///
/// Verified against pylance 12.0.0: this reproduces a 1024-row alternating null pattern bit for bit,
/// and a scattered 10%-null pattern both bit for bit and in count (103 of 1024).
/// Decode one chunk's `count` repetition or definition levels (Lance levels are u16) into `levels`.
/// Handles every spelling Lance uses for them: Rle, InlineBitpacking(16), Bitpacked{16, Flat(bits)},
/// and raw Flat(16).
/// Levels bit-packed at 0 bits: every level is 0 and the buffer is empty (pylance writes these for
/// a chunk with no nulls, e.g. an HNSW index's neighbour lists).
bool zero_width_levels(const page_layout::Compressive& encoding) {
    return encoding.kind == page_layout::CompressiveKind::kBitpacked && encoding.values != nullptr &&
           encoding.values->kind == page_layout::CompressiveKind::kFlat && encoding.values->bits_per_value == 0U;
}

[[nodiscard]] bool decode_levels(const std::vector<std::uint8_t>& bytes, const page_layout::Compressive& encoding,
                                 std::uint32_t count, std::uint16_t* levels, std::string& error) {
    if (zero_width_levels(encoding)) {
        if (!bytes.empty()) {
            error = "0-bit levels carry " + std::to_string(bytes.size()) + " bytes";
            return false;
        }
        std::fill(levels, levels + count, std::uint16_t{0});
        return true;
    }
    if (encoding.kind == page_layout::CompressiveKind::kRle) {
        return decode_rle_definition_levels(bytes, encoding, count, levels, error);
    }
    // InlineBitpacking(16): the same FastLanes block a bitpacked *value* page carries, with its bit
    // width as the first u16 of the buffer rather than in the descriptor -- which is what "inline"
    // means. Lance picks this over Bitpacked{Flat(bits)} for the definition levels of some page
    // sizes; empirically, a pylance nullable string column of 200..1000 rows lands here while 100 and
    // 2000 do not, so refusing it made a common, unremarkable dataset unreadable.
    //
    // The 16 is the uncompressed element width, and Lance's levels are u16, so it is the only width
    // that can appear. Anything else is refused by name rather than guessed at.
    if (encoding.kind == page_layout::CompressiveKind::kInlineBitpacking) {
        if (encoding.bits_per_value != 16U) {
            error = "levels declare InlineBitpacking(" + std::to_string(encoding.bits_per_value) +
                    "); only 16-bit levels exist";
            return false;
        }
        thread_local std::vector<std::uint8_t> unpacked;
        unpacked.clear();
        if (!bitpack::decode_block(bytes, count, 2U, unpacked, error)) {
            return false;
        }
        std::memcpy(levels, unpacked.data(), unpacked.size());
        return true;
    }
    // Raw u16 levels. A small list page's repetition levels arrive like this.
    if (encoding.kind == page_layout::CompressiveKind::kFlat) {
        if (encoding.bits_per_value != 16U || bytes.size() != static_cast<std::size_t>(count) * 2U) {
            error = "flat levels are " + std::to_string(bytes.size()) + " bytes for " + std::to_string(count) +
                    " levels at " + std::to_string(encoding.bits_per_value) + " bits";
            return false;
        }
        if (!bytes.empty()) {
            std::memcpy(levels, bytes.data(), bytes.size());
        }
        return true;
    }
    if (encoding.kind != page_layout::CompressiveKind::kBitpacked || encoding.values == nullptr ||
        encoding.values->kind != page_layout::CompressiveKind::kFlat) {
        error = "unsupported level encoding: " + page_layout::describe_encoding(encoding);
        return false;
    }
    // `bitpack::decode_out_of_line` rejects a width of 0 or one wider than the element, so there is
    // no second bound to keep in step here. Two cases this has to keep getting right: a 20000-row
    // nullable binary column from pylance ends in a 32-value chunk whose 64-byte level buffer is raw,
    // and a 1025-row bool column is one whole packed block (128 bytes) plus a single raw u16.
    return bitpack::decode_out_of_line(bytes, count, encoding.values->bits_per_value, 2U,
                                       reinterpret_cast<std::uint8_t*>(levels), "level buffer", error);
}

/// Decode one chunk's definition-level buffer, appending one bit per row to `out_validity` (an
/// Arrow-convention bitmap: LSB-first, bit SET means VALID) and counting the nulls.
///
/// Lance stores one definition level per value, and for a simple nullable column **level 1 means
/// NULL** -- the opposite polarity to Arrow's validity bit, hence the inversion.
///
/// Verified against pylance 12.0.0: this reproduces a 1024-row alternating null pattern bit for bit,
/// and a scattered 10%-null pattern both bit for bit and in count (103 of 1024).
[[nodiscard]] bool append_definition_levels(const std::vector<std::uint8_t>& repdef,
                                            const page_layout::Compressive& encoding, std::uint32_t count,
                                            std::uint64_t rows_already_appended,
                                            std::vector<std::uint8_t>& out_validity,
                                            std::uint64_t& out_null_count, std::string& error) {
    // Levels are u16 and `count` comes from the chunk header, so it is bounded by 65535 -- but a
    // chunk can legitimately carry more than one FastLanes block of them. A `bool` column packs
    // densely enough that pylance puts 1025 values in one chunk, which this used to refuse outright.
    thread_local std::vector<std::uint16_t> level_storage;
    level_storage.resize(std::max<std::size_t>(count, 1U));
    if (!decode_levels(repdef, encoding, count, level_storage.data(), error)) {
        return false;
    }
    return append_levels_to_validity(level_storage.data(), count, rows_already_appended, out_validity,
                                     out_null_count);
}

// ── Encoding selection ───────────────────────────────────────────────────────────────────────────
//
// Which decode path a column takes used to be read off nanolance-private field metadata
// (`nanolance:packing`). The writer also records the same fact in each page's
// /lance.encodings21.PageLayout descriptor, in the form every Lance implementation uses -- and a file
// from the Rust lance crate carries ONLY that. Selecting from the descriptor is therefore what makes
// those files reachable; tests/test_page_layout.cpp is the differential oracle proving the two
// signals agree across the writer's whole output space.
//
// The metadata remains the fallback for a page with no descriptor, so files written before the
// descriptor was read back keep decoding unchanged.

enum class ColumnEncodingKind {
    kBlobPacked,
    kConstant,
    kRle,
    kDictRle,
    kDict,
    kBssZstd,
    kBoolPacked,
    kVariable,
    kBitpack,
    kFlat,
    kFullZip,
    kUnsupported,
};

/// A list column's values, seen as a flat column of ITEMS (see decode_list_column). Each page's
/// chunk value counts come from its metadata words, computed once by the level pre-pass and consumed
/// here in page order by every value path's chunk split.
struct ItemView {
    std::vector<std::vector<std::uint64_t>> page_chunk_items;
    std::size_t next_page = 0;
    /// FullZip pages: the definition levels read from each control word -- one per row, or with lists
    /// one per level -- handed back so the nested path can unravel them; and with lists, the
    /// repetition levels beside them.
    std::vector<std::uint16_t> full_zip_levels;
    std::vector<std::uint16_t> full_zip_rep;
    /// The FullZip page is a window of a list page's rows (see take_windows): its layout's counts are
    /// the whole page's, so the levels and values are counted from the bytes instead, and the values
    /// handed back in `full_zip_visible`.
    bool full_zip_window = false;
    std::uint64_t full_zip_visible = 0;
};

struct ColumnEncodingPlan {
    ColumnEncodingKind kind = ColumnEncodingKind::kFlat;
    /// Set only while decoding a list column's items; null otherwise.
    std::shared_ptr<ItemView> item_view;
    /// How the page's VALUE buffer is compressed, from the descriptor's `General{scheme}` wrapper.
    /// kNone means the bytes are the values. Anything this build cannot decompress is refused in
    /// classification, so no decode branch ever has to treat an unknown scheme as raw.
    page_layout::BufferScheme value_scheme = page_layout::BufferScheme::kNone;
    bool zstd = false;  // variable-width only: value bytes are [u64 len][zstd frame]
    /// kConstant: the repeated value, when the descriptor carried it inline. A fixed-width constant
    /// page stores its value here and has no data buffers at all; a variable-width one leaves this
    /// empty and puts the value in the page's single buffer. Reading it from the descriptor rather
    /// than from `nanolance:const-value` is what lets a constant column from any writer decode.
    std::optional<std::vector<std::uint8_t>> constant_inline_value;
    /// kMiniBlock with a definition-level layer: how those levels are encoded. Null when the column
    /// has no nulls, which is the common case and costs nothing.
    std::shared_ptr<page_layout::Compressive> repdef;
    /// kConstant whose layers declare a definition layer. That alone does NOT say the column is
    /// all-null: it is equally how an ordinary nullable constant column is spelled, the same value in
    /// every non-null row. Which of the two a page is depends on whether it carries a value, and that
    /// is a property of the PAGE (its buffer count), not of the descriptor -- so it is decided at
    /// decode time. See `constant_def_buffer_index`.
    bool constant_declares_levels = false;
    /// kRle: how a chunk's run values and run lengths are stored. Set for a plain RLE column; the
    /// chunk decode reads each child as its own encoding says (flat, bitpacked or general), with the
    /// run lengths' width from `rle_length_bits`.
    std::shared_ptr<const page_layout::Compressive> rle_values;
    std::shared_ptr<const page_layout::Compressive> rle_lengths;
    std::uint32_t rle_length_bits = 8;
    /// kVariable written by stock Lance: the page's FSST symbol table, parsed once per column. Empty
    /// `symbol_count` with `passthrough` set is the ordinary case for a small file -- Lance skips FSST
    /// below 32 KiB of input but still wraps the page in the encoding.
    std::optional<fsst::SymbolTable> fsst;
    /// kDict / kDictRle: how the dictionary block itself is compressed. nanolance writes it raw for
    /// `dict` and zstd-framed for `dict-rle`; stock Lance uses LZ4 for a low-cardinality string
    /// column. Reading it from the descriptor is what makes all three decode from the same branch.
    page_layout::BufferScheme dict_scheme = page_layout::BufferScheme::kNone;
    /// kDict: bits per entry when the dictionary block holds FIXED-WIDTH values (`Flat(64)` for a
    /// time64 column, `Flat(128)` for decimal128), and 0 when it holds a variable-width block. The
    /// two are completely different blocks -- a variable-width one starts with an offset header, a
    /// flat one is just the values end to end -- so this is what picks the branch, not a guess from
    /// the column's logical type.
    std::uint32_t dict_value_bits = 0;
    /// kDict: `num_dictionary_items` from the descriptor. Authoritative for a fixed-width dictionary,
    /// whose block carries no count of its own.
    std::uint64_t dict_items = 0;
    /// kFlat over FixedSizeList{N, Flat, has_validity}: each chunk's first buffer is N validity bits
    /// per row (one per element, LSB-first, contiguous across rows) and its second the values.
    std::uint64_t fsl_items = 0;
    bool fsl_item_validity = false;
    /// fixed_size_list<bool, N> (W1k3): FixedSizeList{N, Flat(1)}, each chunk's values N bits a row, LSB first;
    /// they are unpacked to one byte an element, nanolance's bool representation.
    bool fsl_bool = false;
    /// fixed_size_list<fixed_size_list<T, a>, b> (W1a): FixedSizeList{b, FixedSizeList{a, Flat}}. `fsl_items` is then
    /// a*b leaves a row; `fsl_outer_items` is b. A chunk's buffers are [outer validity if fsl_outer_validity]
    /// [leaf validity if fsl_item_validity][values], in that order, all but the values optional.
    std::uint64_t fsl_outer_items = 0;
    bool fsl_outer_validity = false;
    /// kDict / kDictRle: the fixed-width dictionary's entries are themselves FastLanes bit-packed
    /// rather than stored flat. Lance picks this once the entries are narrow enough for packing to
    /// pay -- an int64 column with runs gets it. It comes in two spellings, and they differ only in
    /// where the bit width is written: `InlineBitpacking(N)` puts it at the head of each block,
    /// `Bitpacked{N, Flat(width)}` puts it in the descriptor. Zero means the entries are flat.
    std::uint32_t dict_packed_width = 0;  // set only for the out-of-line spelling
    /// kDict: the indices are `Flat(N)` -- N-bit integers end to end -- rather than FastLanes packed.
    /// Format 2.2 writes them so for a small page of 64-bit values (Flat(32) indices). Zero: packed.
    std::uint32_t dict_flat_index_bits = 0;
    /// kDict: the indices are General{codec, ByteStreamSplit{Flat(32)}} (pylance's layout under
    /// lance-encoding:compression=lz4|zstd). Each chunk is codec-framed, then byte-stream-split; the
    /// codec is value_scheme. Implies dict_flat_index_bits == 32.
    bool dict_index_bss = false;
    /// kDict with packed indices: their unpacked width (an Arrow dictionary's index type: 8, 16, 32
    /// or 64 bits). kDictRle: the width of each run's index. 32 unless the descriptor says otherwise.
    std::uint32_t dict_index_bits = 32;
    bool dict_inline_bitpacked = false;
    bool dict_out_of_line_bitpacked = false;
    /// kVariable: the offset width the descriptor declares for the value block, in bits. Only the
    /// FSST path consults it -- there the block being decoded is the COMPRESSED one, whose offsets
    /// index compressed bytes and need not share the column's own offset width.
    std::uint32_t variable_offset_bits = 0;
    /// Set when the descriptor named something this build does not model, so the error can say what.
    std::string unsupported_reason;
    /// kMiniBlock: how to read each chunk's header. Not a constant -- see miniblock::ChunkShape.
    miniblock::ChunkShape chunk_shape;
};

/// A dictionary block is stored raw, zstd-framed or LZ4-framed depending on who wrote the file:
/// nanolance writes `dict` raw and `dict-rle` zstd-framed, stock Lance uses LZ4 for a
/// low-cardinality string column. The scheme comes from the descriptor (or, for a file with no
/// descriptor, from the fallback classifier), so both dictionary branches share one unwrap.
[[nodiscard]] bool decompress_dictionary_block(page_layout::BufferScheme scheme,
                                               const std::vector<std::uint8_t>& stored,
                                               std::vector<std::uint8_t>& out, std::string& error) {
    switch (scheme) {
        case page_layout::BufferScheme::kNone:
            out.assign(stored.begin(), stored.end());
            return true;
        case page_layout::BufferScheme::kZstd:
            return general::zstd_unframe(stored, out, error);
        case page_layout::BufferScheme::kLz4:
            return lz4_block::decompress_sized(stored, out, error);
        default:
            error = "unsupported dictionary buffer compression";
            return false;
    }
}

/// A page's dictionary, in whichever of its two shapes the descriptor declared.
///
/// `Variable` is a block with an offset header: [u32][u32 bytes_start][u32 offsets...][bytes]. That
/// is what a low-cardinality string column gets. `Flat(N)` is N-bit entries end to end with NO
/// header, which is what Lance builds for a temporal, decimal or integer column once a dictionary
/// pays for itself. Only the descriptor distinguishes them, and reading a flat block as a
/// variable-width one takes its first entry for an offset header.
///
/// Both dictionary branches -- plain indices and RLE'd indices -- parse the same block, so they
/// share this rather than keeping two copies that can drift apart.
using DictionaryBlock = nano_lance::dictionary::Block;

[[nodiscard]] bool decode_dictionary_block(const ColumnEncodingPlan& plan, const std::string& logical_type,
                                           const std::vector<std::uint8_t>& stored, DictionaryBlock& out,
                                           std::string& error) {
    if (!decompress_dictionary_block(plan.dict_scheme, stored, out.bytes, error)) {
        return false;
    }
    dictionary::Shape shape;
    if (plan.dict_value_bits != 0U) {
        shape.fixed_value_bytes = plan.dict_value_bits / 8U;
        // The descriptor and the schema have to agree about how wide a value is. They always do in a
        // file Lance wrote; where they disagree, trusting either one alone would silently shift every
        // value, so refuse instead.
        const auto schema_bytes = lance_logical_type_value_bytes(logical_type);
        if (shape.fixed_value_bytes != schema_bytes) {
            error = "dictionary declares " + std::to_string(shape.fixed_value_bytes) +
                    "-byte values but the column's type is " + std::to_string(schema_bytes) + " bytes wide";
            return false;
        }
        shape.count = plan.dict_items;
        shape.inline_bitpacked = plan.dict_inline_bitpacked;
        shape.out_of_line_bitpacked = plan.dict_out_of_line_bitpacked;
        shape.packed_width = plan.dict_packed_width;
    }
    return dictionary::decode(out, shape, error);
}

/// Decoded dictionary blocks, kept across reads: process-wide, least recently used out first, bounded in bytes by
/// NANOLANCE_DICT_CACHE_MB (default 64; 0 turns it off). A block is a pure function of the file's bytes at its buffer
/// and of the plan fields decode_dictionary_block reads, so a key is the file's name, size and version, the buffer's
/// offset and size, and those fields. A BTREE's index windows each read their page's dictionary, which is zstd-framed
/// and about 1 MB decoded: with this cache a page's dictionary is decoded once, not once per window.
class DictionaryBlockCache {
public:
    std::shared_ptr<const DictionaryBlock> find(const std::string& key) {
        const std::lock_guard<std::mutex> lock(mutex_);
        const auto it = entries_.find(key);
        if (it == entries_.end()) {
            return nullptr;
        }
        lru_.splice(lru_.begin(), lru_, it->second.at);
        return it->second.block;
    }

    void put(const std::string& key, std::shared_ptr<const DictionaryBlock> block, std::uint64_t bytes) {
        const auto budget = budget_bytes();
        const std::lock_guard<std::mutex> lock(mutex_);
        if (bytes > budget || entries_.find(key) != entries_.end()) {
            return;
        }
        while (held_ + bytes > budget && !lru_.empty()) {
            const auto victim = entries_.find(lru_.back());
            held_ -= victim->second.bytes;
            entries_.erase(victim);
            lru_.pop_back();
        }
        lru_.push_front(key);
        entries_.emplace(key, Entry{std::move(block), bytes, lru_.begin()});
        held_ += bytes;
    }

private:
    struct Entry {
        std::shared_ptr<const DictionaryBlock> block;
        std::uint64_t bytes = 0;
        std::list<std::string>::iterator at;
    };

    static std::uint64_t budget_bytes() {
        static const std::uint64_t budget = [] {
            const char* env = std::getenv("NANOLANCE_DICT_CACHE_MB");
            if (env == nullptr || *env == '\0') {
                return std::uint64_t{64} << 20U;
            }
            return static_cast<std::uint64_t>(std::strtoull(env, nullptr, 10)) << 20U;
        }();
        return budget;
    }

    std::mutex mutex_;
    std::list<std::string> lru_;  // most recently used first
    std::unordered_map<std::string, Entry> entries_;
    std::uint64_t held_ = 0;
};

DictionaryBlockCache& dictionary_block_cache() {
    static DictionaryBlockCache cache;
    return cache;
}

/// The decoded dictionary block of `page` (its buffer 2), from the cache when it is there, else read and parsed
/// (and cached). A file without an identity is never cached.
[[nodiscard]] bool dictionary_block_of(const EncodingsIo& io, const pb::ColumnPage& page,
                                       const ColumnEncodingPlan& plan, const std::string& logical_type,
                                       std::shared_ptr<const DictionaryBlock>& out, std::string& error) {
    std::uint64_t size = 0;
    std::int64_t version = 0;
    const bool keyed = io.identity(size, version);
    std::string key;
    if (keyed) {
        key = io.name() + "|" + std::to_string(size) + "|" + std::to_string(version) + "|" +
              std::to_string(page.buffer_offsets[2]) + "|" + std::to_string(page.buffer_sizes[2]) + "|" +
              logical_type + "|" + std::to_string(static_cast<int>(plan.dict_scheme)) + "|" +
              std::to_string(plan.dict_value_bits) + "|" + std::to_string(plan.dict_items) + "|" +
              std::to_string(plan.dict_packed_width) + "|" +
              std::to_string(static_cast<int>(plan.dict_inline_bitpacked)) + "|" +
              std::to_string(static_cast<int>(plan.dict_out_of_line_bitpacked));
        out = dictionary_block_cache().find(key);
        if (out != nullptr) {
            work_stats::add(work_stats::counters().dictionary_cache_hits, 1U);
            return true;
        }
    }
    std::vector<std::uint8_t> stored;
    if (!io.read(page.buffer_offsets[2], page.buffer_sizes[2], stored, error)) {
        return false;
    }
    auto block = std::make_shared<DictionaryBlock>();
    if (!decode_dictionary_block(plan, logical_type, stored, *block, error)) {
        return false;
    }
    work_stats::add(work_stats::counters().dictionary_blocks_decoded, 1U);
    if (keyed) {
        dictionary_block_cache().put(key, block,
                                     block->bytes.size() + block->ranges.size() * sizeof(block->ranges[0]) + 64U);
    }
    out = std::move(block);
    return true;
}

/// Appends `count` fixed_size_list ELEMENT validity bits, read LSB-first from the start of `src`, at
/// element `at` of `out.item_validity`. `src == nullptr` appends valid elements. The
/// bitmap is materialized lazily: nothing is stored until the first null element, at which point
/// every element before it is filled in as valid.
void append_element_bits(std::vector<std::uint8_t>& bits, std::uint64_t& null_count, const std::uint8_t* src,
                         std::uint64_t count, std::uint64_t at) {
    namespace col = ::nanom::columnar;
    if (src == nullptr) {
        if (!bits.empty()) {
            bits.resize(static_cast<std::size_t>((at + count + 7U) / 8U), 0U);
            col::set_bits(bits.data(), static_cast<std::size_t>(at), static_cast<std::size_t>(count));
        }
        return;
    }
    const auto valid = col::count_bits(src, 0U, static_cast<std::size_t>(count));
    if (bits.empty()) {
        if (valid == count) {
            return;  // still all valid
        }
        // Materialize: every element before this run was valid.
        bits.assign(static_cast<std::size_t>((at + 7U) / 8U), 0U);
        col::set_bits(bits.data(), 0U, static_cast<std::size_t>(at));
    }
    bits.resize(static_cast<std::size_t>((at + count + 7U) / 8U), 0U);
    (void)col::copy_bits(std::span<const std::byte>(reinterpret_cast<const std::byte*>(src),
                                                    static_cast<std::size_t>((count + 7U) / 8U)),
                         static_cast<std::size_t>(count), std::as_writable_bytes(std::span(bits)),
                         static_cast<std::size_t>(at));  // both sized above, so it cannot refuse
    null_count += count - valid;
}

void append_item_validity(ColumnValues& out, const std::uint8_t* src, std::uint64_t count, std::uint64_t at) {
    append_element_bits(out.item_validity, out.item_null_count, src, count, at);
}

/// What decoding one FullZip page needs, derived from THAT page's descriptor. Not hoisted to the
/// column: every page carries its own descriptor, and with it its own FSST symbol table and its own
/// nullability, so the first page's values are not the second page's.
///
/// Byte layout (verified against page buffer sizes; see notes/ROADMAP.md, B1): each row is a control
/// word of 0/1/2/4 bytes holding its definition level, then either a fixed-width value slot -- present
/// even for a null row -- or, for a valid variable-width row only, a length prefix and the bytes.
///
/// A list page (`bits_rep > 0`, C8) has one control word per LEVEL, not per row: the word is
/// `rep << bits_def | def` (`ControlWordIterator` in Lance's `repdef.rs`). A level whose definition is
/// above `max_visible_def` -- an empty or null list -- is the control word alone; every other level
/// is laid out exactly like a non-list row.
struct FullZipPageParams {
    std::size_t control_bytes = 0;
    std::uint32_t bits_rep = 0;
    std::uint32_t bits_def = 0;
    /// Levels (control words) and value-carrying levels in the page; both the row count without lists.
    std::uint64_t levels = 0;
    std::uint64_t visible = 0;
    /// Highest definition level that still owns a value slot: the item's and any structs' below the
    /// innermost list. Everything above it is an empty or null list.
    std::uint32_t max_visible_def = 0xFFFFU;
    std::size_t value_bytes = 0;   // fixed width; 0 for variable width
    std::size_t length_bytes = 0;  // variable width: the length prefix, 4 or 8; 0 for fixed width
    std::optional<fsst::SymbolTable> fsst;
    /// Variable width: General{zstd | lz4} around the values -- each value compressed on its own, as
    /// Lance writes large binary (images, audio): zstd as [u64 raw size][frame], lz4 as [u32][block].
    page_layout::BufferScheme value_scheme = page_layout::BufferScheme::kNone;
    /// fixed_size_list with element validity: each slot starts with ceil(items/8) bytes of per-element
    /// validity bits, then the items. `value_bytes` counts both.
    std::uint64_t items = 0;
    std::size_t item_validity_bytes = 0;
    /// fixed_size_list whose items are a Constant: each slot holds no item bytes of its own (only the
    /// value's width when the Constant has a value). Every item of the output is `constant_item`: the
    /// value, or zeros at the schema's width when there is no value (validity makes those null).
    bool constant_items = false;
    std::vector<std::uint8_t> constant_item;
    /// fixed_size_list<fixed_size_list> with Constant leaves (W1a): `items` is then the a*b leaves a row, and
    /// `outer_items` the b inner lists. Each slot is [outer validity, ceil(b/8) bytes][leaf validity, the rest of
    /// item_validity_bytes]; no leaf value bytes. Zero `outer_items` means no outer level.
    std::uint64_t outer_items = 0;
    std::size_t outer_validity_bytes = 0;
    /// Fixed width: the bytes a row occupies in the output. Equal to value_bytes - item_validity_bytes
    /// except for constant items, whose output is wider than their slot.
    std::size_t out_row_bytes = 0;

    full_zip::RowShape shape() const { return {bits_rep, bits_def, max_visible_def, value_bytes, length_bytes}; }
};

/// Appends one fixed-width row's output from its slot bytes [begin, end). Constant items send no bytes
/// of their own: the output is the constant item once per item, whatever the slot holds.
void append_fixed_row(std::vector<std::uint8_t>& out, const std::uint8_t* begin, const std::uint8_t* end,
                      const FullZipPageParams& params) {
    if (!params.constant_items) {
        out.insert(out.end(), begin, end);
        return;
    }
    for (std::uint64_t i = 0; i < params.items; ++i) {
        out.insert(out.end(), params.constant_item.begin(), params.constant_item.end());
    }
}

/// Room for a FullZip page's variable-width values at once, given `encoded` bytes of them: growing
/// value by value doubled the buffer a dozen times over a page, each a fresh mapping to fault in and
/// copy into. FSST decodes at most 8 bytes per code, so that bound is exact; the pages of it never
/// written are never faulted in.
void reserve_full_zip_values(std::vector<std::uint8_t>& data, const FullZipPageParams& params, std::size_t encoded) {
    constexpr std::uint64_t kReserveCap = std::uint64_t{256} << 20U;
    const std::uint64_t expand =
        params.fsst ? 8U : (params.value_scheme != page_layout::BufferScheme::kNone ? 4U : 1U);
    reserve_more(data, static_cast<std::size_t>(std::min<std::uint64_t>(encoded * expand, kReserveCap)));
}

/// The levels (control words) in `data`, a run of whole rows of a FullZip list page, and how many of
/// them carry a value -- what the page's layout states for the page as a whole.
bool count_full_zip_levels(const std::vector<std::uint8_t>& data, const FullZipPageParams& params,
                           std::uint64_t& levels, std::uint64_t& visible, std::string& why) {
    return full_zip::count_levels(data, params.shape(), levels, visible, why);
}

/// Set while a nested Blob v2 column is decoded (decode_nested_blob_column): its descriptor pages
/// store each row's packed descriptor struct (Lance's variable PackedStruct, CompressiveEncoding field
/// 13) behind a length prefix, which is read as the row's bytes.
thread_local bool g_blob_descriptor_values = false;

/// Set while a variable-width packed struct's column is decoded (decode_lance_packed_struct_child*): its FullZip
/// pages' VariablePackedStruct values are read as their row bytes, which take_variable_packed_child splits.
thread_local bool g_packed_variable_values = false;

/// Fills `out` from a FullZip layout, or explains why it cannot be read.
bool full_zip_page_params(const page_layout::PageLayout& layout, std::uint64_t page_rows,
                          FullZipPageParams& out, std::string& why, std::size_t schema_row_bytes = 0) {
    out = FullZipPageParams{};
    if (layout.kind != page_layout::LayoutKind::kFullZip) {
        why = "a FullZip column has a page with a different layout";
        return false;
    }
    const auto& fz = layout.full_zip;
    // The layers decide what the levels can mean: which carry definition levels, and whether there is
    // a list (so repetition). decode_nested_column unravels them; here they only have to agree with
    // the control word's widths.
    bool any_def_layer = false;
    bool any_list = false;
    std::uint32_t max_visible_def = 0;
    for (const auto layer : fz.layers) {
        if (layer < repdef::kAllValidItem || layer > repdef::kNullAndEmptyList) {
            why = "unsupported FullZip layer set";
            return false;
        }
        const std::uint32_t def_levels = layer == repdef::kAllValidItem || layer == repdef::kAllValidList ? 0U
                                         : layer == repdef::kNullAndEmptyList                             ? 2U
                                                                                                          : 1U;
        any_def_layer = any_def_layer || def_levels != 0U;
        if (!any_list && repdef::is_list_layer(layer)) {
            any_list = true;
            out.max_visible_def = max_visible_def;
        }
        max_visible_def += def_levels;
    }
    // A layer that can be null may still see only valid levels on this page (Lance then writes no
    // definition bits), but definition bits with no layer to give them meaning are corrupt.
    if (fz.layers.empty() || fz.bits_def > 16U || fz.bits_rep > 16U || (fz.bits_def != 0U && !any_def_layer)) {
        why = "FullZip definition bits do not match its layers";
        return false;
    }
    if ((fz.bits_rep != 0U) != any_list) {
        why = "FullZip repetition bits do not match its layers";
        return false;
    }
    if (fz.bits_rep == 0U) {
        if (fz.num_items != page_rows || fz.num_visible_items != page_rows) {
            why = "FullZip page declares " + std::to_string(fz.num_items) + " items (" +
                  std::to_string(fz.num_visible_items) + " visible) for " + std::to_string(page_rows) + " rows";
            return false;
        }
    } else if (fz.num_visible_items > fz.num_items || fz.num_items < page_rows) {
        // Every row starts with a level, and only some levels carry values.
        why = "FullZip page declares " + std::to_string(fz.num_items) + " levels (" +
              std::to_string(fz.num_visible_items) + " with values) for " + std::to_string(page_rows) + " rows";
        return false;
    }
    out.levels = fz.num_items;
    out.visible = fz.num_visible_items;
    out.bits_rep = fz.bits_rep;
    out.bits_def = fz.bits_def;
    out.control_bytes = full_zip::control_bytes(fz.bits_rep, fz.bits_def);

    const auto* values = fz.value_compression.get();
    if (values == nullptr) {
        why = "FullZip page has no value compression";
        return false;
    }
    if (fz.bits_per_offset != 0U) {
        if (fz.bits_per_offset != 32U && fz.bits_per_offset != 64U) {
            why = "unsupported FullZip length width of " + std::to_string(fz.bits_per_offset) + " bits";
            return false;
        }
        out.length_bytes = fz.bits_per_offset / 8U;
        // Per-value compression: Variable is the bytes as they are; Fsst compresses each value on
        // its own, against this page's symbol table.
        if (values->kind == page_layout::CompressiveKind::kFsst) {
            fsst::SymbolTable table;
            if (!fsst::parse_symbol_table(values->symbol_table, table, why)) {
                return false;
            }
            out.fsst = table;
            values = values->values.get();
        } else if (values->kind == page_layout::CompressiveKind::kGeneral) {
            if (values->scheme != page_layout::BufferScheme::kZstd && values->scheme != page_layout::BufferScheme::kLz4) {
                why = "unsupported FullZip value compression scheme " + std::to_string(values->wire_scheme);
                return false;
            }
            out.value_scheme = values->scheme;
            values = values->values.get();
        }
        if ((g_blob_descriptor_values || g_packed_variable_values) && values != nullptr &&
            values->kind == page_layout::CompressiveKind::kVariablePackedStruct) {
            // A blob descriptor (kind, position, size, blob_id, uri), or a variable-width packed struct's row: read as
            // its bytes.
            return true;
        }
        if (values == nullptr || values->kind != page_layout::CompressiveKind::kVariable) {
            why = "unsupported FullZip value compression";
            return false;
        }
        return true;
    }
    if (fz.bits_per_value == 0U || fz.bits_per_value % 8U != 0U) {
        why = "FullZip value width of " + std::to_string(fz.bits_per_value) + " bits is not whole bytes";
        return false;
    }
    out.value_bytes = fz.bits_per_value / 8U;
    // The slot is either one flat value, or a fixed_size_list's N flat items back to back. Either way
    // the declared width has to be exactly what the value encoding says, or the stride is wrong.
    std::uint64_t described_bits = 0;
    if (values->kind == page_layout::CompressiveKind::kFlat) {
        described_bits = values->bits_per_value;
    } else if (values->kind == page_layout::CompressiveKind::kFixedSizeList && values->values != nullptr &&
               values->values->kind == page_layout::CompressiveKind::kFixedSizeList &&
               values->values->items_per_value != 0U && values->values->values != nullptr &&
               values->values->values->kind == page_layout::CompressiveKind::kConstant &&
               !values->values->values->has_constant_value && values->items_per_value != 0U) {
        // fixed_size_list<fixed_size_list<T, a>, b> whose leaves are a null Constant (W1a): no value bytes, only
        // the outer validity (b bits) and the leaf validity (a*b bits), each padded to whole bytes.
        const std::uint64_t outer = values->items_per_value;
        std::uint64_t leaves = 0;
        if (!checked_mul(outer, values->values->items_per_value, leaves) || leaves == 0U) {
            why = "unsupported FullZip value compression";
            return false;
        }
        const std::uint64_t outer_bytes = values->has_validity ? (outer + 7U) / 8U : 0U;
        const std::uint64_t leaf_bytes = values->values->has_validity ? (leaves + 7U) / 8U : 0U;
        if (outer_bytes * 8U + leaf_bytes * 8U != fz.bits_per_value) {
            why = "unsupported FullZip value compression";
            return false;
        }
        out.constant_items = true;
        out.items = leaves;
        out.outer_items = outer;
        out.outer_validity_bytes = static_cast<std::size_t>(outer_bytes);
        out.item_validity_bytes = static_cast<std::size_t>(outer_bytes + leaf_bytes);
        out.value_bytes = fz.bits_per_value / 8U;
        // Every leaf is null, so its output is zeros at the schema's leaf width (validity makes them null). A
        // caller that does not state the schema's width (the page's shape check) gets no item bytes; the read
        // path always states it.
        if (schema_row_bytes != 0U) {
            if (schema_row_bytes % leaves != 0U) {
                why = "unsupported FullZip value compression";
                return false;
            }
            out.constant_item.assign(static_cast<std::size_t>(schema_row_bytes / leaves), 0U);
            out.out_row_bytes = static_cast<std::size_t>(schema_row_bytes);
        }
        return true;
    } else if (values->kind == page_layout::CompressiveKind::kFixedSizeList && values->values != nullptr &&
               values->values->kind == page_layout::CompressiveKind::kFixedSizeList &&
               values->values->items_per_value != 0U && values->values->values != nullptr &&
               values->values->values->kind == page_layout::CompressiveKind::kFlat && values->items_per_value != 0U &&
               values->values->values->bits_per_value != 0U && values->values->values->bits_per_value % 8U == 0U) {
        // fixed_size_list<fixed_size_list<T, a>, b> of a flat T (FullZip: pylance writes it for rows of 256 bytes or
        // more): the slot is [outer validity, ceil(b/8) bytes, when the outer level has validity][leaf validity,
        // ceil(a*b/8) bytes, when the leaves have it][the a*b leaves], the layout the W1a constant case reads too.
        const std::uint64_t outer = values->items_per_value;
        const std::uint64_t inner = values->values->items_per_value;
        std::uint64_t leaves = 0;
        std::uint64_t leaf_bits = 0;
        if (!checked_mul(outer, inner, leaves) || leaves == 0U ||
            !checked_mul(leaves, values->values->values->bits_per_value, leaf_bits)) {
            why = "unsupported FullZip value compression";
            return false;
        }
        const std::uint64_t outer_bytes = values->has_validity ? (outer + 7U) / 8U : 0U;
        const std::uint64_t leaf_bytes = values->values->has_validity ? (leaves + 7U) / 8U : 0U;
        if (outer_bytes * 8U + leaf_bytes * 8U + leaf_bits != fz.bits_per_value) {
            why = "unsupported FullZip value compression";
            return false;
        }
        out.outer_items = outer;
        out.outer_validity_bytes = static_cast<std::size_t>(outer_bytes);
        out.items = leaves;
        out.item_validity_bytes = static_cast<std::size_t>(outer_bytes + leaf_bytes);
        out.out_row_bytes = static_cast<std::size_t>(leaf_bits / 8U);
        return true;
    } else if (values->kind == page_layout::CompressiveKind::kFixedSizeList && values->values != nullptr &&
               values->values->kind == page_layout::CompressiveKind::kConstant && values->items_per_value != 0U) {
        // Constant items: the slot carries the value's bytes per item when there is a value, none when
        // there is not (the items are all null). The output's item width is the value's, or the
        // schema's when there is no value to say.
        const auto& constant = *values->values;
        const std::uint64_t slot_item_bytes = constant.has_constant_value ? constant.constant_value.size() : 0U;
        const std::uint64_t validity_bytes = values->has_validity ? (values->items_per_value + 7U) / 8U : 0U;
        std::uint64_t item_slot_bits = 0;
        if (!checked_mul(values->items_per_value, slot_item_bytes * 8U, item_slot_bits) ||
            item_slot_bits > std::numeric_limits<std::uint64_t>::max() - validity_bytes * 8U) {
            why = "unsupported FullZip value compression";
            return false;
        }
        described_bits = item_slot_bits + validity_bytes * 8U;
        out.constant_items = true;
        out.items = values->items_per_value;
        out.item_validity_bytes = static_cast<std::size_t>(validity_bytes);
        if (constant.has_constant_value) {
            out.constant_item = constant.constant_value;
        } else if (schema_row_bytes != 0U && schema_row_bytes % values->items_per_value == 0U) {
            // The schema's row is items x item width; a row that does not split evenly is left to the
            // caller's width check.
            out.constant_item.assign(schema_row_bytes / values->items_per_value, 0U);
        }
        out.out_row_bytes = static_cast<std::size_t>(values->items_per_value) * out.constant_item.size();
        if (described_bits != fz.bits_per_value) {
            why = "unsupported FullZip value compression";
            return false;
        }
        return true;
    } else if (values->kind == page_layout::CompressiveKind::kFixedSizeList && values->values != nullptr &&
               values->values->kind == page_layout::CompressiveKind::kFlat && values->items_per_value != 0U &&
               values->values->bits_per_value % 8U == 0U) {
        // With element validity the slot is [ceil(N/8) bytes of bits][N items]; Lance's
        // bits_per_value counts both (a nullable 768 x float32 vector is 25344 bits).
        const std::uint64_t validity_bytes = values->has_validity ? (values->items_per_value + 7U) / 8U : 0U;
        if (!checked_mul(values->items_per_value, static_cast<std::uint64_t>(values->values->bits_per_value),
                         described_bits) ||
            described_bits > std::numeric_limits<std::uint64_t>::max() - validity_bytes * 8U) {
            described_bits = 0;
        } else {
            described_bits += validity_bytes * 8U;
            out.items = values->items_per_value;
            out.item_validity_bytes = static_cast<std::size_t>(validity_bytes);
        }
    }
    if (described_bits != fz.bits_per_value) {
        why = "unsupported FullZip value compression";
        return false;
    }
    out.out_row_bytes = out.value_bytes - out.item_validity_bytes;
    return true;
}

namespace {

// Each step of classify_from_descriptor returns true when the plan is complete (supported or not) and false
// when the next step goes on.
bool refuse(ColumnEncodingPlan& out, std::string reason) {
    out.kind = ColumnEncodingKind::kUnsupported;
    out.unsupported_reason = std::move(reason);
    return true;
}

// ConstantLayout, FullZip, or a layout this reader does not take. False for a MiniBlock page.
bool classify_other_layouts(const page_layout::PageLayout& layout, const pb::ColumnMetadata& column_metadata,
                            ColumnEncodingPlan& out) {
    if (layout.kind == page_layout::LayoutKind::kConstant) {
        out.kind = ColumnEncodingKind::kConstant;
        out.constant_inline_value = layout.constant.inline_value;
        // A ConstantLayout that declares definition levels and holds no value is how Lance writes a
        // column whose every row is null -- there is no repeated value to store, only the fact that
        // there is none.
        out.constant_declares_levels = page_layout::layers_have_definition_levels(layout.constant.layers);
        return true;
    }
    if (layout.kind == page_layout::LayoutKind::kFullZip) {
        // Validate against the first page so an unreadable column is refused before anything is
        // read, with the reason. Decode re-derives the parameters page by page.
        FullZipPageParams params;
        std::string why;
        if (!full_zip_page_params(layout, column_metadata.pages.front().length, params, why)) {
            return refuse(out, "unsupported page layout: " + page_layout::describe(layout) + " (" + why + ")");
        }
        out.kind = ColumnEncodingKind::kFullZip;
        return true;
    }
    if (layout.kind != page_layout::LayoutKind::kMiniBlock) {
        return refuse(out, "unsupported page layout: " + page_layout::describe(layout));
    }
    return false;
}

// The chunk header's shape, taken from the same three descriptor fields Lance's decoder reads it from.
// `has_definition` keys off the presence of `def_compression` (f2) rather than off `layers`, because that is
// what decides whether the header carries a `def_size` slot -- read it from the wrong field and every byte
// after it is misplaced.
bool classify_chunk_shape(page_layout::PageLayout& layout, ColumnEncodingPlan& out) {
    out.chunk_shape.has_repetition = layout.mini_block.has_repetition;
    out.chunk_shape.has_definition = layout.mini_block.repdef_compression != nullptr;
    out.chunk_shape.large_buffer_sizes = layout.mini_block.has_large_chunk;
    // A descriptor that omits `num_buffers` (f7) leaves it 0. Two is what this reader assumed for
    // years and what every page it has been able to read actually has, so keep that rather than
    // deciding a page has no buffers at all.
    out.chunk_shape.num_buffers = layout.mini_block.num_buffers != 0U ? layout.mini_block.num_buffers : 2U;

    if (page_layout::layers_have_definition_levels(layout.mini_block.layers)) {
        if (layout.mini_block.repdef_compression == nullptr) {
            return refuse(out, "page declares definition levels but no encoding for them");
        }
        out.repdef = std::shared_ptr<page_layout::Compressive>(layout.mini_block.repdef_compression.release());
    }
    if (layout.mini_block.value_compression == nullptr) {
        return refuse(out, "page layout has no value compression");
    }
    return false;
}

// A dictionary of fixed-width entries, in one of its two spellings. `Flat(N)` is the entries end to end --
// `Flat(64)` for time64 past 1024 rows, `Flat(128)` for decimal128 past 20000. `InlineBitpacking(N)` is the
// same entries FastLanes-packed, which Lance picks once they are narrow enough for packing to pay: an int64
// column with runs and a couple of hundred distinct values gets it. Neither has the offset header the
// variable-width path reads.
bool classify_fixed_width_dictionary(const page_layout::PageLayout& layout, const page_layout::Compressive& dict,
                                     ColumnEncodingPlan& out) {
    if (dict.bits_per_value == 0U || dict.bits_per_value % 8U != 0U) {
        return refuse(out, "dictionary values are " + std::to_string(dict.bits_per_value) +
                               " bits, which is not a whole number of bytes, in " + page_layout::describe(layout));
    }
    out.dict_value_bits = dict.bits_per_value;
    out.dict_items = layout.mini_block.num_dictionary_items;
    out.dict_inline_bitpacked = dict.kind == page_layout::CompressiveKind::kInlineBitpacking;
    if (dict.kind == page_layout::CompressiveKind::kBitpacked) {
        // `Bitpacked{uncompressed_bits, Flat(width)}`: the packed width lives in the descriptor, so there is no
        // width word to read at the head of each block. Lance switches to this spelling from the inline one as
        // the dictionary grows -- an int64 column with runs gets InlineBitpacking at a few hundred entries and
        // this past a couple of thousand.
        if (dict.values == nullptr || dict.values->kind != page_layout::CompressiveKind::kFlat) {
            return refuse(out, "unsupported dictionary encoding in " + page_layout::describe(layout));
        }
        out.dict_out_of_line_bitpacked = true;
        out.dict_packed_width = dict.values->bits_per_value;
    }
    return false;
}

// The dictionary block is read as a variable-width (or flat) block, optionally behind one zstd frame -- that is
// exactly what nanolance's own `dict` and `dict-rle` pages carry. Stock Lance may compress it with something
// else: a unicode-heavy string column comes back as General{LZ4, Variable}, and decoding that as raw produced
// "dict block header invalid", which names the symptom rather than the cause. Refuse by encoding instead.
bool classify_dictionary(const page_layout::PageLayout& layout, ColumnEncodingPlan& out) {
    const auto* dict = layout.mini_block.dictionary.get();
    if (dict->kind == page_layout::CompressiveKind::kGeneral) {
        switch (dict->scheme) {
            case page_layout::BufferScheme::kNone:
            case page_layout::BufferScheme::kZstd:
            case page_layout::BufferScheme::kLz4:
                out.dict_scheme = dict->scheme;
                break;
            default:
                return refuse(out, "unsupported dictionary encoding in " + page_layout::describe(layout));
        }
        dict = dict->values.get();
    }
    const bool dict_is_fixed_width =
        dict != nullptr && (dict->kind == page_layout::CompressiveKind::kFlat ||
                            dict->kind == page_layout::CompressiveKind::kInlineBitpacking ||
                            dict->kind == page_layout::CompressiveKind::kBitpacked);
    if (dict == nullptr || (dict->kind != page_layout::CompressiveKind::kVariable && !dict_is_fixed_width)) {
        return refuse(out, "unsupported dictionary encoding in " + page_layout::describe(layout));
    }
    return dict_is_fixed_width && classify_fixed_width_dictionary(layout, *dict, out);
}

// General{scheme, inner} is a wrapper: unwrap it (moving `inner` to its values) and remember whether it
// compresses.
bool unwrap_general(const page_layout::PageLayout& layout, const page_layout::Compressive*& inner,
                    ColumnEncodingPlan& out) {
    if (inner->scheme == page_layout::BufferScheme::kUnknownScheme) {
        return refuse(out, "unsupported buffer compression in " + page_layout::describe(layout));
    }
    out.value_scheme = inner->scheme;
    out.zstd = inner->scheme == page_layout::BufferScheme::kZstd;
    if (inner->values == nullptr) {
        return refuse(out, "General encoding has no inner values");
    }
    inner = inner->values.get();
    return false;
}

bool compressed_by_zstd_or_lz4(const ColumnEncodingPlan& out) {
    return out.value_scheme == page_layout::BufferScheme::kZstd || out.value_scheme == page_layout::BufferScheme::kLz4;
}

// The value encoding's outer General wrapper, and the byte-stream-split pages that live directly under it.
bool classify_general_values(const page_layout::PageLayout& layout, bool has_dictionary,
                             const page_layout::Compressive*& inner, ColumnEncodingPlan& out) {
    if (unwrap_general(layout, inner, out)) {
        return true;
    }
    if (inner->kind != page_layout::CompressiveKind::kByteStreamSplit) {
        return false;
    }
    if (has_dictionary) {
        // Dictionary indices under lance-encoding:compression: General{codec, ByteStreamSplit{Flat(32)}}.
        // The index chunk decode un-frames and un-transposes each chunk (see dict_index_bss).
        if (!compressed_by_zstd_or_lz4(out) || inner->values == nullptr ||
            inner->values->kind != page_layout::CompressiveKind::kFlat || inner->values->bits_per_value != 32U) {
            return refuse(out, "unsupported dictionary index encoding in " + page_layout::describe(layout));
        }
        out.kind = ColumnEncodingKind::kDict;
        out.dict_flat_index_bits = 32U;
        out.dict_index_bss = true;
        return true;
    }
    // The byte-stream-split path un-frames each chunk itself (zstd or LZ4); it has no other framing to fall back
    // on, so a differently-compressed one is refused rather than read as raw planes.
    if (!compressed_by_zstd_or_lz4(out)) {
        return refuse(out, "unsupported buffer compression in " + page_layout::describe(layout));
    }
    out.kind = ColumnEncodingKind::kBssZstd;
    return true;
}

// Fsst{symbol_table, values} wraps the real value encoding. Unwrap it the same way General is unwrapped,
// keeping the symbol table for the decode loop: stock Lance puts every string and binary column inside this, so
// refusing it was refusing utf8 from pylance outright.
bool unwrap_fsst(const page_layout::PageLayout& layout, const page_layout::Compressive*& inner,
                 ColumnEncodingPlan& out) {
    fsst::SymbolTable table;
    std::string table_error;
    if (!fsst::parse_symbol_table(inner->symbol_table, table, table_error)) {
        return refuse(out, table_error);
    }
    out.fsst = table;
    if (inner->values == nullptr) {
        return refuse(out, "Fsst encoding has no inner values");
    }
    inner = inner->values.get();
    // Fsst's own values may in turn be General(zstd)-wrapped.
    return inner->kind == page_layout::CompressiveKind::kGeneral && unwrap_general(layout, inner, out);
}

bool is_index_width(std::uint32_t bits) { return bits == 8U || bits == 16U || bits == 32U || bits == 64U; }

void classify_rle(const page_layout::Compressive& inner, bool has_dictionary, ColumnEncodingPlan& out) {
    out.kind = has_dictionary ? ColumnEncodingKind::kDictRle : ColumnEncodingKind::kRle;
    // Both children are kept, for a plain RLE chunk and a dictionary's RLE indices alike: each buffer's encoding
    // and the run-length width come from the page, as Lance's writer picks them (decode_rle_chunk).
    if (inner.values != nullptr && inner.lengths != nullptr) {
        out.rle_values = page_layout::clone(*inner.values);
        out.rle_lengths = page_layout::clone(*inner.lengths);
        const auto bits = child_block::value_bits(*inner.lengths);
        out.rle_length_bits = bits != 0U ? bits : 8U;
    }
    if (has_dictionary && inner.values != nullptr) {
        // The indices' width: the uncompressed bits of a Flat or bitpacked index run (8, 16, 32 or 64).
        const auto index_bits = child_block::value_bits(*inner.values);
        if (is_index_width(index_bits)) {
            out.dict_index_bits = index_bits;
        }
    }
}

void classify_flat(const page_layout::PageLayout& layout, const page_layout::Compressive& inner, bool has_dictionary,
                   ColumnEncodingPlan& out) {
    if (has_dictionary) {
        // Dictionary indices stored flat. Read as values they were the wrong width (or, when it happened to
        // match, the indices themselves).
        if (!is_index_width(inner.bits_per_value)) {
            refuse(out, "dictionary indices of " + std::to_string(inner.bits_per_value) + " bits in " +
                            page_layout::describe(layout));
            return;
        }
        out.kind = ColumnEncodingKind::kDict;
        out.dict_flat_index_bits = inner.bits_per_value;
        return;
    }
    // bool is Flat{bits_per_value: 1}; that IS how stock Lance represents it, so the descriptor distinguishes it
    // from a byte-wide flat column with no help from metadata.
    out.kind = inner.bits_per_value == 1U ? ColumnEncodingKind::kBoolPacked : ColumnEncodingKind::kFlat;
}

bool whole_byte_flat(const page_layout::Compressive* c) {
    return c != nullptr && c->kind == page_layout::CompressiveKind::kFlat && c->bits_per_value % 8U == 0U &&
           c->bits_per_value != 0U;
}

// FixedSizeList{b, FixedSizeList{a, Flat(bits)}} (W1a): a*b values a row, with the outer list's validity (b bits a
// row) and the inner's (a*b bits a row) ahead of them when present.
bool classify_fsl_of_fsl(const page_layout::Compressive& inner, ColumnEncodingPlan& out) {
    const auto* leaf = inner.values.get();
    if (leaf == nullptr || leaf->kind != page_layout::CompressiveKind::kFixedSizeList ||
        !whole_byte_flat(leaf->values.get()) || inner.items_per_value == 0U || leaf->items_per_value == 0U) {
        return false;
    }
    const std::uint32_t outer_bits = inner.has_validity ? 1U : 0U;
    const std::uint32_t leaf_bits = leaf->has_validity ? 1U : 0U;
    if (out.chunk_shape.num_buffers != 1U + outer_bits + leaf_bits) {
        return false;
    }
    out.kind = ColumnEncodingKind::kFlat;
    out.fsl_outer_items = inner.items_per_value;
    out.fsl_outer_validity = inner.has_validity;
    out.fsl_items = inner.items_per_value * leaf->items_per_value;
    out.fsl_item_validity = leaf->has_validity;
    return true;
}

// FixedSizeList{N, Flat(b)}: each row is N flat values back to back, which the flat path reads as one N*b-bit
// value once the column's width is N elements (see lance_logical_type_value_bytes). Item-level validity and
// packed items are refused by name rather than read as flat bytes. With has_validity the chunk carries two
// buffers, element bits then values.
void classify_fixed_size_list(const page_layout::PageLayout& layout, const page_layout::Compressive& inner,
                              bool has_dictionary, ColumnEncodingPlan& out) {
    const bool plain = !has_dictionary && out.value_scheme == page_layout::BufferScheme::kNone && !out.fsst;
    const bool validity_fits = !inner.has_validity || out.chunk_shape.num_buffers == 2U;
    if (plain && whole_byte_flat(inner.values.get()) && inner.items_per_value != 0U && validity_fits) {
        out.kind = ColumnEncodingKind::kFlat;
        out.fsl_items = inner.items_per_value;
        out.fsl_item_validity = inner.has_validity;
        return;
    }
    if (plain && classify_fsl_of_fsl(inner, out)) {
        return;
    }
    // FixedSizeList{N, Flat(1)}: N bools a row, bit-packed across the chunk (W1k3).
    if (plain && inner.values != nullptr && inner.values->kind == page_layout::CompressiveKind::kFlat &&
        inner.values->bits_per_value == 1U && inner.items_per_value != 0U && validity_fits) {
        out.kind = ColumnEncodingKind::kFlat;
        out.fsl_items = inner.items_per_value;
        out.fsl_item_validity = inner.has_validity;
        out.fsl_bool = true;
        return;
    }
    refuse(out, "unsupported fixed_size_list encoding " + page_layout::describe(layout));
}

void classify_values(const page_layout::PageLayout& layout, const page_layout::Compressive& inner,
                     bool has_dictionary, ColumnEncodingPlan& out) {
    switch (inner.kind) {
        case page_layout::CompressiveKind::kRle:
            classify_rle(inner, has_dictionary, out);
            return;
        case page_layout::CompressiveKind::kInlineBitpacking:
            out.kind = has_dictionary ? ColumnEncodingKind::kDict : ColumnEncodingKind::kBitpack;
            if (has_dictionary && is_index_width(inner.bits_per_value)) {
                out.dict_index_bits = inner.bits_per_value;
            }
            return;
        case page_layout::CompressiveKind::kVariable:
            out.kind = ColumnEncodingKind::kVariable;
            out.variable_offset_bits = inner.values == nullptr ? 0U : inner.values->bits_per_value;
            return;
        case page_layout::CompressiveKind::kFlat:
            classify_flat(layout, inner, has_dictionary, out);
            return;
        case page_layout::CompressiveKind::kFixedSizeList:
            classify_fixed_size_list(layout, inner, has_dictionary, out);
            return;
        default:
            refuse(out, "unsupported encoding " + page_layout::describe(layout) + " (CompressiveEncoding variant " +
                            std::to_string(inner.wire_field) + ")");
            return;
    }
}

}  // namespace

/// Classify from the page descriptor alone. Returns false when the column carries no descriptor (an
/// older nanolance file), leaving the caller to fall back to the field metadata.
bool classify_from_descriptor(const pb::ColumnMetadata& column_metadata, ColumnEncodingPlan& out) {
    if (column_metadata.pages.empty() || column_metadata.pages.front().encoding.empty()) {
        return false;
    }
    page_layout::PageLayout layout;
    std::string parse_error;
    if (!page_layout::decode_page_layout(column_metadata.pages.front().encoding, layout, parse_error)) {
        refuse(out, parse_error);
        return true;
    }
    if (classify_other_layouts(layout, column_metadata, out) || classify_chunk_shape(layout, out)) {
        return true;
    }
    const bool has_dictionary = layout.mini_block.dictionary != nullptr;
    if (has_dictionary && classify_dictionary(layout, out)) {
        return true;
    }
    const page_layout::Compressive* inner = layout.mini_block.value_compression.get();
    if (inner->kind == page_layout::CompressiveKind::kGeneral && classify_general_values(layout, has_dictionary, inner, out)) {
        return true;
    }
    if (inner->kind == page_layout::CompressiveKind::kFsst && unwrap_fsst(layout, inner, out)) {
        return true;
    }
    classify_values(layout, *inner, has_dictionary, out);
    return true;
}

/// The legacy classification, from nanolance-private field metadata. Kept as the fallback.
ColumnEncodingPlan classify_from_metadata(const pb::Field& field) {
    ColumnEncodingPlan plan;
    if (field_metadata_equals(field, "nanolance:packing", "constant")) {
        plan.kind = ColumnEncodingKind::kConstant;
    } else if (field_metadata_equals(field, "nanolance:packing", "rle")) {
        plan.kind = ColumnEncodingKind::kRle;
    } else if (field_metadata_equals(field, "nanolance:packing", "dict-rle")) {
        plan.kind = ColumnEncodingKind::kDictRle;
        plan.dict_scheme = page_layout::BufferScheme::kZstd;  // what page_layout_bytes_dict_rle writes
    } else if (field_metadata_equals(field, "nanolance:packing", "dict")) {
        plan.kind = ColumnEncodingKind::kDict;
    } else if (field_metadata_equals(field, "nanolance:packing", "bss-zstd")) {
        plan.kind = ColumnEncodingKind::kBssZstd;
    } else if (field.logical_type == "bool") {
        plan.kind = ColumnEncodingKind::kBoolPacked;
    } else if (field.encoding == 2) {
        plan.kind = ColumnEncodingKind::kVariable;
        plan.zstd = field_metadata_equals(field, "lance-encoding:compression", "zstd");
    } else if (field_metadata_equals(field, "nanolance:packing", "bitpack")) {
        plan.kind = ColumnEncodingKind::kBitpack;
    } else {
        plan.kind = ColumnEncodingKind::kFlat;
    }
    return plan;
}

ColumnEncodingPlan classify_column_encoding(const pb::Field& field, const pb::ColumnMetadata& column_metadata) {
    ColumnEncodingPlan plan;
    if (classify_from_descriptor(column_metadata, plan)) {
        return plan;
    }
    return classify_from_metadata(field);
}

/// Bytes a pooled scratch object holds on to.
std::size_t scratch_bytes(const std::vector<std::uint8_t>& v) { return v.capacity(); }
std::size_t scratch_bytes(const std::vector<std::uint16_t>& v) { return v.capacity() * sizeof(std::uint16_t); }
std::size_t scratch_bytes(const std::vector<miniblock::ChunkView>& chunks) {
    std::size_t bytes = chunks.capacity() * sizeof(miniblock::ChunkView);
    for (const auto& c : chunks) {
        bytes += c.values.capacity() + c.repdef.capacity() + c.rep.capacity();
        for (const auto& b : c.extra_buffers) {
            bytes += b.capacity();
        }
    }
    return bytes;
}

/// A page-read buffer or chunk list from a small per-thread pool, handed back when done. A column's
/// pages were read into fresh vectors: glibc gives large freed blocks back to the OS, so every read
/// mapped and faulted in its buffers anew -- most of a single-core scan of an 8 MB decimal column.
/// At most kKept objects holding up to kKeptBytes stay per thread and type; larger ones are freed.
/// A buffer comes back empty; a chunk list keeps its chunks for split_miniblock_payload to refill.
template <typename T>
class Scratch {
public:
    Scratch() {
        auto& free = pool();
        if (!free.empty()) {
            value_ = std::move(free.back());
            free.pop_back();
        }
        if constexpr (std::is_same_v<T, std::vector<std::uint8_t>>) {
            value_.clear();
        }
    }
    ~Scratch() {
        auto& free = pool();
        if (free.size() < kKept && scratch_bytes(value_) <= kKeptBytes) {
            free.push_back(std::move(value_));
        }
    }
    Scratch(const Scratch&) = delete;
    Scratch& operator=(const Scratch&) = delete;
    T& get() { return value_; }

private:
    static constexpr std::size_t kKept = 2;
    static constexpr std::size_t kKeptBytes = std::size_t{16} << 20U;
    static std::vector<T>& pool() {
        thread_local std::vector<T> free;
        return free;
    }
    T value_;
};
using PageScratch = Scratch<std::vector<std::uint8_t>>;

bool read_page_buffers(const EncodingsIo& io, const pb::ColumnPage& page, bool blob_layout,
                       std::vector<std::uint8_t>& first, std::vector<std::uint8_t>& second, std::string& error) {
    if (page.buffer_offsets.size() < 2U || page.buffer_sizes.size() < 2U) {
        error = "column page is missing buffer offsets";
        return false;
    }
    const auto first_offset = page.buffer_offsets[blob_layout ? 1U : 0U];
    const auto first_size = page.buffer_sizes[blob_layout ? 1U : 0U];
    const auto second_offset = page.buffer_offsets[blob_layout ? 0U : 1U];
    const auto second_size = page.buffer_sizes[blob_layout ? 0U : 1U];
    if (!io.read(first_offset, first_size, first, error)) {
        return false;
    }
    return io.read(second_offset, second_size, second, error);
}


// ── legacy (v1) blobs in format 2.1 ─────────────────────────────────────────────────────────────

/// One protobuf field: its number, wire type, and a varint value or a length-delimited span.
struct RawField {
    std::uint32_t number = 0;
    std::uint32_t wire = 0;
    std::uint64_t varint = 0;
    const std::uint8_t* data = nullptr;
    std::size_t size = 0;
};

bool raw_varint(const std::uint8_t*& p, const std::uint8_t* end, std::uint64_t& v) {
    v = 0;
    for (unsigned shift = 0; shift < 64U && p < end; shift += 7U) {
        const auto b = *p++;
        v |= static_cast<std::uint64_t>(b & 0x7FU) << shift;
        if ((b & 0x80U) == 0U) {
            return true;
        }
    }
    return false;
}

/// The fields of a message, in order; false when it is not well formed.
bool raw_fields(const std::uint8_t* p, std::size_t size, std::vector<RawField>& out) {
    out.clear();
    const auto* end = p + size;
    while (p < end) {
        std::uint64_t key = 0;
        if (!raw_varint(p, end, key)) {
            return false;
        }
        RawField f;
        f.number = static_cast<std::uint32_t>(key >> 3U);
        f.wire = static_cast<std::uint32_t>(key & 7U);
        if (f.wire == 0U) {
            if (!raw_varint(p, end, f.varint)) {
                return false;
            }
        } else if (f.wire == 2U) {
            std::uint64_t n = 0;
            if (!raw_varint(p, end, n) || n > static_cast<std::uint64_t>(end - p)) {
                return false;
            }
            f.data = p;
            f.size = static_cast<std::size_t>(n);
            p += n;
        } else if (f.wire == 1U || f.wire == 5U) {
            const std::size_t n = f.wire == 1U ? 8U : 4U;
            if (static_cast<std::size_t>(end - p) < n) {
                return false;
            }
            p += n;
        } else {
            return false;
        }
        out.push_back(f);
    }
    return true;
}

const RawField* raw_find(const std::vector<RawField>& fields, std::uint32_t number) {
    const RawField* found = nullptr;
    for (const auto& f : fields) {
        if (f.number == number) {
            found = &f;
        }
    }
    return found;
}

/// A legacy blob page's inner layout: a mini-block of 16-byte (position, size) rows -- Flat(128), or
/// PackedStruct{[64, 64], Flat(128)} -- with no repetition or definition levels. Anything else is
/// refused by name.
bool legacy_blob_inner_shape(const std::vector<std::uint8_t>& encoding, miniblock::ChunkShape& shape, std::string& why) {
    std::vector<RawField> fields;
    // Any { type_url = 1, value = 2 } -> PageLayout { blob_layout = 4 } -> BlobLayout { inner_layout = 1 }
    // -> PageLayout { mini_block_layout = 1 }.
    const RawField* f = nullptr;
    if (!raw_fields(encoding.data(), encoding.size(), fields) || (f = raw_find(fields, 2)) == nullptr ||
        !raw_fields(f->data, f->size, fields) || (f = raw_find(fields, 4)) == nullptr ||
        !raw_fields(f->data, f->size, fields) || (f = raw_find(fields, 1)) == nullptr ||
        !raw_fields(f->data, f->size, fields) || (f = raw_find(fields, 1)) == nullptr ||
        !raw_fields(f->data, f->size, fields)) {
        why = "a legacy blob page that is not a BlobLayout over a mini-block layout";
        return false;
    }
    const std::vector<RawField> mini = fields;
    if (raw_find(mini, 1) != nullptr || raw_find(mini, 2) != nullptr || raw_find(mini, 4) != nullptr) {
        why = "a legacy blob page with levels or a dictionary";
        return false;
    }
    const RawField* value = raw_find(mini, 3);
    std::vector<RawField> compression;
    bool ok = value != nullptr && raw_fields(value->data, value->size, compression);
    if (ok) {
        const RawField* packed = raw_find(compression, 12);
        const RawField* flat = raw_find(compression, 1);
        if (packed != nullptr) {
            std::vector<RawField> inner;
            ok = raw_fields(packed->data, packed->size, inner) && (value = raw_find(inner, 2)) != nullptr &&
                 raw_fields(value->data, value->size, compression) && (flat = raw_find(compression, 1)) != nullptr;
        }
        std::vector<RawField> flat_fields;
        const RawField* bits = nullptr;
        ok = ok && flat != nullptr && raw_fields(flat->data, flat->size, flat_fields) &&
             (bits = raw_find(flat_fields, 1)) != nullptr && bits->varint == 128U;
    }
    if (!ok) {
        why = "a legacy blob page whose (position, size) values are not 2 x 64 bits";
        return false;
    }
    const RawField* buffers = raw_find(mini, 7);
    const RawField* large = raw_find(mini, 10);
    shape = miniblock::ChunkShape{};
    shape.has_repetition = false;
    shape.has_definition = false;
    shape.num_buffers = buffers != nullptr ? static_cast<std::uint32_t>(buffers->varint) : 1U;
    shape.large_buffer_sizes = large != nullptr && large->varint != 0U;
    if (shape.num_buffers != 1U) {
        why = "a legacy blob page of " + std::to_string(shape.num_buffers) + " buffers per chunk";
        return false;
    }
    return true;
}

/// A format 2.1 legacy blob column: every page's (position, size) rows, as descriptor rows of
/// bytes in this data file. A non-zero position with no size is a null, as Lance reads it.
bool decode_legacy_blob_column(const EncodingsIo& io, const pb::Field& field,
                               const pb::ColumnMetadata& column, ColumnValues& out, std::string& error) {
    out = ColumnValues{};
    out.kind = ColumnValues::Kind::BlobV2External;
    out.blob_v2.data_file = io.name();
    std::vector<std::uint8_t> control;
    std::vector<std::uint8_t> payload;
    Scratch<std::vector<miniblock::ChunkView>> chunks_scratch;
    auto& chunks = chunks_scratch.get();
    for (const auto& page : column.pages) {
        if (page.length == 0U) {
            continue;
        }
        miniblock::ChunkShape shape;
        std::string why;
        if (!legacy_blob_inner_shape(page.encoding, shape, why)) {
            error = "column '" + field.name + "': " + why;
            return false;
        }
        if (!read_page_buffers(io, page, false, control, payload, error) ||
            !miniblock::split_payload(payload, shape, chunks, error)) {
            return false;
        }
        std::uint64_t rows = 0;
        for (const auto& chunk : chunks) {
            if (chunk.values.size() % 16U != 0U) {
                error = "column '" + field.name + "': a legacy blob chunk is not whole (position, size) rows";
                return false;
            }
            for (std::size_t i = 0; i + 16U <= chunk.values.size(); i += 16U) {
                std::uint64_t position = 0;
                std::uint64_t size = 0;
                std::memcpy(&position, chunk.values.data() + i, 8U);
                std::memcpy(&size, chunk.values.data() + i + 8U, 8U);
                blob_append_legacy_row(out, position, size, size == 0U && position != 0U);
                ++rows;
            }
        }
        if (rows != page.length) {
            error = "column '" + field.name + "': a legacy blob page holds " + std::to_string(rows) +
                    " rows but declares " + std::to_string(page.length);
            return false;
        }
    }
    return true;
}

/// For a list column's item pass: give each chunk its value count from the metadata words, in place
/// of the level count or byte-size inference the flat paths use. A no-op for any other column.
[[nodiscard]] bool apply_item_view(const ColumnEncodingPlan& plan, std::vector<miniblock::ChunkView>& chunks,
                                   std::string& error) {
    if (!plan.item_view) {
        return true;
    }
    auto& view = *plan.item_view;
    if (view.next_page >= view.page_chunk_items.size()) {
        error = "list column has more pages than its levels were read for";
        return false;
    }
    const auto& items = view.page_chunk_items[view.next_page++];
    if (items.size() != chunks.size()) {
        error = "list page has " + std::to_string(chunks.size()) + " chunks but " + std::to_string(items.size()) +
                " metadata words";
        return false;
    }
    for (std::size_t i = 0; i < chunks.size(); ++i) {
        chunks[i].items = items[i];
    }
    return true;
}

/// Read one page's chunks, appending each chunk's definition levels to `out` when the column has
/// them. Returns the chunks so the caller can decode their values.
[[nodiscard]] bool read_page_chunks_with_validity(const std::vector<std::uint8_t>& payload,
                                                  const ColumnEncodingPlan& plan, std::uint64_t page_rows,
                                                  std::vector<miniblock::ChunkView>& chunks,
                                                  std::uint64_t& validity_rows, ColumnValues& out,
                                                  std::string& error) {
    if (!miniblock::split_payload(payload, plan.chunk_shape, chunks, error) ||
        !apply_item_view(plan, chunks, error)) {
        return false;
    }
    // `validity_rows` counts every row read so far, with or without levels. Lance (and nanolance)
    // leave definition levels out of a page with no null in it even when other pages of the column
    // have some, so a page without them is all valid: its bits are appended when the bitmap already
    // exists, and the first page with levels back-fills the rows before it.
    const auto set_valid = [&out](std::uint64_t first, std::uint64_t count) {
        const auto end = first + count;
        out.validity.resize(static_cast<std::size_t>((end + 7U) / 8U), 0U);
        for (auto row = first; row < end; ++row) {
            out.validity[static_cast<std::size_t>(row >> 3U)] |= static_cast<std::uint8_t>(1U << (row & 7U));
        }
    };
    if (plan.repdef == nullptr) {
        if (!out.validity.empty()) {
            set_valid(validity_rows, page_rows);
        }
        validity_rows += page_rows;
        return true;
    }
    if (out.validity.empty() && validity_rows != 0U) {
        set_valid(0U, validity_rows);
    }
    std::uint64_t covered = 0;
    for (const auto& chunk : chunks) {
        if (chunk.repdef.empty() && !zero_width_levels(*plan.repdef)) {
            error = "column declares definition levels but a chunk carries none";
            return false;
        }
        if (!append_definition_levels(chunk.repdef, *plan.repdef, chunk.repdef_values, validity_rows,
                                      out.validity, out.null_count, error)) {
            return false;
        }
        validity_rows += chunk.repdef_values;
        covered += chunk.repdef_values;
    }
    if (covered != page_rows) {
        error = "definition levels cover " + std::to_string(covered) + " of the page's " +
                std::to_string(page_rows) + " rows";
        return false;
    }
    return true;
}

/// Which of a constant page's buffers holds its definition levels, or -1 for none.
///
/// Lance decides this from the inline value's presence and the buffer count together
/// (`ConstantPageScheduler::try_new`), and only four combinations are legal:
///
///     inline, 0 buffers  -> the value, no levels
///     inline, 2 buffers  -> the value; buffer 0 = rep, buffer 1 = def
///     no inline, 1       -> buffer 0 = the value, no levels
///     no inline, 3       -> buffer 0 = the value; buffer 1 = rep, buffer 2 = def
///
/// Anything else is malformed and refused rather than guessed at, exactly as Lance refuses it. A
/// zero-length def buffer means the layer is absent even though the slot exists.
[[nodiscard]] bool constant_def_buffer_index(bool has_inline_value, std::size_t buffer_count,
                                             std::ptrdiff_t& out_index, std::string& error) {
    if (has_inline_value && buffer_count == 0U) {
        out_index = -1;
        return true;
    }
    if (has_inline_value && buffer_count == 2U) {
        out_index = 1;
        return true;
    }
    if (!has_inline_value && buffer_count == 1U) {
        out_index = -1;
        return true;
    }
    if (!has_inline_value && buffer_count == 3U) {
        out_index = 2;
        return true;
    }
    error = "constant page has " + std::to_string(buffer_count) + " buffers with" +
            (has_inline_value ? " an" : "out an") + " inline value, which is not a layout Lance writes";
    return false;
}

/// Read a constant page's definition levels and fold them into the column's validity bitmap.
///
/// These levels are RAW u16, one per row, always. `ConstantLayout.def_compression` exists in the
/// proto but applies only to the all-null path (`ComplexAllNullScheduler`); a constant page that
/// carries a value goes through `ConstantPageScheduler`, which borrows the buffer as a u16 slice and
/// nothing else. `num_def_values` is likewise not populated on this path -- pylance leaves it 0 --
/// so the row count is what says how many levels there are.
[[nodiscard]] bool apply_constant_definition_levels(const EncodingsIo& io,
                                                    const pb::ColumnPage& page, bool has_inline_value,
                                                    std::uint64_t rows_already_appended, ColumnValues& out,
                                                    std::string& error) {
    std::ptrdiff_t def_index = -1;
    if (!constant_def_buffer_index(has_inline_value, page.buffer_sizes.size(), def_index, error)) {
        return false;
    }
    if (def_index < 0 || page.buffer_sizes[static_cast<std::size_t>(def_index)] == 0U) {
        // The slot exists but the layer does not: every row in this page is valid. Still has to be
        // reflected, because a LATER page may carry levels and the bitmap is built across all of them.
        out.validity.resize(static_cast<std::size_t>((rows_already_appended + page.length + 7U) / 8U), 0U);
        for (std::uint64_t i = 0; i < page.length; ++i) {
            const auto row = rows_already_appended + i;
            out.validity[static_cast<std::size_t>(row >> 3U)] |= static_cast<std::uint8_t>(1U << (row & 7U));
        }
        return true;
    }
    std::uint64_t expected_bytes = 0;
    if (!checked_mul(page.length, 2U, expected_bytes) ||
        page.buffer_sizes[static_cast<std::size_t>(def_index)] != expected_bytes) {
        error = "constant page's definition buffer is " +
                std::to_string(page.buffer_sizes[static_cast<std::size_t>(def_index)]) +
                " bytes, expected " + std::to_string(expected_bytes) + " for " +
                std::to_string(page.length) + " raw 16-bit levels";
        return false;
    }
    std::vector<std::uint8_t> levels;
    if (!io.read(page.buffer_offsets[static_cast<std::size_t>(def_index)],
                                    page.buffer_sizes[static_cast<std::size_t>(def_index)], levels, error)) {
        return false;
    }
    // The buffer is read into a fresh vector, so its data() carries the alignment operator new gives
    // -- enough for u16 -- and the length was just checked to be exactly two bytes per row.
    const auto* typed = reinterpret_cast<const std::uint16_t*>(levels.data());
    std::uint64_t remaining = page.length;
    std::uint64_t at = 0;
    // append_levels_to_validity takes a u32 count; a page's row count is u64, so walk it in slices
    // rather than assuming it fits.
    while (remaining != 0U) {
        const auto slice = static_cast<std::uint32_t>(
            std::min<std::uint64_t>(remaining, std::numeric_limits<std::uint32_t>::max()));
        if (!append_levels_to_validity(typed + at, slice, rows_already_appended + at, out.validity,
                                       out.null_count)) {
            error = "constant page definition levels could not be applied";
            return false;
        }
        at += slice;
        remaining -= slice;
    }
    return true;
}

}  // namespace

namespace {

/// A blob v2 descriptor page's value encoding: VariablePackedStruct{kind Flat(8), position Flat(64), size Flat(64),
/// blob_id Flat(32), blob_uri Variable / Fsst{Variable}, length-prefixed}. pylance FSST-compresses the uri field per
/// value (its table in the descriptor); nanolance used to store it plain. `fsst` says which, with the table in
/// `table`. Any other field encoding is refused by name: reading the row's bytes as they are would return
/// compressed bytes as the uri.
bool blob_descriptor_uri_encoding(const page_layout::PageLayout& layout, bool& fsst, fsst::SymbolTable& table,
                                  std::string& error) {
    fsst = false;
    if (layout.kind != page_layout::LayoutKind::kFullZip || layout.full_zip.value_compression == nullptr) {
        return true;  // not a modeled layout: the caller's own checks apply
    }
    const auto& packed = *layout.full_zip.value_compression;
    if (packed.kind != page_layout::CompressiveKind::kVariablePackedStruct) {
        return true;
    }
    static constexpr std::uint64_t kWidths[4] = {8U, 64U, 64U, 32U};
    const auto& f = packed.packed_fields;
    bool ok = f.size() == 5U;
    for (std::size_t i = 0; ok && i < 4U; ++i) {
        ok = f[i].value != nullptr && f[i].value->kind == page_layout::CompressiveKind::kFlat &&
             f[i].value->bits_per_value == kWidths[i] && f[i].bits_per_value == kWidths[i];
    }
    const auto* uri = ok ? f[4].value.get() : nullptr;
    ok = ok && uri != nullptr && f[4].bits_per_length == 32U;
    if (ok && uri->kind == page_layout::CompressiveKind::kFsst) {
        if (!fsst::parse_symbol_table(uri->symbol_table, table, error)) {
            error = "blob descriptor uri: " + error;
            return false;
        }
        fsst = true;
        uri = uri->values.get();
    }
    if (!ok || uri == nullptr || uri->kind != page_layout::CompressiveKind::kVariable) {
        std::string described = "VariablePackedStruct";
        if (layout.full_zip.value_compression) {
            described = page_layout::describe_encoding(*layout.full_zip.value_compression);
        }
        error = "unsupported blob v2 descriptor encoding " + described;
        return false;
    }
    return true;
}

/// Rewrites rows [u32 prefix][kind, position, size, blob_id][u32 uri_len][uri] appended to `payload` from
/// `first_row` on, with each uri FSST-decompressed by `table` (and both lengths updated).
bool blob_rows_decompress_uris(std::vector<std::uint8_t>& payload, std::vector<std::uint32_t>& row_sizes,
                               std::size_t first_row, std::size_t first_byte, const fsst::SymbolTable& table,
                               std::string& error) {
    std::vector<std::uint8_t> out(payload.begin(), payload.begin() + static_cast<std::ptrdiff_t>(first_byte));
    out.reserve(payload.size() * 2U);
    std::vector<std::uint8_t> uri;
    std::size_t at = first_byte;
    for (std::size_t r = first_row; r < row_sizes.size(); ++r) {
        const auto size = row_sizes[r];
        if (size == 0U) {
            continue;  // a null row
        }
        if (size < kBlobV2RecordHeaderBytes || at + size > payload.size()) {
            error = "blob v2 descriptor row is too short";
            return false;
        }
        const auto* row = payload.data() + at;
        std::uint32_t len = 0;
        std::memcpy(&len, row + 4U + 21U, 4U);
        if (len != size - kBlobV2RecordHeaderBytes) {
            error = "blob v2 descriptor row's uri length does not match the row";
            return false;
        }
        uri.clear();
        if (!fsst::decompress_value(table, row + kBlobV2RecordHeaderBytes, len, uri, error)) {
            error = "blob v2 descriptor uri: " + error;
            return false;
        }
        const auto plain = static_cast<std::uint32_t>(uri.size());
        const std::uint32_t prefix = kBlobV2FixedDescriptorBytes + plain;
        const auto base = out.size();
        out.insert(out.end(), row, row + kBlobV2RecordHeaderBytes);
        std::memcpy(out.data() + base, &prefix, 4U);
        std::memcpy(out.data() + base + 4U + 21U, &plain, 4U);
        out.insert(out.end(), uri.begin(), uri.end());
        row_sizes[r] = static_cast<std::uint32_t>(kBlobV2RecordHeaderBytes + plain);
        at += size;
    }
    payload = std::move(out);
    return true;
}

/// Decodes a blob-v2 column (packed blob descriptions, payloads stored elsewhere).
/// One branch of decode_column_impl, which has already bounded the row count.
bool decode_blob_v2_column(const EncodingsIo& io, const pb::Field& on_disk_field,
                           const pb::ColumnMetadata& column_metadata, ColumnValues& out, std::string& error) {
    out.kind = ColumnValues::Kind::BlobV2External;
    out.blob_v2.data_file = io.name();
    // Hoisted out of the loop (not freshly declared per page): read_lance_data_file_bytes reuses
    // whatever capacity/bytes are already here rather than re-zeroing a fresh buffer every page.
    std::vector<std::uint8_t> control;
    std::vector<std::uint8_t> values;
    for (const auto& page : column_metadata.pages) {
        if (!read_page_buffers(io, page, true, control, values, error)) {
            return false;
        }
        std::vector<std::uint32_t> row_sizes;
        if (!blob_v2_control_buffer_to_row_sizes(control, page.length, row_sizes, error)) {
            return false;
        }
        // A nullable blob column (pylance writes one whenever a row is null) puts a control word
        // -- the row's definition level -- in front of every row, and a null row is that word
        // alone. nanolance's own blob columns are never null and carry none.
        std::size_t control_bytes = 0;
        std::uint32_t def_mask = 0;
        bool uri_fsst = false;
        fsst::SymbolTable uri_table;
        const auto page_first_row = out.blob_v2.row_packed_sizes.size();
        const auto page_first_byte = out.blob_v2.packed_payload.size();
        if (!page.encoding.empty()) {
            page_layout::PageLayout layout;
            std::string why;
            if (page_layout::decode_page_layout(page.encoding, layout, why) &&
                !blob_descriptor_uri_encoding(layout, uri_fsst, uri_table, error)) {
                error = "column '" + on_disk_field.name + "': " + error;
                return false;
            }
            if (page_layout::decode_page_layout(page.encoding, layout, why) &&
                layout.kind == page_layout::LayoutKind::kFullZip) {
                if (layout.full_zip.bits_rep != 0U) {
                    error = "column '" + on_disk_field.name + "': a blob column inside a list is not read";
                    return false;
                }
                const auto bits = layout.full_zip.bits_def;
                if (bits > 16U) {
                    error = "blob page declares an implausible definition width";
                    return false;
                }
                control_bytes = bits == 0U ? 0U : bits <= 8U ? 1U : 2U;
                def_mask = bits == 0U ? 0U : ((1U << bits) - 1U);
            }
        }
        std::size_t offset = 0;
        for (const auto row_size : row_sizes) {
            if (offset + row_size > values.size() || row_size < control_bytes) {
                error = "blob packed row exceeds values buffer";
                return false;
            }
            std::uint32_t def = 0;
            for (std::size_t b = 0; b < control_bytes; ++b) {
                def |= static_cast<std::uint32_t>(values[offset + b]) << (8U * b);
            }
            def &= def_mask;
            const auto row = out.blob_v2.row_packed_sizes.size();
            if (def != 0U || !out.validity.empty()) {
                if (out.validity.empty()) {
                    out.validity.assign((row + 8U) / 8U, 0xFFU);
                }
                out.validity.resize((row + 8U) / 8U, 0xFFU);
                if (def != 0U) {
                    out.validity[row / 8U] &= static_cast<std::uint8_t>(~(1U << (row % 8U)));
                    ++out.null_count;
                } else {
                    out.validity[row / 8U] |= static_cast<std::uint8_t>(1U << (row % 8U));
                }
            }
            const auto payload = def != 0U ? 0U : row_size - static_cast<std::uint32_t>(control_bytes);
            out.blob_v2.packed_payload.insert(
                out.blob_v2.packed_payload.end(),
                values.begin() + static_cast<std::ptrdiff_t>(offset + control_bytes),
                values.begin() + static_cast<std::ptrdiff_t>(offset + control_bytes + payload));
            out.blob_v2.row_packed_sizes.push_back(payload);
            offset += row_size;
        }
        if (offset != values.size()) {
            error = "blob values buffer has trailing bytes";
            return false;
        }
        if (uri_fsst && !blob_rows_decompress_uris(out.blob_v2.packed_payload, out.blob_v2.row_packed_sizes,
                                                   page_first_row, page_first_byte, uri_table, error)) {
            error = "column '" + on_disk_field.name + "': " + error;
            return false;
        }
    }
    return true;
}

/// Decodes a constant column whose every row is null.
/// One branch of decode_column_impl, which has already bounded the row count.
bool decode_constant_null_column(const pb::Field& on_disk_field, const pb::ColumnMetadata& column_metadata,
                                 ColumnValues& out, std::string& error) {
    // Every row is null. There are no value bytes on disk, so materialize the column's zeroed
    // storage and an all-clear validity bitmap.
    std::uint64_t total_rows = 0;
    for (const auto& page : column_metadata.pages) {
        total_rows += page.length;
    }
    const bool variable = lance_field_is_variable_width(on_disk_field.logical_type);
    out.kind = variable ? ColumnValues::Kind::VariableWidth : ColumnValues::Kind::FixedWidth;
    if (variable) {
        out.variable.large = lance_logical_type_has_large_offsets(on_disk_field.logical_type);
        const auto offset_width = out.variable.large ? 8U : 4U;
        out.variable.offsets.assign(static_cast<std::size_t>(total_rows + 1U) * offset_width, 0U);
    } else {
        std::string internal = on_disk_field.logical_type;
        if (internal == "string") {
            internal = "utf8";
        }
        const auto bpv = lance_logical_type_value_bytes(internal);
        std::uint64_t bytes = 0;
        if (!checked_mul(total_rows, static_cast<std::uint64_t>(bpv), bytes) || !fits_size_t(bytes)) {
            error = "all-null column size overflows";
            return false;
        }
        out.fixed.assign(static_cast<std::size_t>(bytes), 0U);
    }
    out.validity.assign(static_cast<std::size_t>((total_rows + 7U) / 8U), 0U);
    out.null_count = total_rows;
    return true;
}

/// Decodes a constant column: one value, expanded to one per row.
/// One branch of decode_column_impl, which has already bounded the row count.
bool decode_constant_column(const EncodingsIo& io, const pb::Field& on_disk_field,
                            const pb::ColumnMetadata& column_metadata, ColumnValues& out, std::string& error,
                            const ColumnEncodingPlan& encoding_plan) {
    // Resolve the repeated value, preferring the sources any writer produces over nanolance's
    // own metadata: the descriptor's inline value (fixed-width), then the page's single data
    // buffer (variable-width), then `nanolance:const-value` for files predating the descriptor
    // being read back.
    std::vector<std::uint8_t> constant_value;
    const std::vector<std::uint8_t>* value = nullptr;
    if (encoding_plan.constant_inline_value) {
        constant_value = *encoding_plan.constant_inline_value;
        value = &constant_value;
    } else if (!column_metadata.pages.empty() && !column_metadata.pages.front().buffer_offsets.empty() &&
               !column_metadata.pages.front().buffer_sizes.empty()) {
        const auto& page = column_metadata.pages.front();
        std::vector<std::uint8_t> scalar_buffer;
        if (!io.read(page.buffer_offsets[0], page.buffer_sizes[0],
                                        scalar_buffer, error) ||
            !scalar_value::decode_variable(scalar_buffer, constant_value, error)) {
            return false;
        }
        value = &constant_value;
    } else {
        value = field_metadata_bytes(on_disk_field, "nanolance:const-value");
    }
    if (value == nullptr) {
        error = "constant column '" + on_disk_field.name +
                "' has no value: the page descriptor carries none inline, the page has no data "
                "buffer, and nanolance:const-value is absent";
        return false;
    }
    std::uint64_t total_rows = 0;
    for (const auto& page : column_metadata.pages) {
        total_rows += page.length;
    }
    if (encoding_plan.constant_declares_levels) {
        std::uint64_t rows_so_far = 0;
        for (const auto& page : column_metadata.pages) {
            if (!apply_constant_definition_levels(io, page,
                                                  encoding_plan.constant_inline_value.has_value(), rows_so_far,
                                                  out, error)) {
                return false;
            }
            rows_so_far += page.length;
        }
    }
    if (on_disk_field.encoding == 2) {  // variable-width
        out.kind = ColumnValues::Kind::VariableWidth;
        out.variable.large = lance_logical_type_has_large_offsets(on_disk_field.logical_type);
        const std::size_t len = value->size();
        const auto rows = static_cast<std::size_t>(total_rows);
        if (!append_repeated_value(out.variable.data, value->data(), len, rows)) {  // every row = value
            error = "constant column expansion overflows";
            return false;
        }
        // offsets are arithmetic (0, len, 2*len, ...); build typed then one bulk copy.
        if (out.variable.large) {
            std::vector<std::uint64_t> offs(rows + 1U);
            for (std::size_t i = 0; i <= rows; ++i) offs[i] = static_cast<std::uint64_t>(i) * len;
            out.variable.offsets.resize(offs.size() * 8U);
            std::memcpy(out.variable.offsets.data(), offs.data(), offs.size() * 8U);
        } else {
            std::vector<std::uint32_t> offs(rows + 1U);
            for (std::size_t i = 0; i <= rows; ++i) offs[i] = static_cast<std::uint32_t>(i * len);
            out.variable.offsets.resize(offs.size() * 4U);
            std::memcpy(out.variable.offsets.data(), offs.data(), offs.size() * 4U);
        }
        return true;
    }
    out.kind = ColumnValues::Kind::FixedWidth;
    if (!append_repeated_value(out.fixed, value->data(), value->size(),
                               static_cast<std::size_t>(total_rows))) {
        error = "constant column expansion overflows";
        return false;
    }
    return true;
}

/// Decodes a run-length encoded fixed-width column.
/// One branch of decode_column_impl, which has already bounded the row count.
bool decode_rle_column(const EncodingsIo& io, const pb::Field& on_disk_field, const pb::ColumnMetadata& column_metadata,
                       ColumnValues& out, std::string& error, const ColumnEncodingPlan& encoding_plan,
                       std::uint64_t declared_rows) {
    out.kind = ColumnValues::Kind::FixedWidth;
    std::string internal = on_disk_field.logical_type;
    if (internal == "string") {
        internal = "utf8";
    }
    const auto bpv = lance_logical_type_value_bytes(internal);
    // Reserve the whole column upfront: without this, each run's append_repeated_value() call
    // resize()s out.fixed to an exact new size (no growth slack), so libstdc++ reallocates and
    // re-copies everything already written on essentially every run -- O(n^2) memcpy for a column
    // with many runs. declared_rows is already validated against the safety limit above.
    std::uint64_t reserve_bytes = 0;
    if (checked_mul(declared_rows, static_cast<std::uint64_t>(bpv), reserve_bytes) && fits_size_t(reserve_bytes)) {
        reserve_capped(out.fixed, reserve_bytes);
    }
    PageScratch control_scratch;
    PageScratch data_scratch;
    auto& control = control_scratch.get();
    auto& data = data_scratch.get();
    Scratch<std::vector<miniblock::ChunkView>> chunks_scratch;
    auto& chunks = chunks_scratch.get();
    std::uint64_t validity_rows = 0;
    for (const auto& page : column_metadata.pages) {
        if (!read_page_buffers(io, page, false, control, data, error)) {
            return false;
        }
        // Shared chunk split, not a second hand-rolled one. This branch used to parse the chunk
        // itself as [u16 num_levels][u32 size0][u32 size1], which is the right header only for a
        // NON-nullable RLE column: a nullable one carries a `u16 def_size` slot between the level
        // count and the buffer sizes, so every offset after it was two bytes out and the read died
        // with "rle chunk buffer sizes invalid". A pylance float64 column whose nulls come in runs
        // is exactly that shape.
        if (!read_page_chunks_with_validity(data, encoding_plan, page.length, chunks, validity_rows,
                                            out, error)) {
            return false;
        }
        for (const auto& chunk : chunks) {
            if (chunk.extra_buffers.empty()) {
                error = "rle chunk is missing its run-lengths buffer";
                return false;
            }
            // A General wrapper around the whole RLE encoding frames its first buffer, the run values, one
            // frame per chunk; the run lengths stay as they are (Lance's general decompressor takes data[0]
            // only). decode_rle_chunk unframes the values, when the plan says there is a scheme.
            if (encoding_plan.rle_values != nullptr && encoding_plan.rle_lengths != nullptr) {
                if (!child_block::decode_rle_chunk(*encoding_plan.rle_values, *encoding_plan.rle_lengths, chunk.values,
                                                   chunk.extra_buffers[0], encoding_plan.value_scheme, bpv * 8U,
                                                   encoding_plan.rle_length_bits, out.fixed, error)) {
                    return false;
                }
            } else if (!rle::decode(chunk.values, chunk.extra_buffers[0], bpv, out.fixed, error)) {
                return false;
            }
        }
    }
    return true;
}

/// Appends the dictionary entries of `picked` (one dictionary index per row a row selection keeps) to a
/// fixed-width output: only those rows are expanded.
bool append_dict_fixed(const DictionaryBlock& dict, const std::vector<std::uint32_t>& picked, ColumnValues& out,
                       std::string& error) {
    const std::size_t base = out.fixed.size();
    reserve_more(out.fixed, picked.size() * dict.value_bytes);  // through the pool, as append_dict_variable
    out.fixed.resize(base + picked.size() * dict.value_bytes);
    std::uint8_t* dest = out.fixed.data() + base;
    for (const auto index : picked) {
        if (index >= dict.count) {
            error = "dict index out of range";
            return false;
        }
        std::memcpy(dest, dict.entry(index), dict.value_bytes);
        dest += dict.value_bytes;
    }
    return true;
}

/// As append_dict_fixed, for a variable-width output: the offsets of the picked rows and their bytes.
bool append_dict_variable(const DictionaryBlock& dict, const std::vector<std::uint32_t>& picked, ColumnValues& out,
                          std::string& error) {
    if (out.variable.offsets.empty()) {
        append_list_offset(out.variable.offsets, 0, out.variable.large);
    }
    std::uint64_t page_bytes = 0;
    for (const auto index : picked) {
        if (index >= dict.count) {
            error = "dict index out of range";
            return false;
        }
        page_bytes += dict.entry_size(index);
    }
    const std::size_t data_base = out.variable.data.size();
    std::uint64_t data_end = 0;
    if (!checked_add(static_cast<std::uint64_t>(data_base), page_bytes, data_end) || !fits_size_t(data_end) ||
        data_end > default_read_limits().max_uncompressed_bytes ||
        (!out.variable.large && data_end > static_cast<std::uint64_t>(std::numeric_limits<std::int32_t>::max()))) {
        error = "dictionary column expands past the decoded-size limit";
        return false;
    }
    const auto width = static_cast<std::size_t>(out.variable.large ? 8U : 4U);
    const std::size_t offsets_base = out.variable.offsets.size();
    // Grow through the buffer pool, as the whole-page expansion does (reserve_more): a plain reserve took fresh
    // memory on every read and left the pool's buffers unused, so a repeated read faulted its output in again.
    reserve_more(out.variable.data, static_cast<std::size_t>(data_end) - data_base);
    reserve_more(out.variable.offsets, picked.size() * width);
    out.variable.data.resize(static_cast<std::size_t>(data_end));
    out.variable.offsets.resize(offsets_base + picked.size() * width);
    std::uint8_t* dest = out.variable.data.data() + data_base;
    std::uint8_t* offsets = out.variable.offsets.data() + offsets_base;
    auto cumulative = static_cast<std::uint64_t>(data_base);
    for (std::size_t r = 0; r < picked.size(); ++r) {
        const std::size_t len = dict.entry_size(picked[r]);
        if (len != 0U) {
            std::memcpy(dest, dict.entry(picked[r]), len);
        }
        dest += len;
        cumulative += len;
        if (out.variable.large) {
            std::memcpy(offsets + r * 8U, &cumulative, 8U);
        } else {
            const auto narrow = static_cast<std::int32_t>(cumulative);
            std::memcpy(offsets + r * 4U, &narrow, 4U);
        }
    }
    return true;
}

/// Narrows the validity bits of one page's rows to the rows `keep` selects. The page's bits sit in `out` from
/// bit `first` (one per row, the output's rows before it being `first`); the kept ones are packed from `first`
/// and the nulls among the dropped rows come off `out.null_count`. No bits means every row is valid.
void keep_page_validity(ColumnValues& out, std::uint64_t first, const std::uint8_t* keep, std::uint64_t rows) {
    if (out.validity.empty()) {
        return;
    }
    std::uint64_t at = first;  // where the next kept row's bit goes
    std::uint64_t nulls_dropped = 0;
    for (std::uint64_t row = 0; row < rows; ++row) {
        const std::uint64_t bit = first + row;
        const bool valid = ((out.validity[static_cast<std::size_t>(bit >> 3U)] >> (bit & 7U)) & 1U) != 0U;
        if (keep[row] == 0U) {
            nulls_dropped += valid ? 0U : 1U;
            continue;
        }
        auto& byte = out.validity[static_cast<std::size_t>(at >> 3U)];
        const auto mask = static_cast<std::uint8_t>(1U << (at & 7U));
        byte = valid ? static_cast<std::uint8_t>(byte | mask) : static_cast<std::uint8_t>(byte & ~mask);
        ++at;
    }
    // The bits past the last kept row are the dropped rows' old values: clear them, then drop the bytes past them.
    if ((at & 7U) != 0U) {
        auto& last = out.validity[static_cast<std::size_t>(at >> 3U)];
        last = static_cast<std::uint8_t>(last & ((1U << (at & 7U)) - 1U));
    }
    out.validity.resize(static_cast<std::size_t>((at + 7U) / 8U));
    out.null_count -= nulls_dropped;
}

/// Decodes a dictionary column whose indices are run-length encoded.
/// One branch of decode_column_impl, which has already bounded the row count. With `keep` (one byte per row of all
/// the pages, in order), only the rows it keeps are expanded, and the output holds just those.
bool decode_dict_rle_column(const EncodingsIo& io, const pb::Field& on_disk_field,
                            const pb::ColumnMetadata& column_metadata, ColumnValues& out, std::string& error,
                            const ColumnEncodingPlan& encoding_plan,
                            const std::vector<std::uint8_t>* keep = nullptr) {
    // With a row selection, `keep` has one byte per row of all the pages, in order; only the rows it keeps are
    // decoded, and the output holds them. `kept_total` is then the output's row count, which is where each
    // page's validity bits go.
    std::uint64_t keep_at = 0;     // first row of the page within `keep`
    std::uint64_t kept_total = 0;  // rows the output holds so far (with a selection)
    if (keep != nullptr) {
        std::uint64_t rows = 0;
        for (const auto& p : column_metadata.pages) {
            rows += p.length;
        }
        if (rows != keep->size()) {
            error = "row selection covers " + std::to_string(keep->size()) + " rows but the pages have " +
                    std::to_string(rows);
            return false;
        }
    }
    const bool fixed_dict = encoding_plan.dict_value_bits != 0U;
    out.kind = fixed_dict ? ColumnValues::Kind::FixedWidth : ColumnValues::Kind::VariableWidth;
    out.variable.large = lance_logical_type_has_large_offsets(on_disk_field.logical_type);
    std::vector<std::uint8_t> payload;
    std::shared_ptr<const DictionaryBlock> dict_block;
    Scratch<std::vector<miniblock::ChunkView>> chunks_scratch;
    auto& chunks = chunks_scratch.get();
    std::vector<std::pair<std::uint32_t, std::uint64_t>> runs;  // (dictionary index, run length)
    std::uint64_t validity_rows = 0;
    for (const auto& page : column_metadata.pages) {
        if (page.buffer_offsets.size() < 3U || page.buffer_sizes.size() < 3U) {
            error = "dict-rle page missing buffers";
            return false;
        }
        if (!io.read(page.buffer_offsets[1], page.buffer_sizes[1], payload, error) ||
            !dictionary_block_of(io, page, encoding_plan, on_disk_field.logical_type, dict_block, error)) {
            return false;
        }
        const DictionaryBlock& dict = *dict_block;
        // Same splitter as every other miniblock path, so a nullable column's definition levels
        // are read here rather than being mistaken for run data.
        if (keep != nullptr) {
            validity_rows = kept_total;  // the page's bits go after the rows the output already holds
        }
        if (!read_page_chunks_with_validity(payload, encoding_plan, page.length, chunks, validity_rows, out,
                                            error)) {
            return false;
        }
        runs.clear();
        const std::size_t iw = encoding_plan.dict_index_bits / 8U;
        if (iw == 0U) {
            error = "dict-rle indices of no supported width";
            return false;
        }
        for (const auto& chunk : chunks) {
            if (chunk.extra_buffers.empty()) {
                error = "dict-rle chunk is missing its run-lengths buffer";
                return false;
            }
            // The run values (one dictionary index per run) and the run lengths, as the chunk's RLE children give them
            // when the page says what they are (Lance's writer; each buffer's encoding and the length width come from the
            // page, as for a plain RLE chunk). Otherwise nanolance's own layout: u-index values and one u8 length a run.
            std::vector<std::uint8_t> decoded_indices;
            std::vector<std::uint64_t> run_lengths;
            const std::vector<std::uint8_t>* index_bytes = &chunk.values;
            if (encoding_plan.rle_values != nullptr && encoding_plan.rle_lengths != nullptr) {
                if (!child_block::decode_rle_runs(*encoding_plan.rle_values, *encoding_plan.rle_lengths, chunk.values,
                                                  chunk.extra_buffers[0], encoding_plan.value_scheme,
                                                  encoding_plan.dict_index_bits, encoding_plan.rle_length_bits,
                                                  decoded_indices, run_lengths, error)) {
                    return false;
                }
                index_bytes = &decoded_indices;
            } else {
                const auto& lengths = chunk.extra_buffers[0];
                if (chunk.values.size() % iw != 0U || chunk.values.size() / iw != lengths.size()) {
                    error = "dict-rle run count mismatch between indices and lengths";
                    return false;
                }
                run_lengths.assign(lengths.begin(), lengths.end());
            }
            const std::size_t num_runs = run_lengths.size();
            if (index_bytes->size() != num_runs * iw) {
                error = "dict-rle run count mismatch between indices and lengths";
                return false;
            }
            reserve_more(runs, num_runs);
            for (std::size_t r = 0; r < num_runs; ++r) {
                std::uint64_t wide = 0;
                std::memcpy(&wide, index_bytes->data() + r * iw, iw);  // little-endian
                if (wide > std::numeric_limits<std::uint32_t>::max()) {
                    error = "dict-rle index out of range";
                    return false;
                }
                const auto index = static_cast<std::uint32_t>(wide);
                if (index >= dict.count) {
                    error = "dict-rle index out of range";
                    return false;
                }
                runs.emplace_back(index, run_lengths[r]);
            }
        }

        // Pre-pass over the whole page: how many rows, and how many bytes they expand to.
        std::size_t total_rows = 0;
        std::size_t total_data = 0;
        for (const auto& [index, run] : runs) {
            total_rows += run;
            total_data += static_cast<std::size_t>(run) * dict.entry_size(index);
        }
        if (total_rows != page.length) {
            error = "dict-rle runs cover " + std::to_string(total_rows) + " rows but the page declares " +
                    std::to_string(page.length);
            return false;
        }

        if (keep != nullptr) {
            // Only the rows the selection keeps are expanded: walk the runs, and keep the index of each such row.
            const std::uint8_t* page_keep = keep->data() + keep_at;
            std::vector<std::uint32_t> picked;
            std::size_t row = 0;
            for (const auto& [index, run] : runs) {
                for (std::size_t c = 0; c < run; ++c, ++row) {
                    if (page_keep[row] != 0U) {
                        picked.push_back(index);
                    }
                }
            }
            if (!(fixed_dict ? append_dict_fixed(dict, picked, out, error)
                             : append_dict_variable(dict, picked, out, error))) {
                return false;
            }
            keep_page_validity(out, kept_total, page_keep, page.length);
            kept_total += picked.size();
            keep_at += page.length;
            work_stats::add(work_stats::counters().dict_rows_expanded, picked.size());
            continue;
        }

        work_stats::add(work_stats::counters().dict_rows_expanded, page.length);
        if (fixed_dict) {
            const std::size_t base = out.fixed.size();
            out.fixed.resize(base + total_data);
            std::uint8_t* dest = out.fixed.data() + base;
            for (const auto& [index, run] : runs) {
                const std::uint8_t* src = dict.entry(index);
                for (std::uint64_t c = 0; c < run; ++c) {
                    std::memcpy(dest, src, dict.value_bytes);
                    dest += dict.value_bytes;
                }
            }
            continue;
        }

        reserve_more(out.variable.data, total_data);
        const bool first_page = out.variable.offsets.empty();
        std::uint64_t cumulative = out.variable.data.size();  // byte offset (continues across pages)

        // Expand: bulk-fill data once per run, and write each offset straight into the output --
        // not into a temporary copied over afterwards, which cost a second fresh buffer per page.
        auto expand = [&](auto zero) -> bool {
            using OT = decltype(zero);
            const std::size_t count = total_rows + (first_page ? 1U : 0U);
            const std::size_t base = out.variable.offsets.size();
            reserve_more(out.variable.offsets, count * sizeof(OT));
            out.variable.offsets.resize(base + count * sizeof(OT));
            std::uint8_t* dst = out.variable.offsets.data() + base;
            const auto put = [&dst](std::uint64_t offset) {
                const auto o = static_cast<OT>(offset);
                std::memcpy(dst, &o, sizeof(OT));
                dst += sizeof(OT);
            };
            if (first_page) {
                put(cumulative);
            }
            for (const auto& [index, run] : runs) {
                const std::size_t len = dict.entry_size(index);
                if (!append_repeated_value(out.variable.data, dict.entry(index), len, run)) {
                    return false;
                }
                for (std::uint64_t c = 0; c < run; ++c) {
                    cumulative += len;
                    put(cumulative);
                }
            }
            return true;
        };
        const bool ok = out.variable.large ? expand(std::uint64_t{0}) : expand(std::uint32_t{0});
        if (!ok) {
            error = "dict-rle expansion overflows";
            return false;
        }
    }
    return true;
}

/// Decodes a dictionary column.
/// One branch of decode_column_impl, which has already bounded the row count. With `keep` (one byte per row of all
/// the pages, in order), only the rows it keeps are expanded, and the output holds just those.
bool decode_dict_column(const EncodingsIo& io, const pb::Field& on_disk_field,
                        const pb::ColumnMetadata& column_metadata, ColumnValues& out, std::string& error,
                        const ColumnEncodingPlan& encoding_plan,
                        const std::vector<std::uint8_t>* keep = nullptr) {
    // With a row selection, `keep` has one byte per row of all the pages, in order (as in decode_dict_rle_column).
    std::uint64_t keep_at = 0;     // first row of the page within `keep`
    std::uint64_t kept_total = 0;  // rows the output holds so far (with a selection)
    if (keep != nullptr) {
        std::uint64_t rows = 0;
        for (const auto& p : column_metadata.pages) {
            rows += p.length;
        }
        if (rows != keep->size()) {
            error = "row selection covers " + std::to_string(keep->size()) + " rows but the pages have " +
                    std::to_string(rows);
            return false;
        }
    }
    const bool fixed_dict = encoding_plan.dict_value_bits != 0U;
    out.kind = fixed_dict ? ColumnValues::Kind::FixedWidth : ColumnValues::Kind::VariableWidth;
    out.variable.large = lance_logical_type_has_large_offsets(on_disk_field.logical_type);
    std::vector<std::uint8_t> payload;
    std::shared_ptr<const DictionaryBlock> dict_block;
    std::vector<std::uint8_t> indices_bytes;
    std::vector<miniblock::ChunkView> index_chunks;
    std::uint64_t validity_rows = 0;
    for (const auto& page : column_metadata.pages) {
        if (page.buffer_offsets.size() < 3U || page.buffer_sizes.size() < 3U) {
            error = "dict page missing buffers";
            return false;
        }
        if (!io.read(page.buffer_offsets[1], page.buffer_sizes[1], payload, error) ||
            !dictionary_block_of(io, page, encoding_plan, on_disk_field.logical_type, dict_block, error)) {
            return false;
        }
        const DictionaryBlock& dict = *dict_block;
        const std::size_t num_dict = dict.count;
        // The index chunks go through the same splitter every other miniblock path uses, so a
        // nullable dictionary column (a categorical column with missing values -- the shape this
        // encoding exists for) carries its definition levels here like anywhere else. The
        // dedicated chunk-list parser this replaced rejected the level buffer outright with
        // "unexpected miniblock payload prefix".
        if (keep != nullptr) {
            validity_rows = kept_total;  // the page's bits go after the rows the output already holds
        }
        if (!read_page_chunks_with_validity(payload, encoding_plan, page.length, index_chunks,
                                            validity_rows, out, error)) {
            return false;
        }
        if (index_chunks.empty()) {
            error = "dict page has no index chunks";
            return false;
        }
        indices_bytes.clear();  // hoisted out of the loop; accumulates fresh per page via insert()
        std::uint64_t rows_remaining = page.length;
        const std::size_t flat_width = encoding_plan.dict_flat_index_bits / 8U;
        std::vector<std::uint8_t> index_raw;     // dict_index_bss: one chunk unframed
        std::vector<std::uint8_t> index_planes;  // dict_index_bss: one chunk un-transposed
        for (const auto& chunk : index_chunks) {
            // The flat index bytes of this chunk: the chunk itself, or (dict_index_bss) its unframed,
            // byte-stream-split planes, which are the Flat(32) indices.
            const std::vector<std::uint8_t>* chunk_values = &chunk.values;
            if (encoding_plan.dict_index_bss) {
                const bool unframed = encoding_plan.value_scheme == page_layout::BufferScheme::kLz4
                                          ? lz4_block::decompress_sized(chunk.values, index_raw, error)
                                          : general::zstd_unframe(chunk.values, index_raw, error);
                if (!unframed) {
                    return false;
                }
                if (index_raw.size() % 4U != 0U) {
                    error = "dict index chunk is not a whole number of 32-bit indices";
                    return false;
                }
                index_planes.resize(index_raw.size());
                (void)byte_stream_split::decode(std::as_bytes(std::span(index_raw)), 4U,
                                                std::as_writable_bytes(std::span(index_planes)));
                chunk_values = &index_planes;
            }
            const auto count = chunk.items != 0U ? chunk.items
                               : encoding_plan.repdef != nullptr
                                   ? static_cast<std::uint64_t>(chunk.repdef_values)
                               : flat_width != 0U ? static_cast<std::uint64_t>(chunk_values->size() / flat_width)
                                                  : std::min<std::uint64_t>(1024U, rows_remaining);
            if (count == 0U || count > rows_remaining) {
                error = "dict index chunk covers " + std::to_string(count) + " values with " +
                        std::to_string(rows_remaining) + " left in the page";
                return false;
            }
            if (flat_width != 0U) {
                if (chunk_values->size() != count * flat_width) {
                    error = "dict index chunk holds " + std::to_string(chunk_values->size()) + " bytes for " +
                            std::to_string(count) + " indices";
                    return false;
                }
                const auto base = indices_bytes.size();
                indices_bytes.resize(base + static_cast<std::size_t>(count) * 4U);
                for (std::uint64_t i = 0; i < count; ++i) {
                    std::uint64_t wide = 0;
                    std::memcpy(&wide, chunk_values->data() + i * flat_width, flat_width);  // little-endian
                    if (wide > std::numeric_limits<std::uint32_t>::max()) {
                        error = "dict index out of range";
                        return false;
                    }
                    const auto index = static_cast<std::uint32_t>(wide);
                    std::memcpy(indices_bytes.data() + base + i * 4U, &index, 4U);
                }
            } else if (encoding_plan.dict_index_bits != 32U) {
                // Packed indices of an Arrow dictionary's own index width: unpacked at that width,
                // then widened to the u32 the expansion below reads.
                const std::size_t iw = encoding_plan.dict_index_bits / 8U;
                std::vector<std::uint8_t> narrow;
                if (!bitpack::decode_block(chunk.values, count, iw, narrow, error)) {
                    return false;
                }
                const auto base = indices_bytes.size();
                indices_bytes.resize(base + static_cast<std::size_t>(count) * 4U);
                for (std::uint64_t i = 0; i < count; ++i) {
                    std::uint64_t index = 0;
                    std::memcpy(&index, narrow.data() + i * iw, iw);
                    if (index > std::numeric_limits<std::uint32_t>::max()) {
                        error = "dict index out of range";
                        return false;
                    }
                    const auto index32 = static_cast<std::uint32_t>(index);
                    std::memcpy(indices_bytes.data() + base + i * 4U, &index32, 4U);
                }
            } else if (!bitpack::decode_block(chunk.values, count, 4U, indices_bytes, error)) {
                return false;
            }
            rows_remaining -= count;
        }
        if (rows_remaining != 0U || indices_bytes.size() != page.length * 4U) {
            error = "dict index count mismatch";
            return false;
        }
        if (keep != nullptr) {
            // Every index is checked, as a full decode checks them; only the kept rows are expanded.
            const std::uint8_t* page_keep = keep->data() + keep_at;
            std::vector<std::uint32_t> picked;
            for (std::uint64_t r = 0; r < page.length; ++r) {
                std::uint32_t index = 0;
                std::memcpy(&index, indices_bytes.data() + r * 4U, 4U);
                if (index >= num_dict) {
                    error = "dict index out of range";
                    return false;
                }
                if (page_keep[r] != 0U) {
                    picked.push_back(index);
                }
            }
            if (!(fixed_dict ? append_dict_fixed(dict, picked, out, error)
                             : append_dict_variable(dict, picked, out, error))) {
                return false;
            }
            keep_page_validity(out, kept_total, page_keep, page.length);
            kept_total += picked.size();
            keep_at += page.length;
            work_stats::add(work_stats::counters().dict_rows_expanded, picked.size());
            continue;
        }
        work_stats::add(work_stats::counters().dict_rows_expanded, page.length);
        if (fixed_dict) {
            // Every row is the same width, so the destination is sized once and written through
            // a pointer -- no per-row growth, and no offsets to maintain.
            const std::size_t base = out.fixed.size();
            out.fixed.resize(base + static_cast<std::size_t>(page.length) * dict.value_bytes);
            std::uint8_t* dest = out.fixed.data() + base;
            for (std::uint64_t r = 0; r < page.length; ++r) {
                std::uint32_t index = 0;
                std::memcpy(&index, indices_bytes.data() + r * 4U, 4U);
                if (index >= num_dict) {
                    error = "dict index out of range";
                    return false;
                }
                std::memcpy(dest, dict.entry(index), dict.value_bytes);
                dest += dict.value_bytes;
            }
            continue;
        }
        if (out.variable.offsets.empty()) {
            append_list_offset(out.variable.offsets, 0, out.variable.large);
        }
        // Two passes over the indices: the page's expanded size first (checking every index),
        // then the values copied into a buffer grown once. Growing it value by value doubled a
        // large column into place, faulting in about twice its size of fresh memory per read.
        std::uint64_t page_bytes = 0;
        for (std::uint64_t r = 0; r < page.length; ++r) {
            std::uint32_t index = 0;
            std::memcpy(&index, indices_bytes.data() + r * 4U, 4U);
            if (index >= num_dict) {
                error = "dict index out of range";
                return false;
            }
            page_bytes += dict.entry_size(index);
        }
        const std::size_t data_base = out.variable.data.size();
        std::uint64_t data_end = 0;
        if (!checked_add(static_cast<std::uint64_t>(data_base), page_bytes, data_end) || !fits_size_t(data_end) ||
            data_end > default_read_limits().max_uncompressed_bytes ||
            (!out.variable.large && data_end > static_cast<std::uint64_t>(std::numeric_limits<std::int32_t>::max()))) {
            error = "dictionary column expands past the decoded-size limit";
            return false;
        }
        const auto width = static_cast<std::size_t>(out.variable.large ? 8U : 4U);
        const std::size_t offsets_base = out.variable.offsets.size();
        if (data_end > out.variable.data.capacity()) {
            out.variable.data.reserve(static_cast<std::size_t>(data_end));
            advise_huge_pages(out.variable.data);
        }
        out.variable.data.resize(static_cast<std::size_t>(data_end));
        out.variable.offsets.resize(offsets_base + static_cast<std::size_t>(page.length) * width);
        std::uint8_t* dest = out.variable.data.data() + data_base;
        std::uint8_t* offsets = out.variable.offsets.data() + offsets_base;
        auto cumulative = static_cast<std::uint64_t>(data_base);
        for (std::uint64_t r = 0; r < page.length; ++r) {
            std::uint32_t index = 0;
            std::memcpy(&index, indices_bytes.data() + r * 4U, 4U);
            const std::size_t len = dict.entry_size(index);
            if (len != 0U) {
                std::memcpy(dest, dict.entry(index), len);
            }
            dest += len;
            cumulative += len;
            if (out.variable.large) {
                std::memcpy(offsets + r * 8U, &cumulative, 8U);
            } else {
                const auto narrow = static_cast<std::int32_t>(cumulative);
                std::memcpy(offsets + r * 4U, &narrow, 4U);
            }
        }
    }
    return true;
}

/// Decodes a FullZip column (values stored row by row behind control words).
/// One branch of decode_column_impl, which has already bounded the row count.
bool decode_full_zip_column(const EncodingsIo& io, const pb::Field& on_disk_field,
                            const pb::ColumnMetadata& column_metadata, ColumnValues& out, std::string& error,
                            const std::shared_ptr<ItemView>& item_view) {
    std::vector<std::uint8_t> data;
    std::vector<std::uint16_t> levels;  // definition level of each value-carrying level (item)
    std::uint64_t rows_so_far = 0;      // items so far: rows, unless the page has lists
    bool variable = false;
    const auto schema_bytes = lance_logical_type_value_bytes(on_disk_field.logical_type);
    for (std::size_t page_index = 0; page_index < column_metadata.pages.size(); ++page_index) {
        const auto& page = column_metadata.pages[page_index];
        page_layout::PageLayout layout;
        FullZipPageParams params;
        std::string why;
        if (!page_layout::decode_page_layout(page.encoding, layout, why) ||
            !full_zip_page_params(layout, page.length, params, why, schema_bytes)) {
            error = "column '" + on_disk_field.name + "' page " + std::to_string(page_index) + ": " + why;
            return false;
        }
        if (page_index == 0U) {
            variable = params.length_bytes != 0U;
            if (variable) {
                out.kind = ColumnValues::Kind::VariableWidth;
                out.variable.large = lance_logical_type_has_large_offsets(on_disk_field.logical_type);
                append_list_offset(out.variable.offsets, 0, out.variable.large);
            } else {
                out.kind = ColumnValues::Kind::FixedWidth;
                if (schema_bytes != params.out_row_bytes) {
                    error = "column '" + on_disk_field.name + "': FullZip values are " +
                            std::to_string(params.out_row_bytes) + " bytes but the type is " +
                            std::to_string(schema_bytes);
                    return false;
                }
            }
        } else if (variable != (params.length_bytes != 0U)) {
            error = "column '" + on_disk_field.name + "' mixes fixed- and variable-width FullZip pages";
            return false;
        }
        if (page.buffer_offsets.empty() || page.buffer_sizes.empty()) {
            error = "column '" + on_disk_field.name + "': FullZip page has no data buffer";
            return false;
        }
        if (!io.read(page.buffer_offsets[0], page.buffer_sizes[0], data, error)) {
            return false;
        }
        if (item_view && item_view->full_zip_window) {
            if (!count_full_zip_levels(data, params, params.levels, params.visible, why)) {
                error = "column '" + on_disk_field.name + "' page " + std::to_string(page_index) + ": " + why;
                return false;
            }
            item_view->full_zip_visible += params.visible;
        }
        if (params.levels > std::numeric_limits<std::uint32_t>::max()) {
            error = "FullZip page row count exceeds 2^32";
            return false;
        }
        // Without lists: one level per row, each with a value. With lists: `levels` control words,
        // `visible` of them followed by a value (rows = items there, for everything below).
        const auto num_levels = static_cast<std::size_t>(params.levels);
        const auto rows = static_cast<std::size_t>(params.visible);
        // Every control word is at least a byte when there are lists, so a page cannot declare
        // more levels than it has bytes -- checked before anything is sized from the count.
        if (params.control_bytes != 0U && num_levels > data.size() / params.control_bytes) {
            error = "column '" + on_disk_field.name + "': FullZip page declares " + std::to_string(num_levels) +
                    " levels in " + std::to_string(data.size()) + " bytes";
            return false;
        }
        levels.assign(rows, 0U);
        std::vector<std::uint16_t> page_rep;
        std::vector<std::uint16_t> page_def;
        if (params.bits_rep != 0U) {
            page_rep.resize(num_levels);
            page_def.resize(num_levels);
        }
        bool page_has_nulls = false;
        std::size_t at = 0;
        if (!variable) {
            std::uint64_t page_bytes = 0;
            std::uint64_t value_total = 0;
            if (!checked_mul(static_cast<std::uint64_t>(rows), static_cast<std::uint64_t>(params.value_bytes),
                             value_total) ||
                !checked_mul(static_cast<std::uint64_t>(num_levels),
                             static_cast<std::uint64_t>(params.control_bytes), page_bytes) ||
                page_bytes > std::numeric_limits<std::uint64_t>::max() - value_total ||
                page_bytes + value_total != data.size()) {
                error = "column '" + on_disk_field.name + "': FullZip page is " + std::to_string(data.size()) +
                        " bytes, expected " + std::to_string(page_bytes + value_total);
                return false;
            }
            reserve_more(out.fixed, rows * params.out_row_bytes);
            if (params.items != 0U) {
                out.items_per_row = params.items;
            }
        } else {
            reserve_full_zip_values(out.variable.data, params, data.size());
        }
        std::size_t r = 0;  // the next item
        const auto shape = params.shape();
        // Fixed width with no control word, no element validity and no constant items: the page is its rows
        // back to back (the size check above proved it), so it is copied whole rather than row by row. A
        // 768-float vector column scanned 33% slower than mini-block before this.
        // A fixed_size_list of fixed_size_list (no validity) still needs its outer item count set, so it is not copied whole.
        const bool whole_page = !variable && params.control_bytes == 0U && params.item_validity_bytes == 0U &&
                                !params.constant_items && params.length_bytes == 0U && params.outer_items == 0U;
        if (whole_page) {
            if (params.items != 0U) {
                append_item_validity(out, nullptr, rows * params.items, rows_so_far * params.items);
            }
            out.fixed.insert(out.fixed.end(), data.begin(), data.end());
            r = rows;
            at = data.size();
        }
        full_zip::Level lv;
        for (std::size_t level = 0; !whole_page && level < num_levels; ++level) {
            if (!full_zip::next_level(data, at, shape, lv, error)) {
                error = "column '" + on_disk_field.name + "': " + error;
                return false;
            }
            const auto def = lv.def;
            if (params.bits_rep != 0U) {
                page_rep[level] = static_cast<std::uint16_t>(lv.rep);
                page_def[level] = static_cast<std::uint16_t>(def);
            }
            if (!lv.visible) {
                continue;  // an empty or null list: the control word is all there is
            }
            if (params.control_bytes != 0U) {
                if (r == rows) {
                    error = "column '" + on_disk_field.name + "': FullZip page has more values than the " +
                            std::to_string(rows) + " it declares";
                    return false;
                }
                levels[r] = static_cast<std::uint16_t>(def);
                page_has_nulls = page_has_nulls || def != 0U;
            }
            if (!variable) {
                const auto* slot = data.data() + lv.value_at;
                const auto first_item = (rows_so_far + r) * params.items;
                if (params.outer_items != 0U) {
                    // fixed_size_list<fixed_size_list> (W1a): the outer validity leads the slot, the leaf validity follows.
                    out.outer_items_per_row = params.outer_items;
                    append_element_bits(out.outer_item_validity, out.outer_item_null_count,
                                        params.outer_validity_bytes != 0U ? slot : nullptr, params.outer_items,
                                        (rows_so_far + r) * params.outer_items);
                    const auto leaf_bits = params.item_validity_bytes > params.outer_validity_bytes
                                               ? slot + params.outer_validity_bytes
                                               : nullptr;
                    append_element_bits(out.item_validity, out.item_null_count, leaf_bits, params.items, first_item);
                } else if (params.item_validity_bytes != 0U) {
                    append_item_validity(out, slot, params.items, first_item);
                } else if (params.items != 0U) {
                    append_item_validity(out, nullptr, params.items, first_item);
                }
                append_fixed_row(out.fixed, slot + params.item_validity_bytes, slot + lv.value_size, params);
                ++r;
                continue;
            }
            if (lv.has_value) {
                const auto* value = data.data() + lv.value_at;
                const auto length = lv.value_size;
                if (params.fsst) {
                    if (!fsst::decompress_value(*params.fsst, value, length, out.variable.data, error)) {
                        return false;
                    }
                } else if (params.value_scheme != page_layout::BufferScheme::kNone && length != 0U) {
                    if (!decompress_full_zip_value(params.value_scheme, value, length, out.variable.data, error)) {
                        error = "column '" + on_disk_field.name + "': " + error;
                        return false;
                    }
                } else if (params.value_scheme != page_layout::BufferScheme::kNone) {
                    // An empty compressed value is an empty value (Lance's decompressor skips it).
                } else {
                    out.variable.data.insert(out.variable.data.end(), value, value + length);
                }
                if (out.variable.data.size() > default_read_limits().max_uncompressed_bytes ||
                    (!out.variable.large &&
                     out.variable.data.size() > static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max()))) {
                    error = "column '" + on_disk_field.name + "' exceeds the decoded-size limit";
                    return false;
                }
            }
            append_list_offset(out.variable.offsets, static_cast<std::int64_t>(out.variable.data.size()),
                               out.variable.large);
            ++r;
        }
        if (r != rows) {
            error = "column '" + on_disk_field.name + "': FullZip page has " + std::to_string(r) +
                    " values, it declares " + std::to_string(rows);
            return false;
        }
        if (at != data.size()) {
            error = "column '" + on_disk_field.name + "': FullZip page has " + std::to_string(data.size() - at) +
                    " bytes left over after its " + std::to_string(rows) + " rows";
            return false;
        }
        if (item_view) {
            if (params.bits_rep != 0U) {
                item_view->full_zip_levels.insert(item_view->full_zip_levels.end(), page_def.begin(), page_def.end());
                item_view->full_zip_rep.insert(item_view->full_zip_rep.end(), page_rep.begin(), page_rep.end());
            } else {
                item_view->full_zip_levels.insert(item_view->full_zip_levels.end(), levels.begin(), levels.end());
            }
        }
        // The validity bitmap stays empty until the first null, then covers every row so far.
        if (page_has_nulls && out.validity.empty() && rows_so_far != 0U) {
            std::vector<std::uint16_t> earlier(static_cast<std::size_t>(rows_so_far), 0U);
            append_levels_to_validity(earlier.data(), static_cast<std::uint32_t>(rows_so_far), 0U, out.validity,
                                      out.null_count);
        }
        if (page_has_nulls || !out.validity.empty()) {
            append_levels_to_validity(levels.data(), static_cast<std::uint32_t>(rows), rows_so_far, out.validity,
                                      out.null_count);
        }
        rows_so_far += rows;
    }
    return true;
}

/// Decodes a byte-stream-split + zstd fixed-width column.
/// One branch of decode_column_impl, which has already bounded the row count.
bool decode_bss_zstd_column(const EncodingsIo& io, const pb::Field& on_disk_field,
                            const pb::ColumnMetadata& column_metadata, ColumnValues& out, std::string& error,
                            const ColumnEncodingPlan& encoding_plan, std::uint64_t declared_rows) {
    out.kind = ColumnValues::Kind::FixedWidth;
    const auto bytes_per_value = lance_logical_type_value_bytes(on_disk_field.logical_type);
    {
        std::uint64_t reserve_bytes = 0;
        if (checked_mul(declared_rows, static_cast<std::uint64_t>(bytes_per_value), reserve_bytes) &&
            fits_size_t(reserve_bytes)) {
            reserve_capped(out.fixed, reserve_bytes);
        }
    }
    PageScratch control_scratch;
    PageScratch payload_scratch;
    auto& control = control_scratch.get();
    auto& payload = payload_scratch.get();
    Scratch<std::vector<miniblock::ChunkView>> chunks_scratch;
    auto& chunks = chunks_scratch.get();
    std::vector<std::uint8_t> raw;
    std::uint64_t validity_rows = 0;
    for (const auto& page : column_metadata.pages) {
        if (!read_page_buffers(io, page, false, control, payload, error)) {
            return false;
        }
        if (!read_page_chunks_with_validity(payload, encoding_plan, page.length, chunks, validity_rows,
                                            out, error)) {
            return false;
        }
        std::uint64_t remaining = page.length;
        for (const auto& chunk : chunks) {
            const bool unframed = encoding_plan.value_scheme == page_layout::BufferScheme::kLz4
                                      ? lz4_block::decompress_sized(chunk.values, raw, error)
                                      : general::zstd_unframe(chunk.values, raw, error);
            if (!unframed) {
                return false;
            }
            if (bytes_per_value == 0U || raw.size() % bytes_per_value != 0U) {
                error = "bss-zstd page byte count mismatch";
                return false;
            }
            const auto chunk_values = raw.size() / bytes_per_value;
            if (chunk_values == 0U || chunk_values > remaining) {
                error = "bss-zstd chunk covers more values than the page has left";
                return false;
            }
            const auto base = out.fixed.size();
            out.fixed.resize(base + raw.size());
            (void)byte_stream_split::decode(
                std::as_bytes(std::span(raw)), bytes_per_value,
                std::as_writable_bytes(std::span(out.fixed.data() + base, raw.size())));
            remaining -= chunk_values;
        }
        if (remaining != 0U) {
            error = "bss-zstd page chunks cover fewer rows than the page declares";
            return false;
        }
    }
    return true;
}

/// Decodes a bit-packed bool column.
/// One branch of decode_column_impl, which has already bounded the row count.
bool decode_bool_packed_column(const EncodingsIo& io, const pb::ColumnMetadata& column_metadata, ColumnValues& out,
                               std::string& error, const ColumnEncodingPlan& encoding_plan,
                               std::uint64_t declared_rows) {
    out.kind = ColumnValues::Kind::FixedWidth;
    reserve_capped(out.fixed, declared_rows);
    std::vector<std::uint8_t> control;
    std::vector<std::uint8_t> payload;
    Scratch<std::vector<miniblock::ChunkView>> chunks_scratch;
    auto& chunks = chunks_scratch.get();
    std::uint64_t validity_rows = 0;
    for (const auto& page : column_metadata.pages) {
        if (!read_page_buffers(io, page, false, control, payload, error)) {
            return false;
        }
        if (!read_page_chunks_with_validity(payload, encoding_plan, page.length, chunks, validity_rows,
                                            out, error)) {
            return false;
        }
        std::uint64_t remaining = page.length;
        for (const auto& chunk : chunks) {
            // A bool chunk's byte count only bounds its value count (the last byte is partial),
            // so the exact count comes from the levels when present and from what is left in the
            // page otherwise.
            const auto chunk_values = static_cast<std::size_t>(
                chunk.items != 0U ? chunk.items
                : encoding_plan.repdef != nullptr
                    ? chunk.repdef_values
                    : std::min<std::uint64_t>(remaining, chunk.values.size() * 8U));
            if (chunk_values == 0U || chunk_values > remaining ||
                chunk.values.size() != (chunk_values + 7U) / 8U) {
                error = "bool page byte count mismatch";
                return false;
            }
            const auto base = out.fixed.size();
            out.fixed.resize(base + chunk_values);
            boolpack::unpack_lsb_first(chunk.values.data(), chunk_values, out.fixed.data() + base);
            remaining -= chunk_values;
        }
        if (remaining != 0U) {
            error = "bool page chunks cover fewer rows than the page declares";
            return false;
        }
    }
    return true;
}

/// Decodes a variable-width column.
/// One branch of decode_column_impl, which has already bounded the row count.
bool decode_variable_column(const EncodingsIo& io, const pb::Field& on_disk_field,
                            const pb::ColumnMetadata& column_metadata, ColumnValues& out, std::string& error,
                            const ColumnEncodingPlan& encoding_plan, std::uint64_t declared_rows) {
    out.kind = ColumnValues::Kind::VariableWidth;
    out.variable.large = lance_logical_type_has_large_offsets(on_disk_field.logical_type);
    PageScratch control_scratch;
    PageScratch payload_scratch;
    auto& control = control_scratch.get();
    auto& payload = payload_scratch.get();
    Scratch<std::vector<miniblock::ChunkView>> chunks_scratch;
    auto& chunks = chunks_scratch.get();
    std::vector<std::uint8_t> raw;
    // Scratch for the FSST path only; hoisted so their capacity is reused across chunks.
    std::vector<std::uint8_t> fsst_offsets;
    std::vector<std::uint8_t> fsst_data;
    std::uint64_t validity_rows = 0;
    std::uint64_t rows_done = 0;
    ColumnEncodingPlan later_page;
    for (std::size_t page_index = 0; page_index < column_metadata.pages.size(); ++page_index) {
        const auto& page = column_metadata.pages[page_index];
        // Every page carries its own descriptor, and the column's plan was taken from the first.
        // A string page's FSST symbol table, offset width and buffer compression are per page:
        // Lance trains a table per page, and a page too small for FSST is written plain. Using
        // page 0's for all of them decoded later pages against the wrong table.
        const ColumnEncodingPlan* plan = &encoding_plan;
        if (page_index != 0U && !page.encoding.empty()) {
            pb::ColumnMetadata one_page;
            one_page.pages.push_back(page);
            later_page = ColumnEncodingPlan{};
            if (classify_from_descriptor(one_page, later_page)) {
                if (later_page.kind != ColumnEncodingKind::kVariable) {
                    error = "column '" + on_disk_field.name + "' page " + std::to_string(page_index) +
                            " is not a variable-width page like the column's first" +
                            (later_page.unsupported_reason.empty() ? "" : ": " + later_page.unsupported_reason);
                    return false;
                }
                later_page.item_view = encoding_plan.item_view;
                plan = &later_page;
            }
        }
        const auto value_scheme = plan->value_scheme;
        const bool nullable = plan->repdef != nullptr;
        // The offset width of the block actually stored in the chunk. Without FSST that is the
        // column's own (utf8 -> 32-bit, large_utf8 -> 64-bit). With FSST the stored block is the
        // COMPRESSED one, whose offsets index compressed bytes and whose width the descriptor
        // declares independently (Fsst.values = Variable{Flat(bits)}).
        const bool stored_offsets_large = plan->fsst && plan->variable_offset_bits != 0U
                                              ? plan->variable_offset_bits == 64U
                                              : out.variable.large;
        const auto offset_width = static_cast<std::uint64_t>(stored_offsets_large ? 8U : 4U);
        if (!read_page_buffers(io, page, false, control, payload, error)) {
            return false;
        }
        if (!read_page_chunks_with_validity(payload, *plan, page.length, chunks, validity_rows, out, error)) {
            return false;
        }
        std::uint64_t remaining = page.length;
        for (auto& chunk : chunks) {
            if (value_scheme == page_layout::BufferScheme::kZstd) {
                // The value buffer is a [u64 uncompressed size][zstd frame] envelope.
                if (!general::zstd_unframe(chunk.values, raw, error)) {
                    return false;
                }
                // swap (not move): a move would leave `raw` empty every iteration, discarding its
                // capacity right when the next chunk's call could have reused it.
                std::swap(chunk.values, raw);
            } else if (value_scheme == page_layout::BufferScheme::kLz4) {
                // LZ4's envelope is [u32 uncompressed size][block] -- see lz4_block.hpp.
                if (!lz4_block::decompress_sized(chunk.values, raw, error)) {
                    return false;
                }
                std::swap(chunk.values, raw);
            }
            // How many values the chunk holds. With definition levels the chunk header states it.
            // Without them it is still derivable from the chunk itself rather than assumed: a
            // variable-width chunk starts with an (n+1)-entry offset table and offsets[0] is the
            // byte position where the data begins, i.e. exactly (n+1) * offset_width. Deriving it
            // is what lets a multi-chunk page written by stock Lance decode at all -- the previous
            // code concatenated every chunk and handed the whole page to one offset table, which
            // only ever worked because nanolance's writer emits one chunk per page.
            std::uint64_t chunk_values = 0;
            if (chunk.items != 0U) {
                chunk_values = chunk.items;
            } else if (nullable) {
                chunk_values = chunk.repdef_values;
            } else {
                if (chunk.values.size() < offset_width) {
                    error = "variable-width chunk is too short to hold an offset table";
                    return false;
                }
                const auto data_base = read_list_offset(chunk.values, 0, stored_offsets_large);
                if (data_base < static_cast<std::int64_t>(offset_width) ||
                    static_cast<std::uint64_t>(data_base) % offset_width != 0U) {
                    error = "variable-width chunk has no usable offset table";
                    return false;
                }
                chunk_values = static_cast<std::uint64_t>(data_base) / offset_width - 1U;
            }
            if (chunk_values == 0U || chunk_values > remaining) {
                error = "variable-width chunk covers " + std::to_string(chunk_values) +
                        " values with " + std::to_string(remaining) + " left in the page";
                return false;
            }
            if (plan->fsst) {
                // The FSST-compressed bytes are themselves a variable-width block, so decode
                // that into scratch buffers first and then expand each value onto the column's.
                fsst_offsets.clear();
                fsst_data.clear();
                if (!decode_variable_width_page(chunk.values, chunk_values, stored_offsets_large,
                                                fsst_offsets, fsst_data, error)) {
                    return false;
                }
                if (!expand_fsst_values(*plan->fsst, fsst_offsets, stored_offsets_large,
                                        fsst_data, chunk_values, out.variable.large,
                                        out.variable.offsets, out.variable.data, error)) {
                    return false;
                }
            } else if (!decode_variable_width_page(chunk.values, chunk_values, out.variable.large,
                                                   out.variable.offsets, out.variable.data, error)) {
                return false;
            }
            remaining -= chunk_values;
            // Per chunk, not only per page: a column of one or two big pages would otherwise
            // double its way through the first of them.
            reserve_projected(out.variable.data, rows_done + page.length - remaining, declared_rows);
            reserve_projected(out.variable.offsets, rows_done + page.length - remaining, declared_rows);
        }
        if (remaining != 0U) {
            error = "variable-width page chunks cover fewer rows than the page declares";
            return false;
        }
        rows_done += page.length;
        reserve_projected(out.variable.data, rows_done, declared_rows);
        reserve_projected(out.variable.offsets, rows_done, declared_rows);
    }
    return true;
}

/// Decodes a fixed-width column, flat or bit-packed (the path every other plan falls back to): each page
/// planned from its own descriptor, its mini-block chunks unframed and their buffers put in place, then per
/// chunk its definition levels, its values and (for a fixed_size_list) its elements' validity.
class FixedWidthDecode {
public:
    FixedWidthDecode(const EncodingsIo& io, const pb::Field& on_disk_field, const pb::ColumnMetadata& column_metadata,
                     ColumnValues& out, std::string& error, const ColumnEncodingPlan& encoding_plan,
                     std::uint64_t declared_rows)
        : io_(io), field_(on_disk_field), column_(column_metadata), out_(out), error_(error), plan_(encoding_plan),
          declared_rows_(declared_rows) {}

    bool run() {
        out_.kind = ColumnValues::Kind::FixedWidth;
        std::string internal_type = field_.logical_type;
        if (internal_type == "string") {
            internal_type = "utf8";
        }
        bytes_per_value_ = lance_logical_type_value_bytes(internal_type);
        // Reserve the whole column upfront: bitpack::decode_block() (and the plain-copy branch below) grow
        // out.fixed one FastLanes chunk (<=1024 values) at a time via insert(), so without this a column of
        // many chunks reallocates and re-copies everything already written on almost every chunk.
        std::uint64_t reserve_bytes = 0;
        if (checked_mul(declared_rows_, static_cast<std::uint64_t>(bytes_per_value_), reserve_bytes) &&
            fits_size_t(reserve_bytes)) {
            reserve_capped(out_.fixed, reserve_bytes);
        }
        if (!find_levels()) {
            return false;
        }
        for (std::size_t page_index = 0; page_index < column_.pages.size(); ++page_index) {
            if (!decode_page(page_index)) {
                return false;
            }
        }
        if (any_levels_ && validity_rows_ != declared_rows_) {
            error_ = "definition levels cover " + std::to_string(validity_rows_) + " rows but the column has " +
                     std::to_string(declared_rows_);
            return false;
        }
        return true;
    }

private:
    /// Every page carries its own descriptor, and Rust Lance chooses per page: a float64 column
    /// bit-packs its full pages and writes the short last one Flat, and a page with no nulls in it
    /// carries no definition levels even when other pages do. Decoding every page with the first
    /// page's plan read Flat bytes as bit-packed ones ("invalid bit width") and refused level-less
    /// pages. So each later page is planned from its own descriptor (it must still be Flat or
    /// bit-packed), and a page without levels counts as all valid -- backfilled, if an earlier
    /// level-less page came before the first null.
    const ColumnEncodingPlan* plan_page(std::size_t page_index, ColumnEncodingPlan& later) {
        const auto& page = column_.pages[page_index];
        if (page_index == 0U || page.encoding.empty()) {
            return &plan_;
        }
        pb::ColumnMetadata one_page;
        one_page.pages.push_back(page);
        later = ColumnEncodingPlan{};
        if (!classify_from_descriptor(one_page, later)) {
            return &plan_;
        }
        if (later.kind != ColumnEncodingKind::kFlat && later.kind != ColumnEncodingKind::kBitpack) {
            error_ = "column '" + field_.name + "' page " + std::to_string(page_index) +
                     " is neither flat nor bit-packed like the column's first page" +
                     (later.unsupported_reason.empty() ? "" : ": " + later.unsupported_reason);
            return nullptr;
        }
        later.item_view = plan_.item_view;
        return &later;
    }

    /// Whether any page carries definition levels (then every page's rows get validity bits).
    bool find_levels() {
        ColumnEncodingPlan scratch;
        for (std::size_t i = 0; i < column_.pages.size() && !any_levels_; ++i) {
            const auto* plan = plan_page(i, scratch);
            if (plan == nullptr) {
                return false;
            }
            any_levels_ = plan->repdef != nullptr;
        }
        return true;
    }

    /// fixed_size_list<bool>: a chunk's bits do not say how many rows it holds, so its row count comes from
    /// the page's control words (a power of two for every chunk but the last).
    bool count_bool_list_rows(const pb::ColumnPage& page) {
        std::vector<std::uint64_t> rows_of;
        if (!miniblock::decode_chunk_items(control_, plan_page_->chunk_shape.large_buffer_sizes, page.length, rows_of,
                                           error_)) {
            return false;
        }
        if (rows_of.size() != chunks_.size()) {
            error_ = "fixed_size_list<bool> page has " + std::to_string(chunks_.size()) + " chunks and " +
                     std::to_string(rows_of.size()) + " control words";
            return false;
        }
        for (std::size_t i = 0; i < chunks_.size(); ++i) {
            chunks_[i].items = rows_of[i];
        }
        return true;
    }

    bool decode_page(std::size_t page_index) {
        const auto& page = column_.pages[page_index];
        plan_page_ = plan_page(page_index, later_page_);
        if (plan_page_ == nullptr) {
            return false;
        }
        bitpacked_ = plan_page_->kind == ColumnEncodingKind::kBitpack;
        nullable_ = plan_page_->repdef != nullptr;
        if (!read_page_buffers(io_, page, false, control_, payload_, error_)) {
            return false;
        }
        if (!miniblock::split_payload(payload_, plan_page_->chunk_shape, chunks_, error_) ||
            !apply_item_view(*plan_page_, chunks_, error_)) {
            return false;
        }
        if (plan_page_->fsl_bool && !nullable_ && !count_bool_list_rows(page)) {
            return false;
        }
        std::uint64_t remaining = page.length;
        for (auto& chunk : chunks_) {
            std::uint32_t chunk_values = 0;
            if (!prepare_chunk(chunk) || !count_chunk_values(chunk, remaining, chunk_values) ||
                !append_chunk_validity(chunk, chunk_values) || !append_chunk_values(chunk, chunk_values) ||
                !append_chunk_elements(chunk, page_rows_before_ + page.length - remaining, chunk_values)) {
                return false;
            }
            remaining -= chunk_values;
        }
        if (remaining != 0U) {
            error_ = "miniblock page chunks cover " + std::to_string(page.length - remaining) + " of " +
                     std::to_string(page.length) + " rows";
            return false;
        }
        page_rows_before_ += page.length;
        return true;
    }

    /// The chunk's value buffer unframed, and a fixed_size_list's validity buffers moved out of the way.
    bool prepare_chunk(miniblock::ChunkView& chunk) {
        // General{ZSTD | LZ4, InlineBitpacking | Flat} (pylance's layout under lance-encoding:compression): each
        // chunk's bit-packed block or flat values are framed by the codec. Unframe them, then decode as usual -- a
        // flat chunk's value count then comes from its unframed size.
        if (plan_page_->value_scheme != page_layout::BufferScheme::kNone) {
            const bool unframed = plan_page_->value_scheme == page_layout::BufferScheme::kLz4
                                      ? lz4_block::decompress_sized(chunk.values, raw_, error_)
                                      : general::zstd_unframe(chunk.values, raw_, error_);
            if (!unframed) {
                return false;
            }
            std::swap(chunk.values, raw_);
        }
        if (plan_.fsl_outer_items != 0U) {
            return reorder_nested_list_buffers(chunk);
        }
        if (plan_.fsl_item_validity) {
            // [element validity bits][values]: move the values into place and keep the bits.
            if (chunk.extra_buffers.size() != 1U) {
                error_ = "fixed_size_list chunk with element validity does not carry two buffers";
                return false;
            }
            std::swap(chunk.values, chunk.extra_buffers[0]);
        }
        return true;
    }

    /// [outer validity][leaf validity][values] (W1a), each validity optional. Reordered to
    /// values = the last buffer, extra_buffers = {leaf validity, outer validity}, empty when absent.
    bool reorder_nested_list_buffers(miniblock::ChunkView& chunk) {
        const std::size_t outer_bits = plan_.fsl_outer_validity ? 1U : 0U;
        const std::size_t leaf_bits = plan_.fsl_item_validity ? 1U : 0U;
        if (chunk.extra_buffers.size() + 1U != 1U + outer_bits + leaf_bits) {
            error_ = "nested fixed_size_list chunk has the wrong number of buffers";
            return false;
        }
        std::vector<std::vector<std::uint8_t>> all;
        all.push_back(std::move(chunk.values));
        for (auto& buffer : chunk.extra_buffers) {
            all.push_back(std::move(buffer));
        }
        chunk.values = std::move(all.back());
        chunk.extra_buffers.assign(2U, std::vector<std::uint8_t>{});
        if (outer_bits != 0U) {
            chunk.extra_buffers[1] = std::move(all[0]);
        }
        if (leaf_bits != 0U) {
            chunk.extra_buffers[0] = std::move(all[outer_bits]);
        }
        return true;
    }

    /// How many values a chunk holds depends on how it is encoded, and the header only states it
    /// when the chunk carries definition levels:
    ///   * with definition levels, the header's count is authoritative;
    ///   * bit-packed chunks are one FastLanes block each (1024 values), the last one short;
    ///   * flat chunks are sized by bytes -- the writer fills them to a byte budget, not to a
    ///     value count, so a flat int64 chunk holds whatever fits.
    bool count_chunk_values(const miniblock::ChunkView& chunk, std::uint64_t remaining, std::uint32_t& chunk_values) {
        if (chunk.items != 0U) {
            chunk_values = static_cast<std::uint32_t>(std::min<std::uint64_t>(chunk.items, UINT32_MAX));
        } else if (nullable_) {
            chunk_values = chunk.repdef_values;
        } else if (bitpacked_) {
            chunk_values = static_cast<std::uint32_t>(std::min<std::uint64_t>(remaining, 1024U));
        } else {
            if (bytes_per_value_ == 0U || chunk.values.size() % bytes_per_value_ != 0U) {
                error_ = "fixed-width page byte count mismatch";
                return false;
            }
            chunk_values = static_cast<std::uint32_t>(chunk.values.size() / bytes_per_value_);
        }
        if (chunk_values == 0U || chunk_values > remaining) {
            error_ = "miniblock chunk covers " + std::to_string(chunk_values) + " values with " +
                     std::to_string(remaining) + " left in the page";
            return false;
        }
        return true;
    }

    /// The chunk's definition levels; a page with no nulls in a column that has some: its rows are all valid.
    bool append_chunk_validity(const miniblock::ChunkView& chunk, std::uint32_t chunk_values) {
        if (nullable_) {
            if (chunk.repdef.empty() && !zero_width_levels(*plan_page_->repdef)) {
                error_ = "column declares definition levels but a chunk carries none";
                return false;
            }
            if (!append_definition_levels(chunk.repdef, *plan_page_->repdef, chunk.repdef_values, validity_rows_,
                                          out_.validity, out_.null_count, error_)) {
                return false;
            }
            validity_rows_ += chunk.repdef_values;
        } else if (any_levels_) {
            const auto end = validity_rows_ + chunk_values;
            out_.validity.resize(static_cast<std::size_t>((end + 7U) / 8U), 0U);
            for (auto row = validity_rows_; row < end; ++row) {
                out_.validity[static_cast<std::size_t>(row >> 3U)] |= static_cast<std::uint8_t>(1U << (row & 7U));
            }
            validity_rows_ = end;
        }
        return true;
    }

    /// The chunk's values: a bit-packed block, a fixed_size_list<bool>'s bits, or flat bytes.
    bool append_chunk_values(const miniblock::ChunkView& chunk, std::uint32_t chunk_values) {
        if (bitpacked_) {
            return bitpack::decode_block(chunk.values, chunk_values, bytes_per_value_, out_.fixed, error_);
        }
        if (plan_page_->fsl_bool) {
            const auto bits = static_cast<std::uint64_t>(chunk_values) * plan_.fsl_items;
            if (chunk.values.size() != static_cast<std::size_t>((bits + 7U) / 8U)) {
                error_ = "fixed_size_list<bool> chunk is " + std::to_string(chunk.values.size()) + " bytes for " +
                         std::to_string(bits) + " elements";
                return false;
            }
            const auto base = out_.fixed.size();
            out_.fixed.resize(base + static_cast<std::size_t>(bits));
            boolpack::unpack_lsb_first(chunk.values.data(), static_cast<std::size_t>(bits), out_.fixed.data() + base);
            return true;
        }
        if (chunk.values.size() != static_cast<std::size_t>(chunk_values) * bytes_per_value_) {
            error_ = "fixed-width page byte count mismatch";
            return false;
        }
        out_.fixed.insert(out_.fixed.end(), chunk.values.begin(), chunk.values.end());
        return true;
    }

    /// A fixed_size_list's element validity, and a nested one's outer validity (one bit per inner list,
    /// W1a), for the chunk's rows from `first_row` on.
    bool append_chunk_elements(const miniblock::ChunkView& chunk, std::uint64_t first_row, std::uint32_t chunk_values) {
        if (plan_.fsl_items != 0U) {
            out_.items_per_row = plan_.fsl_items;
            const auto first_item = first_row * plan_.fsl_items;
            const auto items = static_cast<std::uint64_t>(chunk_values) * plan_.fsl_items;
            if (plan_.fsl_item_validity) {
                const auto& bits = chunk.extra_buffers[0];
                if (bits.size() != static_cast<std::size_t>((items + 7U) / 8U)) {
                    error_ = "fixed_size_list element validity is " + std::to_string(bits.size()) + " bytes for " +
                             std::to_string(items) + " elements";
                    return false;
                }
                append_item_validity(out_, bits.data(), items, first_item);
            } else {
                append_item_validity(out_, nullptr, items, first_item);
            }
        }
        if (plan_.fsl_outer_items != 0U) {
            out_.outer_items_per_row = plan_.fsl_outer_items;
            const auto first_outer = first_row * plan_.fsl_outer_items;
            const auto outer = static_cast<std::uint64_t>(chunk_values) * plan_.fsl_outer_items;
            const auto& bits = chunk.extra_buffers[1];
            if (plan_.fsl_outer_validity && bits.size() < static_cast<std::size_t>((outer + 7U) / 8U)) {
                error_ = "nested fixed_size_list outer validity is " + std::to_string(bits.size()) + " bytes for " +
                         std::to_string(outer) + " elements";
                return false;
            }
            append_element_bits(out_.outer_item_validity, out_.outer_item_null_count,
                                plan_.fsl_outer_validity ? bits.data() : nullptr, outer, first_outer);
        }
        return true;
    }

    const EncodingsIo& io_;
    const pb::Field& field_;
    const pb::ColumnMetadata& column_;
    ColumnValues& out_;
    std::string& error_;
    const ColumnEncodingPlan& plan_;  // the column's (its first page's) plan
    const std::uint64_t declared_rows_;
    std::size_t bytes_per_value_ = 0;
    std::vector<std::uint8_t> control_;
    std::vector<std::uint8_t> payload_;
    Scratch<std::vector<miniblock::ChunkView>> chunks_scratch_;
    std::vector<miniblock::ChunkView>& chunks_ = chunks_scratch_.get();
    std::vector<std::uint8_t> raw_;  // one unframed chunk of a General-wrapped bit-packed value buffer
    ColumnEncodingPlan later_page_;
    const ColumnEncodingPlan* plan_page_ = nullptr;  // the page being decoded: plan_ or later_page_
    bool bitpacked_ = false;
    bool nullable_ = false;
    bool any_levels_ = false;
    std::uint64_t validity_rows_ = 0;
    std::uint64_t page_rows_before_ = 0;
};

/// Decodes a fixed-width column, flat or bit-packed (the path every other plan falls back to).
/// One branch of decode_column_impl, which has already bounded the row count.
bool decode_fixed_width_column(const EncodingsIo& io, const pb::Field& on_disk_field,
                               const pb::ColumnMetadata& column_metadata, ColumnValues& out, std::string& error,
                               const ColumnEncodingPlan& encoding_plan, std::uint64_t declared_rows) {
    return FixedWidthDecode(io, on_disk_field, column_metadata, out, error, encoding_plan, declared_rows).run();
}

/// The whole decoder for one physical column. `item_view` is set only for a list column's second
/// pass (decode_list_column), which reads the leaf values as a flat column of items.
bool decode_column_impl(const EncodingsIo& io, const pb::Field& on_disk_field,
                        const pb::ColumnMetadata& column_metadata, ColumnValues& out, std::string& error,
                        const std::shared_ptr<ItemView>& item_view,
                        const std::vector<std::uint8_t>* keep = nullptr) {
    error.clear();
    out = ColumnValues{};

    // The per-page row count comes from the untrusted protobuf. Bound the declared total up front
    // (overflow-safe) so no decode branch below can be tricked into a runaway allocation; the inner
    // loops then run without re-checking.
    std::uint64_t declared_rows = 0;
    for (const auto& page : column_metadata.pages) {
        if (!checked_add(declared_rows, page.length, declared_rows)) {
            error = "column page row count overflows";
            return false;
        }
    }
    if (declared_rows > default_read_limits().max_rows_per_column) {
        error = "column row count exceeds safety limit";
        return false;
    }

    // `lance-encoding:blob` is checked FIRST and stays a metadata check. It is a Lance-standard key
    // (stock Lance writes it too) describing the COLUMN's role rather than a page's encoding, and a
    // blob-v2 packed page uses FullZipLayout (PageLayout field 3), which the descriptor classifier
    // below does not model -- classifying first would refuse the library's headline feature.
    const bool blob_packed = field_metadata_is_true(on_disk_field, "lance-encoding:blob");
    if (blob_packed && (on_disk_field.logical_type == "large_binary" || on_disk_field.logical_type == "binary")) {
        return decode_legacy_blob_column(io, on_disk_field, column_metadata, out, error);
    }
    if (blob_packed) {
        return decode_blob_v2_column(io, on_disk_field, column_metadata, out, error);
    }

    // Constant column: the single value is stored once in field metadata; expand to one value per row.
    // Selected from the page descriptor when there is one, from the legacy field metadata otherwise.
    auto encoding_plan = classify_column_encoding(on_disk_field, column_metadata);
    if (item_view) {
        // Item validity comes from the unravelled levels, not from each chunk's definition levels,
        // which here count list and struct layers too. Constant pages are expanded by the nested
        // path itself, so never reach here.
        encoding_plan.repdef = nullptr;
        encoding_plan.item_view = item_view;
        if (encoding_plan.kind == ColumnEncodingKind::kConstant) {
            error = "column '" + on_disk_field.name + "': a constant page reached the nested item pass";
            return false;
        }
    }
    if (encoding_plan.kind == ColumnEncodingKind::kUnsupported) {
        // Refuse by name, before a single buffer byte is interpreted. The old code had no way to do
        // this: with no descriptor read, an encoding it did not implement fell through to the flat
        // path and was misparsed, surfacing later as a size mismatch -- which is why a 3-row
        // stock-Lance table decoded and a 5000-row one did not.
        error = "column '" + on_disk_field.name + "': " + encoding_plan.unsupported_reason;
        return false;
    }

    // A row selection (see decode_flat_column_selected) is only ever taken by a dictionary page, which
    // expands the rows it keeps. Any other page is decoded whole by its caller and picked from.
    if (keep != nullptr && encoding_plan.kind != ColumnEncodingKind::kDict &&
        encoding_plan.kind != ColumnEncodingKind::kDictRle) {
        error = "column '" + on_disk_field.name + "': a row selection reached a page that is not dictionary coded";
        return false;
    }

    // A constant page carries a value when the descriptor has an inline one, or when the page has 1
    // or 3 buffers (value; value + rep + def). 0 or 2 buffers with no inline value is how Lance says
    // every row is null. This is `ConstantPageScheduler::try_new`'s `has_scalar_value` inverted, and
    // it has to be read off the PAGE: a definition layer in the descriptor is equally how a nullable
    // constant column is spelled, so keying "all null" off the layers alone made every nullable
    // string constant read back entirely null. Fixed-width columns escaped it only because they
    // carry their value inline.
    const std::size_t constant_buffer_count =
        column_metadata.pages.empty() ? 0U : column_metadata.pages.front().buffer_sizes.size();
    const bool constant_has_value = encoding_plan.constant_inline_value.has_value() ||
                                    constant_buffer_count == 1U || constant_buffer_count == 3U;
    const bool constant_all_null = encoding_plan.constant_declares_levels && !constant_has_value;

    if (encoding_plan.kind == ColumnEncodingKind::kConstant && constant_all_null) {
        return decode_constant_null_column(on_disk_field, column_metadata, out, error);
    }

    if (encoding_plan.kind == ColumnEncodingKind::kConstant) {
        return decode_constant_column(io, on_disk_field, column_metadata, out, error, encoding_plan);
    }

    // Run-length encoded fixed-width column: one chunk with two buffers (run values + run lengths).
    if (encoding_plan.kind == ColumnEncodingKind::kRle) {
        return decode_rle_column(io, on_disk_field, column_metadata, out, error, encoding_plan, declared_rows);
    }

    // Dictionary with RLE'd indices: buffer[1] = the miniblock payload, buffer[2] = the dictionary.
    //
    // This branch used to parse the payload itself as [u16 num_levels][u32 size0][u32 size1] and take
    // the whole page to be one chunk. That is nanolance's own dict-rle page and nothing else. Lance
    // writes the ordinary miniblock grammar -- a chunk header whose shape the descriptor declares,
    // as many chunks as the page needs -- so a pylance column with runs decoded only its first 1024
    // values per chunk read and then failed downstream with a buffer-size mismatch rather than
    // anything naming the cause. A repetitive string column past ~5000 rows is exactly that shape,
    // and so is any integer column with runs, whose dictionary is fixed-width rather than variable.
    if (encoding_plan.kind == ColumnEncodingKind::kDictRle) {
        return decode_dict_rle_column(io, on_disk_field, column_metadata, out, error, encoding_plan, keep);
    }

    // Structural dictionary column: buffer[1] = bitpacked u32 indices, buffer[2] = dictionary.
    //
    // The dictionary block comes in two shapes and the descriptor says which. `Variable` is a block
    // with an offset header, which is what a low-cardinality string column gets. `Flat(N)` is N-bit
    // values end to end with no header at all, which is what Lance builds for a time64 or decimal128
    // column once its cardinality justifies a dictionary. Reading a flat block as a variable-width
    // one read the first value as an offset header and refused with "dict block header invalid".
    if (encoding_plan.kind == ColumnEncodingKind::kDict) {
        return decode_dict_column(io, on_disk_field, column_metadata, out, error, encoding_plan, keep);
    }

    // FullZip: values stored row by row, each behind a control word. What Lance writes when a page's
    // longest value is 256 bytes or more -- a long string, or a float32 fixed_size_list of 64+ dims.
    if (encoding_plan.kind == ColumnEncodingKind::kFullZip) {
        return decode_full_zip_column(io, on_disk_field, column_metadata, out, error, item_view);
    }

    // Byte-stream-split + zstd fixed-width column (float/double): each page's payload is a zstd frame
    // of vlen contiguous byte-planes; un-zstd then inverse-transpose to reconstruct the original bytes.
    if (encoding_plan.kind == ColumnEncodingKind::kBssZstd) {
        return decode_bss_zstd_column(io, on_disk_field, column_metadata, out, error, encoding_plan, declared_rows);
    }

    // bool is always bit-packed on disk (1 bit/value, LSB-first), matching stock Lance's own
    // Flat{bits_per_value:1} representation -- the writer never tags it, since it's not opt-in (see
    // data_file_writer.cpp's bool_pack). nanolance's internal representation stays one byte per value.
    if (encoding_plan.kind == ColumnEncodingKind::kBoolPacked) {
        return decode_bool_packed_column(io, column_metadata, out, error, encoding_plan, declared_rows);
    }

    if (encoding_plan.kind == ColumnEncodingKind::kVariable) {
        return decode_variable_column(io, on_disk_field, column_metadata, out, error, encoding_plan, declared_rows);
    }

    return decode_fixed_width_column(io, on_disk_field, column_metadata, out, error, encoding_plan, declared_rows);
}


/// Append `count` bits of `src` (empty = all valid) to `dst`, which already holds `at` bits.
void append_validity_bits(std::vector<std::uint8_t>& dst, std::uint64_t& dst_nulls, std::uint64_t at,
                          const std::vector<std::uint8_t>& src, std::uint64_t src_nulls, std::uint64_t count) {
    namespace col = ::nanom::columnar;
    if (src.empty() && dst.empty()) {
        return;  // still all valid
    }
    if (dst.empty()) {
        dst.assign(static_cast<std::size_t>((at + 7U) / 8U), 0U);
        col::set_bits(dst.data(), 0U, static_cast<std::size_t>(at));
    }
    dst.resize(static_cast<std::size_t>((at + count + 7U) / 8U), 0U);
    if (src.empty()) {
        col::set_bits(dst.data(), static_cast<std::size_t>(at), static_cast<std::size_t>(count));
    } else if (!col::copy_bits(std::as_bytes(std::span(src)), static_cast<std::size_t>(count),
                               std::as_writable_bytes(std::span(dst)), static_cast<std::size_t>(at))) {
        // A source bitmap shorter than its length: the bits it lacks are taken as null.
        for (std::uint64_t i = 0; i < count && (i >> 3U) < src.size(); ++i) {
            if (((src[static_cast<std::size_t>(i >> 3U)] >> (i & 7U)) & 1U) != 0U) {
                const auto d = at + i;
                dst[static_cast<std::size_t>(d >> 3U)] |= static_cast<std::uint8_t>(1U << (d & 7U));
            }
        }
    }
    dst_nulls += src_nulls;
}

/// Append one page's decoded leaf values to the column's. Validity is not touched: for a list it
/// comes from the unravelled levels.
bool append_leaf_values(ColumnValues& dst, ColumnValues& src, std::string& error) {
    if (!src.item_validity.empty()) {
        // A second bitmap, per vector element, that nothing here would carry: refuse, never drop it.
        error = "null elements in a fixed_size_list under a list or nullable struct are not read yet";
        return false;
    }
    if (dst.kind == ColumnValues::Kind::FixedWidth) {
        if (src.kind != ColumnValues::Kind::FixedWidth) {
            error = "list pages decoded to different value kinds";
            return false;
        }
        if (dst.fixed.empty()) {
            std::swap(dst.fixed, src.fixed);  // the first page: take its buffer rather than copy it
        } else {
            dst.fixed.insert(dst.fixed.end(), src.fixed.begin(), src.fixed.end());
        }
        return true;
    }
    if (src.kind != ColumnValues::Kind::VariableWidth || src.variable.large != dst.variable.large) {
        error = "list pages decoded to different value kinds";
        return false;
    }
    if (src.variable.offsets.empty()) {
        return true;  // a page with no items
    }
    const auto width = static_cast<std::size_t>(src.variable.large ? 8U : 4U);
    const auto base = read_list_offset(dst.variable.offsets, dst.variable.offsets.size() / width - 1U, dst.variable.large);
    const auto first = read_list_offset(src.variable.offsets, 0, src.variable.large);
    if (dst.variable.data.empty() && dst.variable.offsets.size() == width && base == 0 && first == 0) {
        // Nothing appended yet: take the page's buffers, as the fixed-width case does, instead of copying them.
        std::swap(dst.variable.data, src.variable.data);
        std::swap(dst.variable.offsets, src.variable.offsets);
        return true;
    }
    for (std::size_t i = 1; i < src.variable.offsets.size() / width; ++i) {
        append_list_offset(dst.variable.offsets, base + read_list_offset(src.variable.offsets, i, src.variable.large) - first,
                           dst.variable.large);
    }
    dst.variable.data.insert(dst.variable.data.end(), src.variable.data.begin(), src.variable.data.end());
    return true;
}

/// Decode `count` levels stored as raw u16 (no compression declared) or through `encoding`.
bool decode_level_buffer(const std::vector<std::uint8_t>& bytes, const page_layout::Compressive* encoding,
                         std::uint64_t count, std::vector<std::uint16_t>& out, std::string& error) {
    // Levels are u16, so the decoded size bounds the count. The count is not bounded by the bytes the
    // levels take: RLE and bitpacked levels compress well, and a zero-width encoding stores none at all
    // (every level is 0). A raw buffer that is empty holds no levels (a constant page with no repetition
    // stores an empty buffer for them).
    if (count > std::numeric_limits<std::uint32_t>::max() || count > default_read_limits().max_uncompressed_bytes / 2U) {
        error = "a page declares an implausible " + std::to_string(count) + " levels";
        return false;
    }
    if (encoding != nullptr && zero_width_levels(*encoding)) {
        if (!bytes.empty()) {
            error = "0-bit levels carry " + std::to_string(bytes.size()) + " bytes";
            return false;
        }
        out.assign(static_cast<std::size_t>(count), std::uint16_t{0});
        return true;
    }
    if (encoding == nullptr && bytes.empty()) {
        out.clear();
        return true;
    }
    if (encoding == nullptr && count == 0U) {
        // Raw u16 levels: pylance leaves the count out (proto3's 0) and the buffer size says it.
        count = bytes.size() / 2U;
    }
    out.resize(static_cast<std::size_t>(count));
    if (encoding == nullptr) {
        if (bytes.size() != count * 2U) {
            error = "raw levels are " + std::to_string(bytes.size()) + " bytes for " + std::to_string(count);
            return false;
        }
        if (!bytes.empty()) {  // an empty vector's data() may be null, and memcpy from null is UB
            std::memcpy(out.data(), bytes.data(), bytes.size());
        }
        return true;
    }
    return decode_levels(bytes, *encoding, static_cast<std::uint32_t>(count), out.data(), error);
}

/// A nested column: one leaf's values under list layers, nullable struct layers, or both
/// (docs/NESTED_COLUMNS.md).
///
/// Page by page, two steps. First the page's repetition and definition levels are unravelled into
/// per-layer offsets and validity (src/encoding/repdef.cpp). Then its values are read through the ordinary
/// decoders as a flat page of ITEMS -- the same page, declaring its item count instead of its row
/// count, with each chunk's value count taken from the page's metadata words -- so every value
/// encoding (bit-packing, dictionaries, FSST, RLE) works inside a list without a second copy. A
/// constant page (all lists empty or null, or one repeated item) carries its levels as buffers.
/// Part of a list column's MiniBlock page, for take(): chunks [first, last] of it, cut out by
/// adjusting the page's metadata and payload buffer offsets (see take_windows). Its first level may
/// continue a row begun in an earlier chunk, and its last row may run on into a later one: the
/// decoder makes the leading fragment a row of its own, and the caller drops both.
struct NestedPageWindow {
    bool active = false;
    std::vector<std::uint64_t> chunk_items;  // values in each chunk of the window
    std::uint64_t rows = 0;                  // out: rows (fragments included) the window decoded to
};

/// The state one decode_nested_column call carries from page to page: the column's shape, the
/// pooled scratch buffers its pages are read into, and the output layers and item validity so far.
struct NestedDecodeState {
    const EncodingsIo& io;
    const pb::Field& on_disk_field;
    bool variable;
    std::size_t value_bytes;
    std::vector<std::uint8_t>& control;
    std::vector<std::uint8_t>& payload;
    std::vector<miniblock::ChunkView>& chunks;
    std::vector<std::uint16_t>& rep;
    std::vector<std::uint16_t>& def;
    std::vector<ColumnValues::NestedLayer> layers{};  // outermost first
    std::vector<std::uint8_t> item_validity{};
    std::uint64_t item_nulls = 0;
    std::uint64_t items_total = 0;
    std::vector<bool> shape{};  // per layer, innermost first: is it a list? Must agree across pages
};

/// One page of a nested column while decode_nested_column decodes it: its levels, then its items.
struct NestedPageState {
    bool has_rep = false;
    bool has_def = false;
    std::uint64_t num_items = repdef::kInferItems;
    const std::vector<std::uint8_t>* layer_kinds = nullptr;
    std::vector<std::uint64_t> items;
    std::uint64_t page_rows = 0;
    ColumnValues full_zip_values;
    ColumnValues page_values;
};

/// Decodes the repetition and definition levels of a mini-block page's chunks into the column's rep
/// and def buffers. One step of decode_nested_column, for the MiniBlock layout.
bool decode_nested_chunk_levels(NestedDecodeState& st, const miniblock::ChunkShape& chunk_shape, bool has_rep,
                                const page_layout::PageLayout& layout, const std::string& where,
                                std::string& error) {
    const auto& chunks = st.chunks;
    auto& rep = st.rep;
    auto& def = st.def;
    const auto& mb = layout.mini_block;
    std::size_t page_levels = 0;
    for (const auto& chunk : chunks) {
        page_levels += chunk.num_levels;
    }
    if (has_rep) {
        rep.reserve(page_levels);
    }
    if (chunk_shape.has_definition) {
        def.reserve(page_levels);
    }
    for (const auto& chunk : chunks) {
        const auto n = chunk.num_levels;
        if (n == 0U) {
            continue;
        }
        if ((has_rep && chunk.rep.empty() && !zero_width_levels(*mb.rep_compression)) ||
            (chunk_shape.has_definition && chunk.repdef.empty() && !zero_width_levels(*mb.repdef_compression))) {
            error = where + "a chunk declares " + std::to_string(n) + " levels but carries no " +
                    (has_rep && chunk.rep.empty() ? "repetition (" + page_layout::describe_encoding(*mb.rep_compression)
                                                  : "definition (" +
                                                        page_layout::describe_encoding(*mb.repdef_compression)) +
                    ") level buffer";
            return false;
        }
        if (has_rep) {
            rep.resize(rep.size() + n);
            if (!decode_levels(chunk.rep, *mb.rep_compression, n, rep.data() + rep.size() - n, error)) {
                error = where + "repetition levels: " + error;
                return false;
            }
        }
        if (chunk_shape.has_definition) {
            def.resize(def.size() + n);
            if (!decode_levels(chunk.repdef, *mb.repdef_compression, n, def.data() + def.size() - n, error)) {
                error = where + "definition levels: " + error;
                return false;
            }
        }
    }
    return true;
}

/// Decodes the levels of a mini-block page: its chunks' items and levels, cut down to the window when
/// the caller reads one. One step of decode_nested_column, for the MiniBlock layout.
bool decode_nested_mini_block_levels(NestedDecodeState& st, const pb::ColumnPage& page,
                                     const page_layout::PageLayout& layout, const std::string& where,
                                     NestedPageWindow* window, NestedPageState& page_state, std::string& error) {
    const EncodingsIo& io = st.io;
    auto& control = st.control;
    auto& payload = st.payload;
    auto& chunks = st.chunks;
    auto& rep = st.rep;
    bool& has_rep = page_state.has_rep;
    bool& has_def = page_state.has_def;
    std::uint64_t& num_items = page_state.num_items;
    const std::vector<std::uint8_t>*& layer_kinds = page_state.layer_kinds;
    std::vector<std::uint64_t>& items = page_state.items;
    std::uint64_t& page_rows = page_state.page_rows;
    const auto& mb = layout.mini_block;
    has_rep = mb.has_repetition;
    if (has_rep && mb.rep_compression == nullptr) {
        error = where + "a page declares repetition levels but no encoding for them";
        return false;
    }
    miniblock::ChunkShape chunk_shape;
    chunk_shape.has_repetition = has_rep;
    chunk_shape.has_definition = mb.repdef_compression != nullptr;
    chunk_shape.large_buffer_sizes = mb.has_large_chunk;
    chunk_shape.num_buffers = mb.num_buffers != 0U ? mb.num_buffers : 2U;
    if (!read_page_buffers(io, page, false, control, payload, error) ||
        !miniblock::split_payload(payload, chunk_shape, chunks, error) ||
        (window == nullptr &&
         !miniblock::decode_chunk_items(control, mb.has_large_chunk, mb.num_items, items, error))) {
        error = where + error;
        return false;
    }
    if (window != nullptr) {
        items = window->chunk_items;
    }
    if (items.size() != chunks.size()) {
        error = where + std::to_string(chunks.size()) + " chunks but " + std::to_string(items.size()) +
                " metadata words";
        return false;
    }
        if (!decode_nested_chunk_levels(st, chunk_shape, has_rep, layout, where, error)) {
            return false;
        }
    has_def = chunk_shape.has_definition;
    num_items = mb.num_items;
    layer_kinds = &mb.layers;
    if (window != nullptr) {
        num_items = 0;
        for (const auto n : items) {
            num_items += n;
        }
        // A window starting mid-row: its leading levels become a row of their own (dropped
        // by the caller). Whatever list they continue, the layers outside it are valid, so
        // promoting the first level to a row start keeps the levels well formed.
        std::uint16_t max_rep = 0;
        for (const auto kind : mb.layers) {
            max_rep = static_cast<std::uint16_t>(max_rep + (repdef::is_list_layer(kind) ? 1U : 0U));
        }
        if (!has_rep) {
            // No list (a nullable struct's child): one value slot per row, so a window of
            // chunks is whole rows.
            page_rows = num_items;
        } else {
            if (rep.empty()) {
                error = where + "a page window holds no repetition levels";
                return false;
            }
            rep[0] = max_rep;
            page_rows = static_cast<std::uint64_t>(std::count(rep.begin(), rep.end(), max_rep));
        }
        window->rows = page_rows;
    }
    return true;
}

/// Reads a sparse page's structural buffers and its value chunks' metadata, and unravels the page to the
/// per-layer offsets and validity a level-encoded page gives. One step of decode_nested_column, for the
/// Sparse layout (nanolance/sparse_layout.hpp). The values are read later, as mini-block chunks.
bool decode_nested_sparse_levels(NestedDecodeState& st, const pb::ColumnPage& page,
                                 const page_layout::PageLayout& layout, const std::string& where,
                                 NestedPageState& page_state, std::vector<repdef::UnraveledLayer>& unraveled,
                                 std::string& error) {
    const EncodingsIo& io = st.io;
    const auto& sparse_layout = layout.sparse;
    std::size_t structural = 0;
    if (page.buffer_offsets.size() != page.buffer_sizes.size() ||
        !sparse::structural_buffer_count(sparse_layout, structural, error) ||
        page.buffer_offsets.size() != 2U + structural) {
        error = where + (error.empty() ? "a sparse page's buffers do not match its layers" : error);
        return false;
    }
    std::vector<std::uint8_t> meta;
    if (!io.read(page.buffer_offsets[0], page.buffer_sizes[0], meta, error)) {
        error = where + error;
        return false;
    }
    std::vector<std::vector<std::uint8_t>> buffers(structural);
    for (std::size_t i = 0; i < structural; ++i) {
        if (!io.read(page.buffer_offsets[2U + i], page.buffer_sizes[2U + i], buffers[i], error)) {
            error = where + error;
            return false;
        }
    }
    std::vector<std::uint64_t> items;
    if (!sparse::chunk_items(meta, page.buffer_sizes[1], sparse_layout.num_visible_items, items, error) ||
        !sparse::unravel(sparse_layout, page.length, st.on_disk_field.nullable, buffers, unraveled, error)) {
        error = where + error;
        return false;
    }
    page_state.items = std::move(items);
    return true;
}

/// Decodes the levels of a constant page: its repetition and definition level buffers, and the layers
/// they describe. One step of decode_nested_column, for the Constant layout.
bool decode_nested_constant_levels(NestedDecodeState& st, const pb::ColumnPage& page,
                                   const page_layout::PageLayout& layout, const std::string& where,
                                   NestedPageState& page_state, std::string& error) {
    const EncodingsIo& io = st.io;
    auto& control = st.control;
    auto& payload = st.payload;
    auto& rep = st.rep;
    auto& def = st.def;
    bool& has_rep = page_state.has_rep;
    bool& has_def = page_state.has_def;
    const std::vector<std::uint8_t>*& layer_kinds = page_state.layer_kinds;
    // Buffers: [rep, def] after the value when the value is not inline; no value at all when
    // every item is null or there are none.
    const auto& c = layout.constant;
    const std::size_t buffers = page.buffer_offsets.size();
    if (page.buffer_sizes.size() != buffers || (buffers != 2U && buffers != 3U) ||
        (c.inline_value.has_value() && buffers != 2U)) {
        error = where + "a constant list page has " + std::to_string(buffers) + " buffers";
        return false;
    }
    const std::size_t rep_at = buffers == 3U ? 1U : 0U;
    if (!io.read(page.buffer_offsets[rep_at], page.buffer_sizes[rep_at],
                                    control, error) ||
        !io.read(page.buffer_offsets[rep_at + 1U],
                                    page.buffer_sizes[rep_at + 1U], payload, error) ||
        !decode_level_buffer(control, c.rep_compression.get(), c.num_rep_values, rep, error) ||
        !decode_level_buffer(payload, c.def_compression.get(), c.num_def_values, def, error)) {
        error = where + error;
        return false;
    }
    // A constant under a nullable struct but in no list stores an empty repetition buffer; one
    // under lists whose every layer is all-valid (a map's constant key, say) stores an empty
    // definition buffer -- there is nothing to define. With both empty the page has no levels
    // to infer its items from, and the definition path reports that.
    has_rep = !rep.empty();
    has_def = !def.empty() || rep.empty();
    layer_kinds = &c.layers;
    return true;
}

/// Decodes the values of a FullZip page, which come first because they are what yields its levels. One
/// step of decode_nested_column, for the FullZip layout.
bool decode_nested_full_zip_values(NestedDecodeState& st, const pb::ColumnPage& page, NestedPageWindow* window,
                                   const std::string& where, NestedPageState& page_state, std::string& error) {
    const EncodingsIo& io = st.io;
    const pb::Field& on_disk_field = st.on_disk_field;
    auto& rep = st.rep;
    auto& def = st.def;
    bool& has_rep = page_state.has_rep;
    bool& has_def = page_state.has_def;
    std::uint64_t& num_items = page_state.num_items;
    std::uint64_t& page_rows = page_state.page_rows;
    ColumnValues& full_zip_values = page_state.full_zip_values;
    pb::ColumnMetadata one_page;
    one_page.pages.push_back(page);
    auto view = std::make_shared<ItemView>();
    view->full_zip_window = window != nullptr;
    if (!decode_column_impl(io, on_disk_field, one_page, full_zip_values, error, view)) {
        return false;
    }
    if (window != nullptr) {
        // Whole rows of a list page: the values counted from its bytes; rows as the caller cut.
        if (!has_rep) {
            error = where + "a FullZip page window without lists";
            return false;
        }
        num_items = view->full_zip_visible;
        window->rows = page_rows;
    }
    if (has_def) {
        def = std::move(view->full_zip_levels);
    }
    if (has_rep) {
        rep = std::move(view->full_zip_rep);
    }
    return true;
}

/// Unravels a page's repetition and definition levels into its layers. One step of decode_nested_column,
/// after the page's levels are decoded.
bool decode_nested_unravel_page(NestedDecodeState& st, NestedPageState& page_state, const std::string& where,
                                std::vector<repdef::UnraveledLayer>& unraveled, std::string& error) {
    auto& rep = st.rep;
    auto& def = st.def;
    bool& has_rep = page_state.has_rep;
    bool& has_def = page_state.has_def;
    const std::vector<std::uint8_t>* layer_kinds = page_state.layer_kinds;
    std::uint64_t& num_items = page_state.num_items;
    std::uint64_t& page_rows = page_state.page_rows;
    if (!repdef::unravel(rep, has_rep, def, has_def, *layer_kinds, num_items, unraveled, error)) {
        error = where + error;
        return false;
    }
    if (unraveled.back().length != page_rows) {
        error = where + "levels describe " + std::to_string(unraveled.back().length) + " rows, the page " +
                std::to_string(page_rows);
        return false;
    }
    return true;
}

/// Checks that a page's list layers agree with the column's first page, and takes the column's shape
/// from the first page. One step of decode_nested_column.
bool decode_nested_page_shape(NestedDecodeState& st, const std::vector<repdef::UnraveledLayer>& unraveled,
                              std::size_t page_index, const std::string& where, std::string& error) {
    std::vector<bool>& shape = st.shape;
    std::vector<ColumnValues::NestedLayer>& layers = st.layers;
    std::vector<bool> page_shape;
    for (const auto& layer : unraveled) {
        page_shape.push_back(repdef::is_list_layer(layer.kind));
    }
    if (page_index == 0U) {
        shape = page_shape;
        layers.resize(shape.size() - 1U);
        for (std::size_t k = 1; k < shape.size(); ++k) {
            auto& layer = layers[layers.size() - k];
            layer.is_list = shape[k];
            layer.fsl_items = unraveled[k].fsl_items;
            if (layer.is_list) {
                layer.offsets.push_back(0);
            }
        }
    } else if (page_shape != shape) {
        error = where + "its list layers differ from the column's first page";
        return false;
    } else {
        for (std::size_t k = 1; k < shape.size(); ++k) {
            if (layers[layers.size() - k].fsl_items != unraveled[k].fsl_items) {
                error = where + "its fixed-size-list layers differ from the column's first page";
                return false;
            }
        }
    }
    return true;
}

/// Decodes the items of a constant page: one value repeated for every item, or every item null. One
/// step of decode_nested_column, for a page whose items are not read from its buffers.
bool decode_nested_constant_items(NestedDecodeState& st, const pb::ColumnPage& page,
                                  const page_layout::PageLayout& layout,
                                  const std::vector<repdef::UnraveledLayer>& unraveled, const std::string& where,
                                  const ColumnValues& out, ColumnValues& page_values, std::string& error) {
    const EncodingsIo& io = st.io;
    auto& control = st.control;
    const bool variable = st.variable;
    const std::size_t value_bytes = st.value_bytes;
    const auto page_items = unraveled[0].length;
    // One value repeated for every item -- or, with no value stored, every item null.
    const auto& c = layout.constant;
    std::vector<std::uint8_t> value;
    if (page.buffer_offsets.size() == 3U) {  // [value, rep, def]
        if (!io.read(page.buffer_offsets[0], page.buffer_sizes[0], control,
                                        error)) {
            return false;
        }
        if (variable) {
            if (!scalar_value::decode_variable(control, value, error)) {
                error = where + error;
                return false;
            }
        } else {
            value = control;
        }
    } else if (c.inline_value.has_value()) {
        value = *c.inline_value;
    } else if (unraveled[0].null_count != page_items) {
        error = where + "a constant list page stores no value but has valid items";
        return false;
    } else if (!variable) {
        value.assign(value_bytes, 0U);
    }
    if (!variable && value.size() != value_bytes) {
        error = where + "constant item is " + std::to_string(value.size()) + " bytes, the type " +
                std::to_string(value_bytes);
        return false;
    }
    std::uint64_t total = 0;
    if (!checked_mul(page_items, static_cast<std::uint64_t>(std::max<std::size_t>(value.size(), 1U)), total) ||
        total > default_read_limits().max_uncompressed_bytes) {
        error = where + "constant list page expands past the decoded-size limit";
        return false;
    }
    page_values.kind = out.kind;
    page_values.variable.large = out.variable.large;
    // The expanded size is known: reserve it, rather than letting a page of large repeated values
    // (300 KB x 1,009 rows) reallocate and copy its way up to hundreds of megabytes.
    if (variable) {
        page_values.variable.data.reserve(static_cast<std::size_t>(total));
        page_values.variable.offsets.reserve(static_cast<std::size_t>(page_items + 1U) *
                                             (out.variable.large ? 8U : 4U));
        append_list_offset(page_values.variable.offsets, 0, out.variable.large);
    } else {
        page_values.fixed.reserve(static_cast<std::size_t>(total));
    }
    for (std::uint64_t i = 0; i < page_items; ++i) {
        if (variable) {
            page_values.variable.data.insert(page_values.variable.data.end(), value.begin(), value.end());
            append_list_offset(page_values.variable.offsets,
                               static_cast<std::int64_t>(page_values.variable.data.size()), out.variable.large);
        } else {
            page_values.fixed.insert(page_values.fixed.end(), value.begin(), value.end());
        }
    }
    return true;
}

/// Decodes a page's items into page_state.page_values, from the page's layout. One step of
/// decode_nested_column.
bool decode_nested_page_values(NestedDecodeState& st, const pb::ColumnPage& page,
                               const page_layout::PageLayout& layout, NestedPageState& page_state,
                               const std::vector<repdef::UnraveledLayer>& unraveled, const ColumnValues& out,
                               const std::string& where, std::string& error) {
    const EncodingsIo& io = st.io;
    const pb::Field& on_disk_field = st.on_disk_field;
    const auto page_items = unraveled[0].length;
    ColumnValues& full_zip_values = page_state.full_zip_values;
    ColumnValues& page_values = page_state.page_values;
    std::vector<std::uint64_t>& items = page_state.items;
    // The page's items.
    if (layout.kind == page_layout::LayoutKind::kFullZip) {
        page_values = std::move(full_zip_values);
    } else if (layout.kind == page_layout::LayoutKind::kMiniBlock) {
        pb::ColumnMetadata one_page;
        one_page.pages.push_back(page);
        one_page.pages.back().length = page_items;
        auto view = std::make_shared<ItemView>();
        view->page_chunk_items.push_back(std::move(items));
        if (!decode_column_impl(io, on_disk_field, one_page, page_values, error, view)) {
            return false;
        }
    } else if (layout.kind == page_layout::LayoutKind::kSparse && page_items != 0U) {
        // The value chunks are mini-block chunks with no levels: the page is read as one, with the
        // descriptor the sparse layout's own value encoding gives and the item counts its metadata holds.
        pb::ColumnPage value_page = page;
        value_page.encoding = sparse::value_descriptor(layout.sparse, layout.sparse.num_visible_items);
        value_page.length = page_items;
        pb::ColumnMetadata one_page;
        one_page.pages.push_back(std::move(value_page));
        auto view = std::make_shared<ItemView>();
        view->page_chunk_items.push_back(std::move(items));
        if (!decode_column_impl(io, on_disk_field, one_page, page_values, error, view)) {
            error = where + error;
            return false;
        }
    } else if (page_items != 0U) {
        if (!decode_nested_constant_items(st, page, layout, unraveled, where, out, page_values, error)) {
            return false;
        }
    } else {
        page_values.kind = out.kind;
        page_values.variable.large = out.variable.large;
    }
    return true;
}

/// Carries a fixed_size_list page's element validity into the column's output, at the element offset
/// of the page's first item. One step of decode_nested_column. Lance marks every element of a null
/// item null as well; those bits are kept with the rest, because the Arrow child they land in must
/// carry a null element inside a valid item exactly where pylance wrote one.
bool decode_nested_fixed_list_validity(ColumnValues& page_values, ColumnValues& out, std::uint64_t items_before,
                                       std::uint64_t per_item, std::uint64_t page_items, const std::string& where,
                                       std::string& error) {
    if (per_item == 0U) {
        return true;  // not a fixed_size_list column
    }
    const std::uint64_t count = page_items * per_item;
    if (!page_values.item_validity.empty() && page_values.item_validity.size() < (count + 7U) / 8U) {
        error = where + "fixed_size_list element validity covers fewer elements than the page has";
        return false;
    }
    out.items_per_row = per_item;
    append_item_validity(out, page_values.item_validity.empty() ? nullptr : page_values.item_validity.data(), count,
                         items_before * per_item);
    page_values.item_validity.clear();
    page_values.item_null_count = 0;
    return true;
}

/// Appends a page's validity and layers to the column's. One step of decode_nested_column.
void append_nested_page_layers(NestedDecodeState& st, const std::vector<repdef::UnraveledLayer>& unraveled,
                               std::uint64_t page_items) {
    auto& item_validity = st.item_validity;
    auto& item_nulls = st.item_nulls;
    auto& items_total = st.items_total;
    auto& layers = st.layers;
    // The page's layers: layer k (innermost first, k >= 1) lands in layers[size - k].
    append_validity_bits(item_validity, item_nulls, items_total, unraveled[0].validity, unraveled[0].null_count,
                         page_items);
    items_total += page_items;
    for (std::size_t k = 1; k < unraveled.size(); ++k) {
        auto& dst = layers[layers.size() - k];
        const auto& src = unraveled[k];
        if (dst.is_list) {
            const auto base = dst.offsets.back();
            for (std::size_t i = 1; i < src.offsets.size(); ++i) {
                dst.offsets.push_back(base + src.offsets[i]);
            }
        }
        append_validity_bits(dst.validity, dst.null_count, dst.length, src.validity, src.null_count, src.length);
        dst.length += src.length;
    }
}

bool decode_nested_column(const EncodingsIo& io, const pb::Field& on_disk_field,
                        const pb::ColumnMetadata& column_metadata, ColumnValues& out, std::string& error,
                        std::vector<NestedPageWindow>* windows = nullptr) {
    const auto& logical_type = on_disk_field.logical_type;
    const bool variable = lance_field_is_variable_width(logical_type);
    if (variable) {
        out.kind = ColumnValues::Kind::VariableWidth;
        out.variable.large = lance_logical_type_has_large_offsets(logical_type);
        append_list_offset(out.variable.offsets, 0, out.variable.large);
    } else {
        out.kind = ColumnValues::Kind::FixedWidth;
    }
    const std::size_t value_bytes = variable ? 0U : lance_logical_type_value_bytes(logical_type);
    if (!variable && value_bytes == 0U) {
        error = "column '" + on_disk_field.name + "': list items of type " + logical_type + " are not read yet";
        return false;
    }

    // Pooled per thread: a large list column is decoded window by window, and fresh buffers each time
    // made glibc grow and trim its heap around every window (a nanolance-written list<int64> read 45%
    // slower than with a retaining malloc).
    PageScratch control_scratch;
    PageScratch payload_scratch;
    auto& control = control_scratch.get();
    auto& payload = payload_scratch.get();
    Scratch<std::vector<miniblock::ChunkView>> chunks_scratch;
    auto& chunks = chunks_scratch.get();
    Scratch<std::vector<std::uint16_t>> rep_scratch;
    Scratch<std::vector<std::uint16_t>> def_scratch;
    auto& rep = rep_scratch.get();
    auto& def = def_scratch.get();
    NestedDecodeState st{io, on_disk_field, variable, value_bytes, control, payload, chunks, rep, def};
    // Elements per item when the leaf items are fixed_size_list rows (0 otherwise).
    std::string fsl_element;
    std::uint64_t fsl_items = 0;
    if (!lance_fixed_size_list_parts(on_disk_field.logical_type, fsl_element, fsl_items)) {
        fsl_items = 0;
    }
    std::uint64_t rows_total = 0;
    for (const auto& page : column_metadata.pages) {
        rows_total += page.length;  // only guides reserve_projected; overflow would just skip it
    }
    std::uint64_t rows_done = 0;
    for (std::size_t page_index = 0; page_index < column_metadata.pages.size(); ++page_index) {
        const auto& page = column_metadata.pages[page_index];
        const auto where = "column '" + on_disk_field.name + "' page " + std::to_string(page_index) + ": ";
        NestedPageWindow* window =
            windows != nullptr && (*windows)[page_index].active ? &(*windows)[page_index] : nullptr;
        NestedPageState page_state;
        page_state.page_rows = page.length;
        page_layout::PageLayout layout;
        std::string why;
        if (!page_layout::decode_page_layout(page.encoding, layout, why)) {
            error = where + why;
            return false;
        }
        rep.clear();
        def.clear();
        std::vector<repdef::UnraveledLayer> sparse_unraveled;
        if (layout.kind == page_layout::LayoutKind::kMiniBlock) {
            if (!decode_nested_mini_block_levels(st, page, layout, where, window, page_state, error)) {
                return false;
            }
        } else if (layout.kind == page_layout::LayoutKind::kConstant) {
            if (!decode_nested_constant_levels(st, page, layout, where, page_state, error)) {
                return false;
            }
        } else if (layout.kind == page_layout::LayoutKind::kSparse) {
            if (!decode_nested_sparse_levels(st, page, layout, where, page_state, sparse_unraveled, error)) {
                return false;
            }
        } else if (layout.kind == page_layout::LayoutKind::kFullZip) {
            // Long values under lists or null structs: the levels are in each value's control word,
            // which the FullZip value pass reads anyway and hands back.
            page_state.has_rep = layout.full_zip.bits_rep != 0U;
            page_state.has_def = layout.full_zip.bits_def != 0U;
            page_state.num_items = page_state.has_rep ? layout.full_zip.num_visible_items : page.length;
            page_state.layer_kinds = &layout.full_zip.layers;
        } else {
            error = where + "unsupported page layout in a nested column: " + page_layout::describe(layout);
            return false;
        }

        // FullZip: the values come first, because they are what yields the levels.
        if (layout.kind == page_layout::LayoutKind::kFullZip) {
            if (!decode_nested_full_zip_values(st, page, window, where, page_state, error)) {
                return false;
            }
        }

        std::vector<repdef::UnraveledLayer> unraveled;
        if (layout.kind == page_layout::LayoutKind::kSparse) {
            unraveled = std::move(sparse_unraveled);
        } else if (!decode_nested_unravel_page(st, page_state, where, unraveled, error)) {
            return false;
        }
        const auto page_items = unraveled[0].length;
        if (!decode_nested_page_shape(st, unraveled, page_index, where, error)) {
            return false;
        }

        if (!decode_nested_page_values(st, page, layout, page_state, unraveled, out, where, error)) {
            return false;
        }
        if (!decode_nested_fixed_list_validity(page_state.page_values, out, st.items_total, fsl_items, page_items,
                                               where, error)) {
            return false;
        }
        if (!append_leaf_values(out, page_state.page_values, error)) {
            error = where + error;
            return false;
        }
        rows_done += page_state.page_rows;
        reserve_projected(out.fixed, rows_done, rows_total);
        reserve_projected(out.variable.data, rows_done, rows_total);
        reserve_projected(out.variable.offsets, rows_done, rows_total);

        append_nested_page_layers(st, unraveled, page_items);
    }
    if (column_metadata.pages.empty()) {
        error = "column '" + on_disk_field.name + "' has no pages";
        return false;
    }
    if (!variable && out.fixed.size() != st.items_total * value_bytes) {
        error = "column '" + on_disk_field.name + "' decoded " + std::to_string(out.fixed.size()) +
                " bytes for " + std::to_string(st.items_total) + " items";
        return false;
    }
    out.validity = std::move(st.item_validity);
    out.null_count = st.item_nulls;
    out.layers = std::move(st.layers);
    return true;
}

/// Does this column need the nested path? Any page with repetition levels (a list), or with a
/// nullable layer above the item (a struct that can be null). A column whose only nullable layer is
/// the item itself -- by far the common case -- keeps the flat path.
bool column_is_nested(const pb::ColumnMetadata& column_metadata) {
    const auto has_nullable_outer = [](const std::vector<std::uint8_t>& layers) {
        for (std::size_t k = 1; k < layers.size(); ++k) {
            if (layers[k] != repdef::kAllValidItem) {
                return true;
            }
        }
        return false;
    };
    for (const auto& page : column_metadata.pages) {
        if (page.encoding.empty()) {
            continue;
        }
        page_layout::PageLayout layout;
        std::string ignored;
        if (!page_layout::decode_page_layout(page.encoding, layout, ignored)) {
            return false;  // the ordinary path refuses it by name
        }
        switch (layout.kind) {
            case page_layout::LayoutKind::kMiniBlock:
                if (layout.mini_block.has_repetition || has_nullable_outer(layout.mini_block.layers)) {
                    return true;
                }
                break;
            case page_layout::LayoutKind::kConstant:
                if (has_nullable_outer(layout.constant.layers)) {
                    return true;
                }
                break;
            case page_layout::LayoutKind::kFullZip:
                if (layout.full_zip.bits_rep != 0U || has_nullable_outer(layout.full_zip.layers)) {
                    return true;
                }
                break;
            case page_layout::LayoutKind::kSparse:
                // Every sparse page is read by the nested path: its leaf may be nullable with no
                // struct or list above it, which the flat path would not read as validity.
                return true;
            default:
                break;
        }
    }
    return false;
}

}  // namespace

namespace {

/// Whether `take_full_zip_rows` can read a single-layer FullZip page's rows straight from the file:
/// a variable-width page through its repetition index, a fixed-width one (an embedding, say) by its
/// stride, since every row there is a control word and a value slot, null rows included. Lists,
/// nullable structs and variable-width pages without an index take the decode-the-page path.
bool full_zip_row_addressable(const pb::ColumnPage& page, page_layout::PageLayout& layout, FullZipPageParams& params) {
    std::string why;
    if (page.encoding.empty() || page.buffer_offsets.empty() || page.buffer_sizes.empty() ||
        !page_layout::decode_page_layout(page.encoding, layout, why) ||
        layout.kind != page_layout::LayoutKind::kFullZip || layout.full_zip.layers.size() != 1U ||
        !full_zip_page_params(layout, page.length, params, why) || params.bits_rep != 0U ||
        params.constant_items) {
        return false;  // constant items: the page is decoded whole, where the schema's width is known
    }
    if (params.length_bytes == 0U) {
        return params.value_bytes != 0U && params.control_bytes <= 2U &&
               page.buffer_sizes[0] / (params.control_bytes + params.value_bytes) == page.length &&
               page.buffer_sizes[0] % (params.control_bytes + params.value_bytes) == 0U;
    }
    return page.buffer_offsets.size() >= 2U && page.buffer_sizes.size() >= 2U && params.control_bytes <= 1U &&
           params.bits_def <= 1U;
}

/// Fixed-width `take_full_zip_rows`: row k of the page is at k * (control word + value slot).
bool take_full_zip_fixed_rows(const EncodingsIo& io, const std::string& column,
                              const pb::ColumnPage& page, const FullZipPageParams& params,
                              const std::vector<std::uint64_t>& rows, std::size_t begin, std::size_t end,
                              std::uint64_t page_first, ColumnValues& out, std::uint64_t& out_row,
                              std::string& error) {
    const std::uint64_t stride = params.control_bytes + params.value_bytes;
    const auto item_bytes = params.value_bytes - params.item_validity_bytes;
    const std::uint32_t def_mask = params.bits_def == 0U ? 0U : ((1U << params.bits_def) - 1U);
    thread_local std::vector<std::uint8_t> bytes;
    for (std::size_t i = begin; i < end;) {
        // Rows that sit next to each other in the page are one read.
        std::size_t j = i + 1U;
        while (j < end && rows[j] == rows[j - 1U] + 1U) {
            ++j;
        }
        const auto first_local = rows[i] - page_first;
        const auto count = rows[j - 1U] - rows[i] + 1U;
        if (!io.read(page.buffer_offsets[0] + first_local * stride, count * stride, bytes,
                                        error)) {
            return false;
        }
        if (bytes.size() != count * stride) {
            error = "column '" + column + "': FullZip page is shorter than its rows";
            return false;
        }
        for (std::uint64_t k = 0; k < count; ++k) {
            const std::uint8_t* at = bytes.data() + k * stride;
            std::uint32_t word = 0;
            std::memcpy(&word, at, params.control_bytes);  // little-endian
            at += params.control_bytes;
            if (params.outer_items != 0U) {
                // fixed_size_list<fixed_size_list> (see the page decoder): the outer validity leads the slot, the
                // leaf validity follows it.
                out.outer_items_per_row = params.outer_items;
                append_element_bits(out.outer_item_validity, out.outer_item_null_count,
                                    params.outer_validity_bytes != 0U ? at : nullptr, params.outer_items,
                                    out_row * params.outer_items);
                const std::uint8_t* leaf_bits = params.item_validity_bytes > params.outer_validity_bytes
                                                    ? at + params.outer_validity_bytes
                                                    : nullptr;
                append_element_bits(out.item_validity, out.item_null_count, leaf_bits, params.items,
                                    out_row * params.items);
            } else if (params.items != 0U) {
                append_item_validity(out, params.item_validity_bytes != 0U ? at : nullptr, params.items,
                                     out_row * params.items);
            }
            at += params.item_validity_bytes;
            out.fixed.insert(out.fixed.end(), at, at + item_bytes);
            out.validity.resize(static_cast<std::size_t>((out_row + 8U) / 8U), 0U);
            if ((word & def_mask) == 0U) {
                out.validity[static_cast<std::size_t>(out_row >> 3U)] |= static_cast<std::uint8_t>(1U << (out_row & 7U));
            } else {
                ++out.null_count;
            }
            ++out_row;
        }
        i = j;
    }
    return true;
}

/// Append rows `[begin, end)` of `rows` -- all inside `page`, as page-local row numbers relative to
/// `page_first` -- reading each row's bytes through the page's repetition index.
bool take_full_zip_rows(const EncodingsIo& io, const std::string& column, const pb::ColumnPage& page,
                        const FullZipPageParams& params, const std::vector<std::uint64_t>& rows, std::size_t begin,
                        std::size_t end, std::uint64_t page_first, ColumnValues& out, std::uint64_t& out_row,
                        std::string& error) {
    if (params.length_bytes == 0U) {
        return take_full_zip_fixed_rows(io, column, page, params, rows, begin, end, page_first, out, out_row, error);
    }
    const auto index_size = page.buffer_sizes[1];
    const auto width = full_zip::repetition_index_width(index_size, page.length);
    if (width == 0U) {
        error = "column '" + column + "': FullZip repetition index does not have one 1, 2, 4 or 8-byte entry per row";
        return false;
    }
    thread_local std::vector<std::uint8_t> index;
    thread_local std::vector<std::uint8_t> bytes;
    if (!io.read(page.buffer_offsets[1], index_size, index, error)) {
        return false;
    }
    const auto entry = [&](std::uint64_t k) { return full_zip::repetition_index_entry(index, width, k); };
    const auto data_size = page.buffer_sizes[0];
    for (std::size_t i = begin; i < end;) {
        // Rows that sit next to each other in the page are one read.
        std::size_t j = i + 1U;
        while (j < end && rows[j] == rows[j - 1U] + 1U) {
            ++j;
        }
        const auto first_local = rows[i] - page_first;
        const auto last_local = rows[j - 1U] - page_first;
        const auto start = entry(first_local);
        const auto stop = entry(last_local + 1U);
        if (stop < start || stop > data_size) {
            error = "column '" + column + "': FullZip repetition index points past the page";
            return false;
        }
        if (!io.read(page.buffer_offsets[0] + start, stop - start, bytes, error)) {
            return false;
        }
        reserve_full_zip_values(out.variable.data, params, bytes.size());
        for (auto local = first_local; local <= last_local; ++local) {
            const auto row_begin = entry(local) - start;
            const auto row_end = entry(local + 1U) - start;
            if (row_end < row_begin || row_end > bytes.size()) {
                error = "column '" + column + "': FullZip repetition index is not increasing";
                return false;
            }
            std::size_t at = static_cast<std::size_t>(row_begin);
            std::uint32_t def = 0;
            if (params.control_bytes == 1U) {
                if (at >= row_end) {
                    error = "column '" + column + "': FullZip row has no control word";
                    return false;
                }
                def = bytes[at++] & ((1U << params.bits_def) - 1U);
            }
            if (def == 0U) {
                if (row_end - at < params.length_bytes) {
                    error = "column '" + column + "': FullZip row truncated in its length";
                    return false;
                }
                std::uint64_t length = 0;
                std::memcpy(&length, bytes.data() + at, params.length_bytes);
                at += params.length_bytes;
                if (length != row_end - at) {
                    error = "column '" + column + "': FullZip row length disagrees with its index entries";
                    return false;
                }
                if (params.fsst) {
                    if (!fsst::decompress_value(*params.fsst, bytes.data() + at, static_cast<std::size_t>(length),
                                                out.variable.data, error)) {
                        return false;
                    }
                } else if (params.value_scheme != page_layout::BufferScheme::kNone) {
                    if (length != 0U && !decompress_full_zip_value(params.value_scheme, bytes.data() + at,
                                                                   static_cast<std::size_t>(length), out.variable.data,
                                                                   error)) {
                        return false;
                    }
                } else {
                    out.variable.data.insert(out.variable.data.end(), bytes.begin() + static_cast<std::ptrdiff_t>(at),
                                             bytes.begin() + static_cast<std::ptrdiff_t>(at + length));
                }
                if (out.variable.data.size() > default_read_limits().max_uncompressed_bytes) {
                    error = "column '" + column + "' exceeds the decoded-size limit";
                    return false;
                }
                out.validity.resize(static_cast<std::size_t>((out_row + 8U) / 8U), 0U);
                out.validity[static_cast<std::size_t>(out_row >> 3U)] |= static_cast<std::uint8_t>(1U << (out_row & 7U));
            } else {
                out.validity.resize(static_cast<std::size_t>((out_row + 8U) / 8U), 0U);
                ++out.null_count;
            }
            append_list_offset(out.variable.offsets, static_cast<std::int64_t>(out.variable.data.size()),
                               out.variable.large);
            ++out_row;
        }
        i = j;
    }
    return true;
}

/// Small columns, decoded whole and kept for take(). Rows of a list or struct column are found by
/// decoding their page, and a mini-batch of 64 random rows touches nearly every page of a small
/// column -- COCO's `objects` decoded all 11.5 MB of itself for every batch, 5 of a shuffled epoch's
/// 6.6 seconds. A column whose pages hold at most kCacheColumnBytes is instead decoded once and each
/// take picks its rows from that copy.
///
/// Bounded: at most NANOLANCE_TAKE_CACHE_MB of decoded columns (default 256; 0 turns the cache off,
/// for a device that would rather decode again than hold them). When a new copy would not fit, the
/// copies unused for 10 s are dropped; if none is that idle, the new copy is not kept. Keyed
/// by file path, size and modification time and the field -- Lance never rewrites a data file in place.
constexpr std::uint64_t kCacheColumnBytes = std::uint64_t{64} << 20U;

/// A take of at least one row in this many fills the cache with a column's whole copy on its first take: a dense take
/// (a hub node's 30k edges of a million) reads and decodes most of the column's pages anyway, so the copy costs little
/// more and the repeated take is served from it. A sparser take reads only the chunks holding its rows, as before
/// (an indexed IN of 500 values reads 2.6k rows of a million: decoding the column whole would cost more than that).
constexpr std::uint64_t kDenseTakeDivisor = 64;
/// Up to this size a column's copy is kept on its first take whatever the take's density, as before the cache grew to
/// kCacheColumnBytes: a repeated sparse take (an indexed `id < 1000` of 500k rows, all columns) is then served from the
/// copy. The density rule above applies only to the larger columns the bigger cache added.
constexpr std::uint64_t kAnyTakeCacheColumnBytes = std::uint64_t{16} << 20U;

std::uint64_t take_cache_budget() {
    static const std::uint64_t budget = [] {
        const char* env = std::getenv("NANOLANCE_TAKE_CACHE_MB");
        if (env == nullptr || *env == '\0') {
            return std::uint64_t{256} << 20U;
        }
        return static_cast<std::uint64_t>(std::strtoull(env, nullptr, 10)) << 20U;
    }();
    return budget;
}

std::uint64_t decoded_bytes(const ColumnValues& v) {
    std::uint64_t bytes = v.fixed.size() + v.variable.offsets.size() + v.variable.data.size() + v.validity.size() +
                          v.item_validity.size();
    for (const auto& layer : v.layers) {
        bytes += layer.offsets.size() * sizeof(std::int64_t) + layer.validity.size();
    }
    return bytes;
}

/// When a take decodes a column whole for the cache: never (its rows are read from the chunks that
/// hold them, which costs about what picking them from a copy does), on its second take, or on its
/// first.
enum class CacheFill { Never, SecondTake, FirstTake };

/// A column this small is decoded whole on its first take whatever the rows: that costs little more
/// than finding them.
constexpr std::uint64_t kSmallColumnBytes = std::uint64_t{1} << 20U;

/// The cached copy of a column, or -- as `fill` says, when the column is worth caching -- one
/// decoded now. Null (and no error) when there is none to use: the caller reads just the rows it needs.
///
/// A list column is decoded whole on its second take, not its first: a one-off take (an indexed
/// query's rows) reads only the chunks holding its rows, a repeated one (a training epoch) gets the
/// copy from then on. A copy that would overflow the budget is admitted only by dropping copies unused for a
/// while; otherwise it is not kept -- clearing the cache for it made a working set over the budget
/// decode every column whole on every take.
std::shared_ptr<const ColumnValues> cached_whole_column(const EncodingsIo& io, const pb::Field& field,
                                                       const pb::ColumnMetadata& column, std::string& error,
                                                       CacheFill fill) {
    using Clock = std::chrono::steady_clock;
    struct Entry {
        std::uint64_t size = 0;
        std::int64_t mtime = 0;
        std::shared_ptr<const ColumnValues> values;  // null: taken once, not decoded
        std::uint64_t bytes = 0;
        Clock::time_point used{};
        bool rejected = false;  // decoded once and not admitted: not decoded whole again
    };
    static std::mutex mutex;
    static std::unordered_map<std::string, Entry> cache;
    static std::uint64_t held = 0;
    constexpr auto kIdle = std::chrono::seconds(10);
    std::uint64_t size = 0;
    std::int64_t mtime = 0;
    if (!io.identity(size, mtime)) {
        return nullptr;
    }
    const auto key = io.name() + '#' + std::to_string(field.id);
    {
        const std::lock_guard<std::mutex> lock(mutex);
        const auto it = cache.find(key);
        const bool current = it != cache.end() && it->second.size == size && it->second.mtime == mtime;
        if (current && it->second.values != nullptr) {
            work_stats::add(work_stats::counters().take_cache_hits, 1U);
            it->second.used = Clock::now();
            return it->second.values;
        }
        if (current && it->second.rejected) {
            if (Clock::now() - it->second.used <= kIdle || held > 0U) {
                return nullptr;
            }
        }
        if (fill == CacheFill::Never) {
            return nullptr;
        }
        if (!current && fill == CacheFill::SecondTake) {
            if (it != cache.end()) {
                held -= it->second.bytes;
            }
            cache[key] = Entry{size, mtime, nullptr, 0, Clock::now()};  // taken once
            return nullptr;
        }
    }
    auto whole = std::make_shared<ColumnValues>();
    if (!decode_lance_physical_column(io, field, column, *whole, error)) {
        return nullptr;
    }
    const auto bytes = decoded_bytes(*whole);
    const std::lock_guard<std::mutex> lock(mutex);
    if (bytes <= take_cache_budget()) {
        if (held + bytes > take_cache_budget()) {
            const auto now = Clock::now();
            for (auto it = cache.begin(); it != cache.end();) {
                if (it->second.values != nullptr && now - it->second.used > kIdle) {
                    held -= it->second.bytes;
                    it = cache.erase(it);
                } else {
                    ++it;
                }
            }
        }
        auto& entry = cache[key];
        held -= entry.bytes;
        if (held + bytes <= take_cache_budget()) {
            entry = Entry{size, mtime, whole, bytes, Clock::now()};
            held += bytes;
        } else {
            entry = Entry{size, mtime, nullptr, 0, Clock::now(), true};
        }
    } else {
        cache[key] = Entry{size, mtime, nullptr, 0, Clock::now(), true};
    }
    return whole;
}

/// Rows of flat MiniBlock pages, decoding only the chunks that hold them (as a range read does for
/// its rows). False with no error when a touched page is not one.
bool take_flat_miniblock_chunks(const EncodingsIo& io, const pb::Field& field,
                                const pb::ColumnMetadata& column, const std::vector<std::uint64_t>& rows,
                                const std::vector<std::pair<std::size_t, std::pair<std::size_t, std::size_t>>>& touched,
                                const std::vector<std::uint64_t>& page_first, std::size_t value_bytes,
                                ColumnValues& out, bool& done, std::string& error);

/// Where a MiniBlock list page's chunks sit in its payload, how many values each holds, and how many
/// rows finish before each -- from the page's metadata words and its repetition index. Read once per
/// page and kept: a shuffled epoch comes back to the same page for every batch.
struct MiniBlockPageIndex {
    std::size_t word_bytes = 2;
    std::vector<std::uint64_t> byte_start;   // chunks + 1
    std::vector<std::uint64_t> items;        // chunks
    std::vector<std::uint64_t> rows_before;  // chunks + 1; the last is the page's row count
};

/// Pages with fewer chunks are decoded whole: a window would save little.
constexpr std::size_t kMinWindowChunks = 8;

std::shared_ptr<const MiniBlockPageIndex> miniblock_page_index(const EncodingsIo& io,
                                                               const pb::ColumnPage& page,
                                                               const page_layout::MiniBlock& mb, std::string& error) {
    static std::mutex mutex;
    static std::unordered_map<std::string, std::shared_ptr<const MiniBlockPageIndex>> cache;
    const std::size_t word = mb.has_large_chunk ? 4U : 2U;
    const std::size_t rep_at = mb.dictionary != nullptr ? 3U : 2U;
    // A list page needs its repetition index to say where rows end; a flat page's rows are its
    // values, which the metadata words count.
    const bool flat = !mb.has_repetition;
    if (page.buffer_sizes.size() != page.buffer_offsets.size() || page.buffer_sizes.size() < 2U ||
        page.buffer_sizes[0] % word != 0U) {
        return nullptr;
    }
    const auto chunks = static_cast<std::size_t>(page.buffer_sizes[0] / word);
    const auto stride = static_cast<std::uint64_t>(mb.repetition_index_depth) + 1U;
    if (flat ? chunks < 2U
             : mb.repetition_index_depth == 0U || page.buffer_offsets.size() <= rep_at || chunks < kMinWindowChunks ||
                   page.buffer_sizes[rep_at] != chunks * stride * 8U) {
        return nullptr;
    }
    std::uint64_t size = 0;
    std::int64_t mtime = 0;
    if (!io.identity(size, mtime)) {
        return nullptr;
    }
    const auto key = io.name() + '#' + std::to_string(size) + '#' + std::to_string(mtime) + '#' + std::to_string(page.buffer_offsets[0]);
    {
        const std::lock_guard<std::mutex> lock(mutex);
        const auto it = cache.find(key);
        if (it != cache.end()) {
            return it->second;
        }
    }
    std::vector<std::uint8_t> control;
    std::vector<std::uint8_t> rep_index;
    auto index = std::make_shared<MiniBlockPageIndex>();
    if (!io.read(page.buffer_offsets[0], page.buffer_sizes[0], control, error) ||
        (!flat &&
         !io.read(page.buffer_offsets[rep_at], page.buffer_sizes[rep_at], rep_index, error))) {
        return nullptr;
    }
    std::string why;  // metadata that does not add up: no index, the page is decoded whole
    if (!miniblock::decode_chunk_items(control, mb.has_large_chunk, flat ? page.length : mb.num_items, index->items,
                                   why)) {
        return nullptr;
    }
    index->word_bytes = word;
    index->byte_start.assign(chunks + 1U, 0U);
    index->rows_before.assign(chunks + 1U, 0U);
    for (std::size_t c = 0; c < chunks; ++c) {
        std::uint32_t w = 0;
        std::memcpy(&w, control.data() + c * word, word);
        index->byte_start[c + 1U] = index->byte_start[c] + miniblock::decode_control_word(w).chunk_bytes;
        std::uint64_t finished = index->items[c];
        if (!flat) {
            std::memcpy(&finished, rep_index.data() + c * stride * 8U, 8U);
        }
        if (finished > page.length - index->rows_before[c]) {
            return nullptr;  // more rows than the page holds
        }
        index->rows_before[c + 1U] = index->rows_before[c] + finished;
    }
    // Only an index that agrees with the page is used; anything else decodes the page whole.
    if (index->byte_start.back() != page.buffer_sizes[1] || index->rows_before.back() != page.length) {
        return nullptr;
    }
    const std::lock_guard<std::mutex> lock(mutex);
    if (cache.size() >= 4096U) {
        cache.clear();
    }
    cache.emplace(key, index);
    return index;
}

/// Where each row of a FullZip list page starts in its data buffer, and where the last ends: the
/// page's repetition index (buffer 1, one entry per row and one more, 1 to 8 bytes each). Read once
/// per page and kept, as miniblock_page_index is. Null when the page has none that adds up.
std::shared_ptr<const std::vector<std::uint64_t>> full_zip_row_starts(const EncodingsIo& io,
                                                                     const pb::ColumnPage& page,
                                                                     std::string& error) {
    static std::mutex mutex;
    static std::unordered_map<std::string, std::shared_ptr<const std::vector<std::uint64_t>>> cache;
    if (page.buffer_offsets.size() < 2U || page.buffer_sizes.size() != page.buffer_offsets.size()) {
        return nullptr;
    }
    const auto entries = page.length + 1U;
    const auto index_size = page.buffer_sizes[1];
    const auto width = index_size / entries;
    if (index_size == 0U || index_size % entries != 0U || (width != 1U && width != 2U && width != 4U && width != 8U)) {
        return nullptr;
    }
    std::uint64_t size = 0;
    std::int64_t mtime = 0;
    if (!io.identity(size, mtime)) {
        return nullptr;
    }
    const auto key = io.name() + '#' + std::to_string(size) + '#' + std::to_string(mtime) +
                     '#' + std::to_string(page.buffer_offsets[1]);
    {
        const std::lock_guard<std::mutex> lock(mutex);
        const auto it = cache.find(key);
        if (it != cache.end()) {
            return it->second;
        }
    }
    std::vector<std::uint8_t> raw;
    if (!io.read(page.buffer_offsets[1], index_size, raw, error)) {
        return nullptr;
    }
    auto starts = std::make_shared<std::vector<std::uint64_t>>(static_cast<std::size_t>(entries));
    for (std::uint64_t k = 0; k < entries; ++k) {
        std::uint64_t v = 0;
        std::memcpy(&v, raw.data() + k * width, static_cast<std::size_t>(width));  // little-endian
        if (k != 0U && v < (*starts)[k - 1U]) {
            return nullptr;  // not increasing: the page is decoded whole, which checks it properly
        }
        (*starts)[k] = v;
    }
    if (starts->front() != 0U || starts->back() != page.buffer_sizes[0]) {
        return nullptr;
    }
    const std::lock_guard<std::mutex> lock(mutex);
    if (cache.size() >= 4096U) {
        cache.clear();
    }
    cache.emplace(key, starts);
    return starts;
}

/// Is this a FullZip page holding lists (repetition levels in its control words)?
bool full_zip_list_page(const page_layout::PageLayout& layout) {
    return layout.kind == page_layout::LayoutKind::kFullZip && layout.full_zip.bits_rep != 0U;
}

/// For take() on a list column: each touched page, whole -- or, for a MiniBlock page with a
/// repetition index and many chunks (pylance writes a column of audio clips as one 150 MB page),
/// just the runs of chunks holding the requested rows. The i-th output page comes from page
/// `page_of[i]`, and its first decoded row is that page's row `first_row[i]`.
bool take_windows(const EncodingsIo& io, const pb::ColumnMetadata& column,
                  const std::vector<std::uint64_t>& rows,
                  const std::vector<std::pair<std::size_t, std::pair<std::size_t, std::size_t>>>& touched,
                  const std::vector<std::uint64_t>& page_first, pb::ColumnMetadata& subset,
                  std::vector<NestedPageWindow>& windows, std::vector<std::uint64_t>& first_row,
                  std::vector<std::size_t>& page_of, std::string& error) {
    subset.pages.clear();
    windows.clear();
    first_row.clear();
    page_of.clear();
    for (const auto& [p, span] : touched) {
        const auto& page = column.pages[p];
        page_layout::PageLayout layout;
        std::string why;
        std::shared_ptr<const MiniBlockPageIndex> index;
        const bool laid_out = page_layout::decode_page_layout(page.encoding, layout, why);
        if (laid_out && layout.kind == page_layout::LayoutKind::kMiniBlock) {
            index = miniblock_page_index(io, page, layout.mini_block, error);
            if (index == nullptr && !error.empty()) {
                return false;
            }
        }
        // A FullZip list page (long strings in lists: MS MARCO's passages) keeps where each row
        // starts, so a run of requested rows is one read of just their bytes.
        std::shared_ptr<const std::vector<std::uint64_t>> starts;
        if (laid_out && full_zip_list_page(layout)) {
            starts = full_zip_row_starts(io, page, error);
            if (starts == nullptr && !error.empty()) {
                return false;
            }
        }
        if (starts != nullptr) {
            for (auto i = span.first; i < span.second;) {
                const auto a = rows[i] - page_first[p];
                auto b = a + 1U;
                for (++i; i < span.second && rows[i] - page_first[p] == b; ++i) {
                    ++b;
                }
                pb::ColumnPage part = page;
                part.buffer_offsets[0] += (*starts)[a];
                part.buffer_sizes[0] = (*starts)[b] - (*starts)[a];
                part.length = b - a;
                NestedPageWindow window;
                window.active = true;
                window.rows = b - a;
                subset.pages.push_back(std::move(part));
                windows.push_back(std::move(window));
                first_row.push_back(a);
                work_stats::add(work_stats::counters().page_windows, 1U);
                page_of.push_back(p);
            }
            continue;
        }
        if (index == nullptr) {
            subset.pages.push_back(page);
            windows.emplace_back();
            first_row.push_back(0);
            page_of.push_back(p);
            continue;
        }
        // Row r ends in the first chunk c with rows_before[c + 1] > r, and starts in the chunk where
        // row r - 1 ends (or the next one). Rows whose chunk runs meet or touch share one window.
        const auto& before = index->rows_before;
        const auto end_chunk = [&](std::uint64_t r) {
            return static_cast<std::size_t>(std::upper_bound(before.begin() + 1, before.end(), r) - before.begin() - 1);
        };
        for (auto i = span.first; i < span.second;) {
            const auto r = rows[i] - page_first[p];
            const std::size_t first = r == 0U ? 0U : end_chunk(r - 1U);
            std::size_t last = end_chunk(r);
            ++i;
            while (i < span.second) {
                const auto next = rows[i] - page_first[p];
                if ((next == 0U ? 0U : end_chunk(next - 1U)) > last + 1U) {
                    break;
                }
                last = std::max(last, end_chunk(next));
                ++i;
            }
            pb::ColumnPage part = page;
            part.buffer_offsets[0] += first * index->word_bytes;
            part.buffer_sizes[0] = (last - first + 1U) * index->word_bytes;
            part.buffer_offsets[1] += index->byte_start[first];
            part.buffer_sizes[1] = index->byte_start[last + 1U] - index->byte_start[first];
            part.length = before[last + 1U] - before[first];  // about the rows it decodes
            NestedPageWindow window;
            window.active = true;
            window.chunk_items.assign(index->items.begin() + static_cast<std::ptrdiff_t>(first),
                                      index->items.begin() + static_cast<std::ptrdiff_t>(last + 1U));
            subset.pages.push_back(std::move(part));
            windows.push_back(std::move(window));
            first_row.push_back(before[first]);
            work_stats::add(work_stats::counters().page_windows, 1U);
            page_of.push_back(p);
        }
    }
    return true;
}

/// A list column's very large pages (pylance's one-page audio column) are decoded as windows of
/// about scan_window_bytes() of chunks rather than whole, so the levels, offsets and scratch buffers
/// of one window are what is ever held besides the output -- a 156 MB page was held three to four
/// times over, ~900 MB, and faulted in at a cost of 1.7 s against Rust's 0.5 s. A row range (a
/// morsel of a parallel read) is cut the same way. NANOLANCE_LIST_WINDOW_KB sets the window
/// (default 4096; whole pages over four windows are split).
std::uint64_t scan_window_bytes() {
    static const std::uint64_t bytes = [] {
        const char* env = std::getenv("NANOLANCE_LIST_WINDOW_KB");
        const auto kb = env == nullptr || *env == '\0' ? 4096ULL : std::strtoull(env, nullptr, 10);
        return std::max<std::uint64_t>(1U, kb) << 10U;
    }();
    return bytes;
}

/// Windows over one MiniBlock list page's rows [r0, r1): runs of about scan_window_bytes() of chunks,
/// window k keeping the rows that END in its chunks. Each window starts at the chunk where its first
/// row starts, so the part of a row begun in the previous window is decoded again there.
void append_page_windows(const MiniBlockPageIndex& index, const pb::ColumnPage& page, std::uint64_t r0,
                         std::uint64_t r1, pb::ColumnMetadata& subset, std::vector<NestedPageWindow>& windows,
                         std::vector<std::pair<std::uint64_t, std::uint64_t>>& keep_rows) {
    const auto& before = index.rows_before;
    const auto chunks = index.items.size();
    const auto end_chunk = [&](std::uint64_t r) {
        return static_cast<std::size_t>(std::upper_bound(before.begin() + 1, before.end(), r) - before.begin() - 1);
    };
    for (std::size_t cut = end_chunk(r0); cut < chunks;) {
        const auto a = std::max(before[cut], r0);
        if (a >= r1) {
            break;
        }
        std::size_t next = cut + 1U;
        while (next < chunks && before[next] < r1 &&
               (before[next] <= a || index.byte_start[next] - index.byte_start[cut] < scan_window_bytes())) {
            ++next;
        }
        const auto b = std::min(before[next], r1);
        const std::size_t first = a == 0U ? 0U : end_chunk(a - 1U);
        pb::ColumnPage part = page;
        part.buffer_offsets[0] += first * index.word_bytes;
        part.buffer_sizes[0] = (next - first) * index.word_bytes;
        part.buffer_offsets[1] += index.byte_start[first];
        part.buffer_sizes[1] = index.byte_start[next] - index.byte_start[first];
        part.length = before[next] - before[first];  // about the rows it decodes (sizes reservations)
        NestedPageWindow window;
        window.active = true;
        window.chunk_items.assign(index.items.begin() + static_cast<std::ptrdiff_t>(first),
                                  index.items.begin() + static_cast<std::ptrdiff_t>(next));
        subset.pages.push_back(std::move(part));
        windows.push_back(std::move(window));
        keep_rows.emplace_back(a - before[first], b - before[first]);
        work_stats::add(work_stats::counters().page_windows, 1U);
        cut = next;
    }
}

/// Rows [begin, end) of a list column. A page the range covers only in part, or one too large to
/// hold whole (see scan_window_bytes), is read as windows of its chunks when it carries a
/// repetition index; other pages are decoded whole and trimmed.
bool decode_nested_rows(const EncodingsIo& io, const pb::Field& field, const pb::ColumnMetadata& column,
                        std::uint64_t begin, std::uint64_t end, ColumnValues& out, std::string& error) {
    pb::ColumnMetadata subset;
    std::vector<NestedPageWindow> windows;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> keep_rows;  // per subset page: decoded rows to keep
    bool trimmed = false;
    std::uint64_t page_begin = 0;
    for (const auto& page : column.pages) {
        const auto page_end = page_begin + page.length;
        if (page_end <= begin || page_begin >= end) {
            page_begin = page_end;
            trimmed = true;
            continue;
        }
        const auto r0 = std::max(begin, page_begin) - page_begin;
        const auto r1 = std::min(end, page_end) - page_begin;
        const bool partial = r0 != 0U || r1 != page.length;
        std::shared_ptr<const MiniBlockPageIndex> index;
        std::shared_ptr<const std::vector<std::uint64_t>> starts;
        page_layout::PageLayout layout;
        std::string why;
        if (page.buffer_sizes.size() >= 2U && page_layout::decode_page_layout(page.encoding, layout, why)) {
            if (layout.kind == page_layout::LayoutKind::kMiniBlock &&
                (partial || page.buffer_sizes[1] > 4U * scan_window_bytes())) {
                index = miniblock_page_index(io, page, layout.mini_block, error);
            } else if (full_zip_list_page(layout) && (partial || page.buffer_sizes[0] > 4U * scan_window_bytes())) {
                starts = full_zip_row_starts(io, page, error);
            }
            if (index == nullptr && starts == nullptr && !error.empty()) {
                return false;
            }
        }
        if (starts != nullptr) {
            // A FullZip list page: windows of whole rows, about scan_window_bytes() each.
            for (auto a = r0; a < r1;) {
                auto b = a + 1U;
                while (b < r1 && (*starts)[b] - (*starts)[a] < scan_window_bytes()) {
                    ++b;
                }
                pb::ColumnPage part = page;
                part.buffer_offsets[0] += (*starts)[a];
                part.buffer_sizes[0] = (*starts)[b] - (*starts)[a];
                part.length = b - a;
                NestedPageWindow window;
                window.active = true;
                window.rows = b - a;
                subset.pages.push_back(std::move(part));
                windows.push_back(std::move(window));
                keep_rows.emplace_back(0, b - a);
                work_stats::add(work_stats::counters().page_windows, 1U);
                a = b;
            }
            trimmed = true;
        } else if (index != nullptr) {
            append_page_windows(*index, page, r0, r1, subset, windows, keep_rows);
            trimmed = true;
        } else {
            subset.pages.push_back(page);
            windows.emplace_back();
            keep_rows.emplace_back(r0, r1);
            trimmed = trimmed || partial;
        }
        page_begin = page_end;
    }
    if (!trimmed) {
        return decode_nested_column(io, field, column, out, error);
    }
    if (subset.pages.empty()) {  // no rows: the column's shape only
        subset.pages.push_back(column.pages.front());
        windows.emplace_back();
        keep_rows.emplace_back(0, 0);
    }
    if (!decode_nested_column(io, field, subset, out, error, &windows)) {
        return false;
    }
    std::vector<std::uint8_t> keep;
    for (std::size_t w = 0; w < windows.size(); ++w) {
        const auto n = windows[w].active ? windows[w].rows : subset.pages[w].length;
        const auto [from, to] = keep_rows[w];
        if (to > n || from > to) {
            error = "column '" + field.name + "': a page window decoded fewer rows than its index promised";
            return false;
        }
        const auto base = keep.size();
        keep.resize(base + static_cast<std::size_t>(n), 0U);
        std::fill(keep.begin() + static_cast<std::ptrdiff_t>(base + from),
                  keep.begin() + static_cast<std::ptrdiff_t>(base + to), std::uint8_t{1});
    }
    const std::size_t value_bytes =
        lance_field_is_variable_width(field.logical_type) ? 0U : lance_logical_type_value_bytes(field.logical_type);
    return compact_column_values(out, keep, keep.size(), value_bytes, error);
}

}  // namespace

namespace {

bool decode_flat_column(const EncodingsIo& io, const pb::Field& on_disk_field,
                        const pb::ColumnMetadata& column_metadata, ColumnValues& out, std::string& error);
bool has_dictionary_page(const pb::Field& on_disk_field, const pb::ColumnMetadata& column_metadata);
bool decode_flat_column_selected(const EncodingsIo& io, const pb::Field& on_disk_field,
                                 const pb::ColumnMetadata& column_metadata, const std::vector<std::uint8_t>& keep,
                                 std::size_t value_bytes, ColumnValues& out, std::string& error);

bool take_flat_miniblock_chunks(const EncodingsIo& io, const pb::Field& field,
                                const pb::ColumnMetadata& column, const std::vector<std::uint64_t>& rows,
                                const std::vector<std::pair<std::size_t, std::pair<std::size_t, std::size_t>>>& touched,
                                const std::vector<std::uint64_t>& page_first, std::size_t value_bytes,
                                ColumnValues& out, bool& done, std::string& error) {
    done = false;
    pb::ColumnMetadata subset = column;
    subset.pages.clear();
    std::vector<std::uint8_t> keep;
    for (const auto& [p, span] : touched) {
        const auto& page = column.pages[p];
        page_layout::PageLayout layout;
        std::string why;
        if (!page_layout::decode_page_layout(page.encoding, layout, why) ||
            layout.kind != page_layout::LayoutKind::kMiniBlock || layout.mini_block.has_repetition) {
            return true;
        }
        const auto index = miniblock_page_index(io, page, layout.mini_block, error);
        if (index == nullptr) {
            return error.empty();
        }
        const auto& before = index->rows_before;
        const auto chunk_of = [&](std::uint64_t r) {
            return static_cast<std::size_t>(std::upper_bound(before.begin(), before.end(), r) - before.begin() - 1);
        };
        // Runs of rows whose chunks meet or touch are one part of the page.
        for (auto i = span.first; i < span.second;) {
            const auto c0 = chunk_of(rows[i] - page_first[p]);
            auto c1 = c0;
            auto j = i + 1;
            while (j < span.second && chunk_of(rows[j] - page_first[p]) <= c1 + 1U) {
                c1 = chunk_of(rows[j] - page_first[p]);
                ++j;
            }
            pb::ColumnPage part = page;
            part.buffer_offsets[0] += c0 * index->word_bytes;
            part.buffer_sizes[0] = (c1 + 1U - c0) * index->word_bytes;
            part.buffer_offsets[1] += index->byte_start[c0];
            part.buffer_sizes[1] = index->byte_start[c1 + 1U] - index->byte_start[c0];
            part.length = before[c1 + 1U] - before[c0];
            const auto base = keep.size();
            keep.resize(base + static_cast<std::size_t>(part.length), 0U);
            for (auto k = i; k < j; ++k) {
                keep[base + static_cast<std::size_t>(rows[k] - page_first[p] - before[c0])] = 1U;
            }
            subset.pages.push_back(std::move(part));
            work_stats::add(work_stats::counters().page_windows, 1U);
            i = j;
        }
    }
    if (!decode_flat_column_selected(io, field, subset, keep, value_bytes, out, error)) {
        return false;
    }
    done = true;
    return true;
}

/// An Arrow dictionary column ("dict:<value>:<index>:<ordered>") decodes as its values: the field
/// with the value type, for every decoder below.
const pb::Field& dictionary_value_field(const pb::Field& field, pb::Field& scratch) {
    if (field.logical_type.rfind("dict:", 0) != 0) {
        return field;
    }
    const auto last = field.logical_type.rfind(':');
    const auto index_at = last == std::string::npos || last < 6U ? std::string::npos : field.logical_type.rfind(':', last - 1U);
    if (index_at == std::string::npos || index_at < 5U) {
        return field;
    }
    scratch = field;
    scratch.logical_type = field.logical_type.substr(5U, index_at - 5U);
    return scratch;
}


}  // namespace

bool lance_column_dictionary_entries(const EncodingsIo& io, const pb::Field& on_disk_field_in,
                                     const pb::ColumnMetadata& column_metadata, std::vector<std::string>& out,
                                     std::string& error) {
    pb::Field value_field_scratch;
    const pb::Field& on_disk_field = dictionary_value_field(on_disk_field_in, value_field_scratch);
    out.clear();
    std::unordered_set<std::string> seen;
    std::vector<std::uint8_t> stored;
    for (const auto& page : column_metadata.pages) {
        pb::ColumnMetadata one_page;
        one_page.pages.push_back(page);
        ColumnEncodingPlan plan;
        if (!classify_from_descriptor(one_page, plan) ||
            (plan.kind != ColumnEncodingKind::kDict && plan.kind != ColumnEncodingKind::kDictRle) ||
            page.buffer_offsets.size() < 3U || page.buffer_sizes.size() < 3U) {
            continue;
        }
        DictionaryBlock dict;
        if (!io.read(page.buffer_offsets[2], page.buffer_sizes[2], stored, error) ||
            !decode_dictionary_block(plan, on_disk_field.logical_type, stored, dict, error)) {
            return false;
        }
        for (std::size_t i = 0; i < dict.count; ++i) {
            std::string entry(reinterpret_cast<const char*>(dict.entry(i)), dict.entry_size(i));
            if (seen.insert(entry).second) {
                out.push_back(std::move(entry));
            }
        }
    }
    return true;
}


static bool decode_lance_physical_column_rows_impl(const EncodingsIo& io, const pb::Field& on_disk_field_in,
                                       const pb::ColumnMetadata& column_metadata,
                                       const std::vector<std::uint64_t>& rows, std::size_t value_bytes,
                                       ColumnValues& out, std::string& error) {
    pb::Field value_field_scratch;
    const pb::Field& on_disk_field = dictionary_value_field(on_disk_field_in, value_field_scratch);
    if (v20::is_v20_column(column_metadata)) {
        return v20::decode_column_rows(io, on_disk_field, column_metadata, nullptr, rows, value_bytes,
                                       out, error);
    }
    error.clear();
    out = ColumnValues{};
    for (std::size_t i = 1; i < rows.size(); ++i) {
        if (rows[i] <= rows[i - 1U]) {
            error = "rows to take must be strictly ascending";
            return false;
        }
    }
    // Which pages hold a requested row, and where each page starts.
    std::vector<std::uint64_t> page_first(column_metadata.pages.size() + 1U, 0U);
    for (std::size_t p = 0; p < column_metadata.pages.size(); ++p) {
        page_first[p + 1U] = page_first[p] + column_metadata.pages[p].length;
    }
    if (!rows.empty() && rows.back() >= page_first.back()) {
        error = "row " + std::to_string(rows.back()) + " is past the column's " + std::to_string(page_first.back()) +
                " rows";
        return false;
    }
    std::vector<std::pair<std::size_t, std::pair<std::size_t, std::size_t>>> touched;  // page, [begin, end) of rows
    for (std::size_t i = 0; i < rows.size();) {
        const auto p = static_cast<std::size_t>(
            std::upper_bound(page_first.begin(), page_first.end(), rows[i]) - page_first.begin() - 1);
        std::size_t j = i;
        while (j < rows.size() && rows[j] < page_first[p + 1U]) {
            ++j;
        }
        touched.push_back({p, {i, j}});
        i = j;
    }

    // Every touched page row-addressable: read just the rows.
    bool addressable = !touched.empty() && !column_is_nested(column_metadata);
    std::vector<FullZipPageParams> params(touched.size());
    for (std::size_t t = 0; t < touched.size() && addressable; ++t) {
        page_layout::PageLayout layout;
        addressable = full_zip_row_addressable(column_metadata.pages[touched[t].first], layout, params[t]);
    }
    // One kind across the pages taken from, and a fixed width that is the type's.
    for (std::size_t t = 1; t < touched.size() && addressable; ++t) {
        addressable = (params[t].length_bytes == 0U) == (params[0].length_bytes == 0U) &&
                      params[t].value_bytes == params[0].value_bytes && params[t].items == params[0].items;
    }
    if (addressable && params[0].length_bytes == 0U) {
        addressable = lance_logical_type_value_bytes(on_disk_field.logical_type) ==
                      params[0].value_bytes - params[0].item_validity_bytes;
    }
    if (addressable) {
        if (params[0].length_bytes == 0U) {
            out.kind = ColumnValues::Kind::FixedWidth;
            out.items_per_row = params[0].items;
            reserve_more(out.fixed, rows.size() * (params[0].value_bytes - params[0].item_validity_bytes));
        } else {
            out.kind = ColumnValues::Kind::VariableWidth;
            out.variable.large = lance_logical_type_has_large_offsets(on_disk_field.logical_type);
            append_list_offset(out.variable.offsets, 0, out.variable.large);
        }
        std::uint64_t out_row = 0;
        for (std::size_t t = 0; t < touched.size(); ++t) {
            const auto& [p, span] = touched[t];
            if (!take_full_zip_rows(io, on_disk_field.name, column_metadata.pages[p], params[t], rows,
                                    span.first, span.second, page_first[p], out, out_row, error)) {
                return false;
            }
        }
        if (out.null_count == 0U) {
            out.validity.clear();
        } else {
            out.validity.resize(static_cast<std::size_t>((out_row + 7U) / 8U), 0U);
        }
        return true;
    }

    // A small column: from the decoded copy (see cached_whole_column) -- unless every page it would
    // take from is a FullZip list page, whose rows take_windows reads on their own. Copying the
    // decoded column out of the cache cost more than that: long strings decode to several times
    // what they take on disk.
    const bool full_zip_lists =
        !touched.empty() && std::all_of(touched.begin(), touched.end(), [&](const auto& t) {
            page_layout::PageLayout layout;
            std::string why;
            return page_layout::decode_page_layout(column_metadata.pages[t.first].encoding, layout, why) &&
                   full_zip_list_page(layout);
        });
    std::uint64_t encoded = 0;
    for (const auto& page : column_metadata.pages) {
        for (const auto size : page.buffer_sizes) {
            encoded += size;
        }
    }
    // Rows that touch few of a flat page's chunks are read from those chunks; the cache would decode
    // the column whole on a second take.
    // (A list page's chunks are found the same way, through its repetition index.)
    const bool nested = column_is_nested(column_metadata);
    std::size_t chunks_touched = 0;
    std::size_t chunks_total = 0;
    // fixed_size_list<fixed_size_list> (W1a): the per-chunk take reads only one validity level, so these read
    // the whole column and pick the rows out of it (the chunk path is not taught the outer level yet).
    const bool nested_fsl = on_disk_field.logical_type.rfind("fixed_size_list:fixed_size_list:", 0) == 0;
    bool chunked = !rows.empty() && !nested_fsl;
    for (std::size_t t = 0; t < touched.size() && chunked; ++t) {
        const auto& page = column_metadata.pages[touched[t].first];
        page_layout::PageLayout layout;
        std::string why;
        chunked = page_layout::decode_page_layout(page.encoding, layout, why) &&
                  layout.kind == page_layout::LayoutKind::kMiniBlock &&
                  layout.mini_block.has_repetition == nested;
        if (chunked) {
            const auto index = miniblock_page_index(io, page, layout.mini_block, error);
            if (index == nullptr) {
                if (!error.empty()) {
                    return false;
                }
                chunked = false;
                break;
            }
            chunks_total += index->items.size();
            std::size_t last = SIZE_MAX;
            for (auto i = touched[t].second.first; i < touched[t].second.second; ++i) {
                const auto r = rows[i] - page_first[touched[t].first];
                const auto c = static_cast<std::size_t>(
                    std::upper_bound(index->rows_before.begin(), index->rows_before.end(), r) -
                    index->rows_before.begin() - 1);
                chunks_touched += c != last ? 1U : 0U;
                last = c;
            }
        }
    }
    chunked = chunked && chunks_touched * 4U <= chunks_total;
    // A handful of chunks is read on its own even from a column small on disk: a dictionary-encoded
    // one decodes to many times that (1M short strings from well under 1 MB took 15 ms to find one
    // row). More chunks than this cost more read one by one than picked from the cached copy.
    constexpr std::size_t kFewChunks = 16;
    const bool few_chunks = chunked && chunks_touched <= kFewChunks;
    // A few chunks are read even when the column is cached: picking rows out of the copy walks all
    // of its rows (a list column's layers among them).
    if (!rows.empty() && !full_zip_lists && !few_chunks && take_cache_budget() != 0U && encoded <= kCacheColumnBytes) {
        // A dictionary column is small on disk but expands many times over when decoded whole: its first
        // take (an indexed query's few rows) reads only their chunks, and its second fills the copy.
        const bool small_dictionary =
            encoded <= kSmallColumnBytes && !nested && has_dictionary_page(on_disk_field, column_metadata);
        const auto whole = cached_whole_column(io, on_disk_field, column_metadata, error,
                                               small_dictionary              ? CacheFill::SecondTake
                                               : encoded <= kSmallColumnBytes ? CacheFill::FirstTake
                                               : chunked                    ? CacheFill::Never
                                               : nested                     ? CacheFill::SecondTake
                                               : encoded <= kAnyTakeCacheColumnBytes ||
                                                         rows.size() * kDenseTakeDivisor >= page_first.back()
                                                                            ? CacheFill::FirstTake
                                                                            : CacheFill::Never);
        if (whole == nullptr && !error.empty()) {
            return false;
        }
        if (whole != nullptr) {
            // Just the rows asked for, out of the cached copy -- not the copy itself.
            std::vector<std::uint8_t> keep(static_cast<std::size_t>(page_first.back()), 0U);
            for (const auto r : rows) {
                keep[static_cast<std::size_t>(r)] = 1U;
            }
            return gather_column_values(*whole, keep, page_first.back(), value_bytes, out, error);
        }
    }

    if (chunked && !nested) {
        bool done = false;
        if (!take_flat_miniblock_chunks(io, on_disk_field, column_metadata, rows, touched, page_first,
                                        value_bytes, out, done, error)) {
            return false;
        }
        if (done) {
            return true;
        }
    }

    // A list column: the touched pages, or of a large page just the chunks holding the rows.
    if (!rows.empty() && column_is_nested(column_metadata)) {
        pb::ColumnMetadata subset;
        std::vector<NestedPageWindow> windows;
        std::vector<std::uint64_t> first_row;
        std::vector<std::size_t> page_of;
        if (!take_windows(io, column_metadata, rows, touched, page_first, subset, windows, first_row,
                          page_of, error)) {
            return false;
        }
        const bool any_window =
            std::any_of(windows.begin(), windows.end(), [](const NestedPageWindow& w) { return w.active; });
        if (any_window) {
            if (!decode_nested_column(io, on_disk_field, subset, out, error, &windows)) {
                return false;
            }
            // Keep each requested row: windows come in row order, as do the requests. A window's
            // leading fragment and trailing part-row are never asked for, so stay unkept.
            std::vector<std::uint8_t> keep;
            std::size_t next = 0;
            for (std::size_t w = 0; w < windows.size(); ++w) {
                const auto p = page_of[w];
                const auto n = windows[w].active ? windows[w].rows : subset.pages[w].length;
                const auto lo = page_first[p] + first_row[w];
                const auto hi = std::min(lo + n, page_first[p + 1U]);
                const auto base = keep.size();
                keep.resize(base + static_cast<std::size_t>(n), 0U);
                while (next < rows.size() && rows[next] >= lo && rows[next] < hi) {
                    keep[base + static_cast<std::size_t>(rows[next] - lo)] = 1U;
                    ++next;
                }
            }
            if (next != rows.size()) {
                error = "column '" + on_disk_field.name + "': a page window did not cover the rows asked for";
                return false;
            }
            return compact_column_values(out, keep, keep.size(), value_bytes, error);
        }
    }

    // Otherwise decode the touched pages -- only those -- and pick the rows out.
    pb::ColumnMetadata subset = column_metadata;
    subset.pages.clear();
    std::uint64_t subset_rows = 0;
    std::vector<std::uint8_t> keep;
    for (const auto& [p, span] : touched) {
        subset.pages.push_back(column_metadata.pages[p]);
        keep.resize(static_cast<std::size_t>(subset_rows + column_metadata.pages[p].length), 0U);
        for (auto i = span.first; i < span.second; ++i) {
            keep[static_cast<std::size_t>(subset_rows + rows[i] - page_first[p])] = 1U;
        }
        subset_rows += column_metadata.pages[p].length;
    }
    if (subset.pages.empty()) {
        // No rows asked for: decode nothing, but return the column's shape (kind, offset width).
        subset.pages.push_back(column_metadata.pages.front());
        keep.assign(static_cast<std::size_t>(column_metadata.pages.front().length), 0U);
        subset_rows = column_metadata.pages.front().length;
    }
    if (!column_is_nested(column_metadata) && has_dictionary_page(on_disk_field, subset)) {
        // Whole pages of a dictionary column: only the rows asked for are expanded out of them.
        return decode_flat_column_selected(io, on_disk_field, subset, keep, value_bytes, out, error);
    }
    if (!decode_lance_physical_column(io, on_disk_field, subset, out, error)) {
        return false;
    }
    return compact_column_values(out, keep, subset_rows, value_bytes, error);
}

namespace {

/// Can one plan, made from the first page, decode every page of this flat column? Rust Lance picks
/// each page's layout on its own: a column of 1024 threes then 1024 eights is two constant pages with
/// different values, and a column can start constant and turn bit-packed. The one-plan decode reads
/// such a column as its first page repeated (lance-encoding's test_miniblock_bitpack caught it).
/// Pages that are flat or bit-packed mini-blocks mix freely -- that decode plans each page itself.
bool pages_share_one_plan(const pb::Field& field, const pb::ColumnMetadata& column_metadata) {
    if (column_metadata.pages.size() < 2U) {
        return true;
    }
    std::optional<ColumnEncodingKind> first;
    for (const auto& page : column_metadata.pages) {
        if (page.encoding.empty()) {
            return true;  // an older nanolance file: the field metadata decides, for every page
        }
        pb::ColumnMetadata one_page;
        one_page.pages.push_back(page);
        const auto plan = classify_column_encoding(field, one_page);
        if (plan.kind == ColumnEncodingKind::kConstant) {
            return false;  // each constant page has its own value
        }
        auto kind = plan.kind == ColumnEncodingKind::kBitpack ? ColumnEncodingKind::kFlat : plan.kind;
        if (!first) {
            first = kind;
        } else if (*first != kind) {
            return false;
        }
    }
    return true;
}

/// Append a flat column's decoded values to `dst`, which holds `dst_rows` rows.
bool append_flat_values(ColumnValues& dst, std::uint64_t dst_rows, ColumnValues& src, std::uint64_t src_rows,
                        std::string& error) {
    if (!src.layers.empty() || src.kind == ColumnValues::Kind::BlobV2External) {
        error = "a column whose pages use different layouts is read only for flat values";
        return false;
    }
    if (dst_rows == 0U && dst.fixed.empty() && dst.variable.data.empty() && dst.variable.offsets.empty()) {
        dst.kind = src.kind;
        dst.variable.large = src.variable.large;
        dst.items_per_row = src.items_per_row;
    }
    if (src.kind != dst.kind || src.variable.large != dst.variable.large || src.items_per_row != dst.items_per_row) {
        error = "the column's pages decode to different value layouts";
        return false;
    }
    if (src.kind == ColumnValues::Kind::FixedWidth) {
        dst.fixed.insert(dst.fixed.end(), src.fixed.begin(), src.fixed.end());
    } else {
        const std::size_t width = src.variable.large ? 8U : 4U;
        if (src.variable.offsets.size() < (src_rows + 1U) * width) {
            error = "a page's offsets cover fewer rows than the page";
            return false;
        }
        auto read_offset = [&](const std::vector<std::uint8_t>& o, std::size_t i) -> std::uint64_t {
            if (width == 8U) {
                std::uint64_t v = 0;
                std::memcpy(&v, o.data() + i * 8U, 8U);
                return v;
            }
            std::uint32_t v = 0;
            std::memcpy(&v, o.data() + i * 4U, 4U);
            return v;
        };
        if (dst.variable.offsets.empty()) {
            dst.variable.offsets.assign(width, 0U);
        }
        const std::uint64_t base = dst.variable.data.size();
        const std::uint64_t first = read_offset(src.variable.offsets, 0);
        for (std::uint64_t i = 1; i <= src_rows; ++i) {
            const std::uint64_t v = base + read_offset(src.variable.offsets, static_cast<std::size_t>(i)) - first;
            if (width == 4U && v > std::numeric_limits<std::uint32_t>::max()) {
                error = "the column's strings exceed 32-bit offsets";
                return false;
            }
            const auto at = dst.variable.offsets.size();
            dst.variable.offsets.resize(at + width);
            if (width == 8U) {
                std::memcpy(dst.variable.offsets.data() + at, &v, 8U);
            } else {
                const auto v32 = static_cast<std::uint32_t>(v);
                std::memcpy(dst.variable.offsets.data() + at, &v32, 4U);
            }
        }
        dst.variable.data.insert(dst.variable.data.end(),
                                 src.variable.data.begin() + static_cast<std::ptrdiff_t>(first),
                                 src.variable.data.end());
    }
    append_validity_bits(dst.validity, dst.null_count, dst_rows, src.validity, src.null_count, src_rows);
    if (src.items_per_row != 0U) {
        append_validity_bits(dst.item_validity, dst.item_null_count, dst_rows * src.items_per_row, src.item_validity,
                             src.item_null_count, src_rows * src.items_per_row);
    }
    if (src.outer_items_per_row != 0U) {
        // fixed_size_list<fixed_size_list> (W1a): the outer list's element validity, its own count a row.
        dst.outer_items_per_row = src.outer_items_per_row;
        append_validity_bits(dst.outer_item_validity, dst.outer_item_null_count, dst_rows * src.outer_items_per_row,
                             src.outer_item_validity, src.outer_item_null_count, src_rows * src.outer_items_per_row);
    }
    return true;
}

/// decode_column_impl for a flat column, one page at a time when its pages need plans of their own.
/// `column` with only `page` among its pages, its column-level fields kept. A copy of the whole column per
/// page is quadratic in the page count: a take over a column of a thousand pages copied a million page records.
pb::ColumnMetadata single_page_column(const pb::ColumnMetadata& column, const pb::ColumnPage& page) {
    pb::ColumnMetadata one;
    one.encoding = column.encoding;
    one.buffer_offsets = column.buffer_offsets;
    one.buffer_sizes = column.buffer_sizes;
    one.pages.push_back(page);
    return one;
}

/// Does any page of this flat column decode as a dictionary (plain or run-length coded)?
bool has_dictionary_page(const pb::Field& on_disk_field, const pb::ColumnMetadata& column_metadata) {
    if (field_metadata_is_true(on_disk_field, "lance-encoding:blob")) {
        return false;  // a blob column decodes through its own path
    }
    for (const auto& page : column_metadata.pages) {
        const auto one_page = single_page_column(column_metadata, page);
        const auto kind = classify_column_encoding(on_disk_field, one_page).kind;
        if (kind == ColumnEncodingKind::kDict || kind == ColumnEncodingKind::kDictRle) {
            return true;
        }
    }
    return false;
}

/// The rows of a flat column's pages that `keep` selects (one byte per row of all the pages, in order),
/// decoded. A dictionary page expands only the rows it keeps, so a take or a range over a page of whole
/// chunks copies out just what it asked for; any other page is decoded whole and picked from.
bool decode_flat_column_selected(const EncodingsIo& io, const pb::Field& on_disk_field,
                                 const pb::ColumnMetadata& column_metadata, const std::vector<std::uint8_t>& keep,
                                 std::size_t value_bytes, ColumnValues& out, std::string& error) {
    if (!has_dictionary_page(on_disk_field, column_metadata)) {
        return decode_flat_column(io, on_disk_field, column_metadata, out, error) &&
               compact_column_values(out, keep, keep.size(), value_bytes, error);
    }
    // Dictionary pages that share one plan are decoded in one pass, which takes the whole mask and appends
    // each page's kept rows straight into `out`.
    bool all_dictionary = true;
    for (const auto& page : column_metadata.pages) {
        const auto one_page = single_page_column(column_metadata, page);
        const auto kind = classify_column_encoding(on_disk_field, one_page).kind;
        all_dictionary = all_dictionary && (kind == ColumnEncodingKind::kDict || kind == ColumnEncodingKind::kDictRle);
    }
    if (all_dictionary && pages_share_one_plan(on_disk_field, column_metadata)) {
        return decode_column_impl(io, on_disk_field, column_metadata, out, error, nullptr, &keep);
    }
    out = ColumnValues{};
    std::uint64_t at = 0;        // first row of the page within `keep`
    std::uint64_t out_rows = 0;  // rows appended to `out` so far
    for (const auto& page : column_metadata.pages) {
        if (page.length > keep.size() - at) {
            error = "column '" + on_disk_field.name + "': a row selection covers fewer rows than its pages hold";
            return false;
        }
        const std::vector<std::uint8_t> page_keep(keep.begin() + static_cast<std::ptrdiff_t>(at),
                                                  keep.begin() + static_cast<std::ptrdiff_t>(at + page.length));
        std::uint64_t kept = 0;
        for (const auto k : page_keep) {
            kept += k != 0U ? 1U : 0U;
        }
        const auto one_page = single_page_column(column_metadata, page);
        ColumnValues part;
        const auto kind = classify_column_encoding(on_disk_field, one_page).kind;
        if (kind == ColumnEncodingKind::kDict || kind == ColumnEncodingKind::kDictRle) {
            if (!decode_column_impl(io, on_disk_field, one_page, part, error, nullptr, &page_keep)) {
                return false;
            }
        } else if (!decode_column_impl(io, on_disk_field, one_page, part, error, nullptr) ||
                   !compact_column_values(part, page_keep, page.length, value_bytes, error)) {
            return false;
        }
        if (!append_flat_values(out, out_rows, part, kept, error)) {
            return false;
        }
        out_rows += kept;
        at += page.length;
    }
    return true;
}

bool decode_flat_column(const EncodingsIo& io, const pb::Field& on_disk_field,
                        const pb::ColumnMetadata& column_metadata, ColumnValues& out, std::string& error) {
    if (pages_share_one_plan(on_disk_field, column_metadata)) {
        return decode_column_impl(io, on_disk_field, column_metadata, out, error, nullptr);
    }
    out = ColumnValues{};
    std::uint64_t rows = 0;
    for (const auto& page : column_metadata.pages) {
        const auto one_page = single_page_column(column_metadata, page);
        ColumnValues part;
        if (!decode_column_impl(io, on_disk_field, one_page, part, error, nullptr) ||
            !append_flat_values(out, rows, part, page.length, error)) {
            return false;
        }
        rows += page.length;
    }
    return true;
}

}  // namespace

static bool decode_lance_physical_column_impl(const EncodingsIo& io, const pb::Field& on_disk_field_in,
                                  const pb::ColumnMetadata& column_metadata, ColumnValues& out, std::string& error) {
    pb::Field value_field_scratch;
    const pb::Field& on_disk_field = dictionary_value_field(on_disk_field_in, value_field_scratch);
    if (v20::is_v20_column(column_metadata)) {
        return v20::decode_column(io, on_disk_field, column_metadata, nullptr, out, error);
    }
    if (column_is_nested(column_metadata)) {
        error.clear();
        out = ColumnValues{};
        std::uint64_t rows = 0;
        for (const auto& page : column_metadata.pages) {
            rows += page.length;
        }
        return decode_nested_rows(io, on_disk_field, column_metadata, 0, rows, out, error);
    }
    return decode_flat_column(io, on_disk_field, column_metadata, out, error);
}

std::uint32_t lance_page_list_depth(const pb::ColumnPage& page) {
    page_layout::PageLayout layout;
    std::string why;
    if (page.encoding.empty() || !page_layout::decode_page_layout(page.encoding, layout, why)) {
        return 0;
    }
    const std::vector<std::uint8_t>* layers = nullptr;
    if (layout.kind == page_layout::LayoutKind::kMiniBlock && layout.mini_block.has_repetition) {
        layers = &layout.mini_block.layers;
    } else if (layout.kind == page_layout::LayoutKind::kFullZip && layout.full_zip.bits_rep != 0U) {
        layers = &layout.full_zip.layers;
    } else if (layout.kind == page_layout::LayoutKind::kConstant && layout.constant.num_rep_values != 0U) {
        layers = &layout.constant.layers;
    }
    if (layers == nullptr) {
        return 0;
    }
    std::uint32_t depth = 0;
    for (const auto kind : *layers) {
        depth += repdef::is_list_layer(kind) ? 1U : 0U;
    }
    return std::max<std::uint32_t>(depth, 1U);
}

std::uint64_t lance_page_items(const pb::ColumnPage& page) {
    page_layout::PageLayout layout;
    std::string why;
    if (page.encoding.empty() || !page_layout::decode_page_layout(page.encoding, layout, why)) {
        return page.length;
    }
    if (layout.kind == page_layout::LayoutKind::kMiniBlock && layout.mini_block.has_repetition) {
        return std::max<std::uint64_t>(page.length, layout.mini_block.num_items);
    }
    if (layout.kind == page_layout::LayoutKind::kFullZip && layout.full_zip.bits_rep != 0U) {
        return std::max<std::uint64_t>(page.length, layout.full_zip.num_visible_items);
    }
    return page.length;
}

std::uint64_t lance_page_expanded_bytes(const pb::ColumnPage& page) {
    page_layout::PageLayout layout;
    std::string why;
    if (page.encoding.empty() || !page_layout::decode_page_layout(page.encoding, layout, why) ||
        layout.kind != page_layout::LayoutKind::kConstant) {
        return 0;
    }
    const auto& c = layout.constant;
    // The value: inline, or (no inline value, 1 or 3 buffers) buffer 0.
    std::uint64_t value = 0;
    if (c.inline_value.has_value()) {
        value = c.inline_value->size();
    } else if ((page.buffer_sizes.size() == 1U || page.buffer_sizes.size() == 3U)) {
        value = page.buffer_sizes[0];
    }
    const std::uint64_t items = std::max({page.length, c.num_rep_values, c.num_def_values});
    std::uint64_t total = 0;
    return checked_mul(items, value, total) ? total : std::numeric_limits<std::uint64_t>::max();
}

bool lance_page_row_addressable(const pb::ColumnPage& page) {
    page_layout::PageLayout layout;
    FullZipPageParams params;
    if (full_zip_row_addressable(page, layout, params)) {
        return true;
    }
    std::string why;
    if (page.encoding.empty() || !page_layout::decode_page_layout(page.encoding, layout, why)) {
        return false;
    }
    if (full_zip_list_page(layout)) {  // its repetition index says where each row starts
        const auto entries = page.length + 1U;
        return page.buffer_sizes.size() >= 2U && page.buffer_sizes[1] != 0U && page.buffer_sizes[1] % entries == 0U;
    }
    if (layout.kind != page_layout::LayoutKind::kMiniBlock) {
        return false;
    }
    const auto& mb = layout.mini_block;
    const std::size_t rep_at = mb.dictionary != nullptr ? 3U : 2U;
    const std::size_t word = mb.has_large_chunk ? 4U : 2U;
    if (!mb.has_repetition) {  // flat: chunks of counted values
        return page.buffer_sizes.size() >= 2U && page.buffer_sizes[0] >= 2U * word;
    }
    return mb.repetition_index_depth != 0U && page.buffer_offsets.size() > rep_at;
}

static bool decode_lance_physical_column_range_impl(const EncodingsIo& io, const pb::Field& on_disk_field_in,
                                        const pb::ColumnMetadata& column_metadata, std::uint64_t first,
                                        std::uint64_t count, std::size_t value_bytes, ColumnValues& out,
                                        std::string& error) {
    pb::Field value_field_scratch;
    const pb::Field& on_disk_field = dictionary_value_field(on_disk_field_in, value_field_scratch);
    if (v20::is_v20_column(column_metadata)) {
        return v20::decode_column_range(io, on_disk_field, column_metadata, nullptr, first, count,
                                        value_bytes, out, error);
    }
    error.clear();
    out = ColumnValues{};
    std::uint64_t rows = 0;
    for (const auto& page : column_metadata.pages) {
        rows += page.length;
    }
    if (first > rows || count > rows - first) {
        error = "column '" + on_disk_field.name + "': rows [" + std::to_string(first) + ", +" +
                std::to_string(count) + ") are past its " + std::to_string(rows);
        return false;
    }
    if (column_metadata.pages.empty()) {
        return decode_lance_physical_column(io, on_disk_field, column_metadata, out, error);
    }
    if (column_is_nested(column_metadata)) {
        return decode_nested_rows(io, on_disk_field, column_metadata, first, first + count, out, error);
    }
    // Large values in FullZip pages: just the rows, through each page's per-row index.
    {
        bool addressable = count != 0U;
        std::uint64_t page_begin = 0;
        for (const auto& page : column_metadata.pages) {
            const auto page_end = page_begin + page.length;
            if (addressable && page_end > first && page_begin < first + count) {
                page_layout::PageLayout layout;
                FullZipPageParams params;
                addressable = full_zip_row_addressable(page, layout, params);
            }
            page_begin = page_end;
        }
        if (addressable) {
            std::vector<std::uint64_t> rows(static_cast<std::size_t>(count));
            for (std::uint64_t r = 0; r < count; ++r) {
                rows[static_cast<std::size_t>(r)] = first + r;
            }
            return decode_lance_physical_column_rows(io, on_disk_field, column_metadata, rows,
                                                     value_bytes, out, error);
        }
    }
    // The pages the range touches, decoded and trimmed -- of a MiniBlock page the range covers only
    // in part, just the chunks holding its rows.
    pb::ColumnMetadata subset = column_metadata;
    subset.pages.clear();
    std::uint64_t page_begin = 0;
    std::uint64_t subset_first = 0;
    std::uint64_t subset_rows = 0;
    for (const auto& page : column_metadata.pages) {
        const auto page_end = page_begin + page.length;
        if (page_end > first && page_begin < first + count) {
            const auto r0 = std::max(first, page_begin) - page_begin;
            const auto r1 = std::min(first + count, page_end) - page_begin;
            std::shared_ptr<const MiniBlockPageIndex> index;
            page_layout::PageLayout layout;
            std::string why;
            if ((r0 != 0U || r1 != page.length) && page_layout::decode_page_layout(page.encoding, layout, why) &&
                layout.kind == page_layout::LayoutKind::kMiniBlock && !layout.mini_block.has_repetition) {
                index = miniblock_page_index(io, page, layout.mini_block, error);
                if (index == nullptr && !error.empty()) {
                    return false;
                }
            }
            pb::ColumnPage part = page;
            std::uint64_t part_first = 0;
            if (index != nullptr) {
                const auto& before = index->rows_before;
                const auto chunk_of = [&](std::uint64_t r) {
                    return static_cast<std::size_t>(std::upper_bound(before.begin(), before.end(), r) -
                                                    before.begin() - 1);
                };
                const auto c0 = chunk_of(r0);
                const auto c1 = chunk_of(r1 - 1U) + 1U;
                part.buffer_offsets[0] += c0 * index->word_bytes;
                part.buffer_sizes[0] = (c1 - c0) * index->word_bytes;
                part.buffer_offsets[1] += index->byte_start[c0];
                part.buffer_sizes[1] = index->byte_start[c1] - index->byte_start[c0];
                part.length = before[c1] - before[c0];
                part_first = before[c0];
                work_stats::add(work_stats::counters().page_windows, 1U);
            }
            if (subset.pages.empty()) {
                subset_first = page_begin + part_first;
            }
            subset_rows += part.length;
            subset.pages.push_back(std::move(part));
        }
        page_begin = page_end;
    }
    if (subset.pages.empty()) {  // no rows: the column's shape only
        subset.pages.push_back(column_metadata.pages.front());
        subset_first = first;
        subset_rows = column_metadata.pages.front().length;
    }
    if (first == subset_first && count == subset_rows) {
        return decode_flat_column(io, on_disk_field, subset, out, error);
    }
    if (has_dictionary_page(on_disk_field, subset)) {
        // A dictionary page of whole chunks expands only the rows of the range, not every row of its chunks.
        std::vector<std::uint8_t> keep(static_cast<std::size_t>(subset_rows), 0U);
        const auto lo = static_cast<std::ptrdiff_t>(first - subset_first);
        std::fill(keep.begin() + lo, keep.begin() + lo + static_cast<std::ptrdiff_t>(count), std::uint8_t{1});
        return decode_flat_column_selected(io, on_disk_field, subset, keep, value_bytes, out, error);
    }
    if (!decode_flat_column(io, on_disk_field, subset, out, error)) {
        return false;
    }
    return slice_column_values(out, first - subset_first, count, subset_rows, value_bytes, error);
}


namespace {

/// An Arrow dictionary column keeps its stored dictionary next to its values (ColumnValues::dictionary).
bool attach_dictionary(const EncodingsIo& io, const pb::Field& field, const pb::ColumnMetadata& column,
                       ColumnValues& out, std::string& error) {
    if (field.logical_type.rfind("dict:", 0) != 0) {
        return true;
    }
    auto entries = std::make_shared<std::vector<std::string>>();
    if (!lance_column_dictionary_entries(io, field, column, *entries, error)) {
        return false;
    }
    if (!entries->empty()) {
        out.dictionary = std::move(entries);
    }
    return true;
}

}  // namespace

namespace {

/// A Blob v2 column inside a struct or a list (its pages carry the structs' definition levels, or a
/// list's repetition): decoded as the nested variable-width column its pages are -- the layers built
/// as for any nested column -- and each value turned back into its descriptor row
/// ([u32 length][kind, position, size, blob_id, uri]). Returns false with `handled` unset when the
/// column is not one.
template <class Decode>
bool decode_nested_blob_column(const EncodingsIo& io, const pb::Field& field,
                               const pb::ColumnMetadata& column_metadata, ColumnValues& out,
                               [[maybe_unused]] std::string& error, bool& handled, Decode&& decode) {
    handled = field.logical_type == "struct" && field_metadata_is_true(field, "lance-encoding:blob") &&
              !v20::is_v20_column(column_metadata) && column_is_nested(column_metadata);
    if (!handled) {
        return false;
    }
    pb::Field as_bytes = field;
    as_bytes.logical_type = "large_binary";
    as_bytes.metadata.clear();
    struct Guard {
        Guard() { g_blob_descriptor_values = true; }
        ~Guard() { g_blob_descriptor_values = false; }
    } guard;
    ColumnValues bytes;
    if (!decode(as_bytes, bytes)) {
        return false;
    }
    const auto items = bytes.variable.large ? bytes.variable.offsets.size() / 8U : bytes.variable.offsets.size() / 4U;
    out = ColumnValues{};
    out.kind = ColumnValues::Kind::BlobV2External;
    out.blob_v2.data_file = io.name();
    out.layers = std::move(bytes.layers);
    out.validity = std::move(bytes.validity);
    out.null_count = bytes.null_count;
    out.rows = bytes.rows;
    const auto offset_at = [&](std::size_t i) -> std::uint64_t {
        if (bytes.variable.large) {
            std::int64_t v = 0;
            std::memcpy(&v, bytes.variable.offsets.data() + i * 8U, 8U);
            return static_cast<std::uint64_t>(v);
        }
        std::int32_t v = 0;
        std::memcpy(&v, bytes.variable.offsets.data() + i * 4U, 4U);
        return static_cast<std::uint64_t>(v);
    };
    out.blob_v2.row_packed_sizes.reserve(items == 0U ? 0U : items - 1U);
    out.blob_v2.packed_payload.reserve(bytes.variable.data.size() + 4U * items);
    for (std::size_t i = 0; i + 1U < items; ++i) {
        const auto begin = offset_at(i);
        const auto end = offset_at(i + 1U);
        const bool valid = out.validity.empty() || ((out.validity[i / 8U] >> (i % 8U)) & 1U) != 0U;
        if (!valid || end == begin) {
            out.blob_v2.row_packed_sizes.push_back(0U);  // null
            continue;
        }
        const auto length = static_cast<std::uint32_t>(end - begin);
        const auto* p = reinterpret_cast<const std::uint8_t*>(&length);
        out.blob_v2.packed_payload.insert(out.blob_v2.packed_payload.end(), p, p + 4);
        out.blob_v2.packed_payload.insert(out.blob_v2.packed_payload.end(),
                                          bytes.variable.data.begin() + static_cast<std::ptrdiff_t>(begin),
                                          bytes.variable.data.begin() + static_cast<std::ptrdiff_t>(end));
        out.blob_v2.row_packed_sizes.push_back(length + 4U);
    }
    // pylance FSST-compresses each descriptor's uri (its table in the page descriptor). The rows here come from
    // every page at once, so one table must cover them all; pages with different tables are refused.
    bool any_fsst = false;
    bool any_plain = false;
    fsst::SymbolTable shared;
    std::vector<std::uint8_t> shared_bytes;
    for (const auto& page : column_metadata.pages) {
        page_layout::PageLayout layout;
        std::string why;
        if (page.encoding.empty() || !page_layout::decode_page_layout(page.encoding, layout, why)) {
            continue;
        }
        bool fsst_page = false;
        fsst::SymbolTable table;
        if (!blob_descriptor_uri_encoding(layout, fsst_page, table, error)) {
            error = "column '" + field.name + "': " + error;
            return false;
        }
        if (!fsst_page) {
            any_plain = any_plain || (layout.kind == page_layout::LayoutKind::kFullZip);
            continue;
        }
        const auto& bytes_now = layout.full_zip.value_compression->packed_fields[4].value->symbol_table;
        if (any_fsst && bytes_now != shared_bytes) {
            error = "column '" + field.name + "': a nested blob column whose pages use different uri tables is not read yet";
            return false;
        }
        any_fsst = true;
        shared = table;
        shared_bytes = bytes_now;
    }
    if (any_fsst && any_plain) {
        error = "column '" + field.name + "': a nested blob column mixing plain and FSST uris is not read yet";
        return false;
    }
    if (any_fsst && !blob_rows_decompress_uris(out.blob_v2.packed_payload, out.blob_v2.row_packed_sizes, 0U, 0U,
                                               shared, error)) {
        error = "column '" + field.name + "': " + error;
        return false;
    }
    return true;
}

}  // namespace

namespace {

/// Converts each fixed-size-list layer's elements to its rows (one entry a row, valid when the row's first element is:
/// Lance marks a null row's elements all null at that layer), as the reader does for a column it reads as its pages
/// are. A column cut by its layers needs its rows first, so the fallback below converts it here and marks the layer
/// done (`fsl_rows`).
bool convert_fixed_size_list_layers(ColumnValues& values, std::string& error) {
    for (auto& layer : values.layers) {
        if (layer.is_list || layer.fsl_items == 0U || layer.fsl_rows) {
            continue;
        }
        const std::uint64_t items = layer.fsl_items;
        if (layer.length % items != 0U) {
            error = "a fixed-size-list layer of " + std::to_string(layer.length) + " elements is not whole rows of " +
                    std::to_string(items);
            return false;
        }
        const std::uint64_t row_count = layer.length / items;
        if (!layer.validity.empty()) {
            std::vector<std::uint8_t> bits(static_cast<std::size_t>((row_count + 7U) / 8U), 0U);
            std::uint64_t nulls = 0;
            for (std::uint64_t r = 0; r < row_count; ++r) {
                const auto e = r * items;
                if (((layer.validity[static_cast<std::size_t>(e >> 3U)] >> (e & 7U)) & 1U) != 0U) {
                    bits[static_cast<std::size_t>(r >> 3U)] |= static_cast<std::uint8_t>(1U << (r & 7U));
                } else {
                    ++nulls;
                }
            }
            layer.validity = std::move(bits);
            layer.null_count = nulls;
        }
        layer.length = row_count;
        layer.fsl_rows = true;
    }
    return true;
}

/// Does a sparse column count its rows in something other than its nested layers' outer entries? A sparse page's rows
/// are its outer layer's slots times the dimension of every fixed-size list in it, so a fixed-size list below a list
/// (list<fixed_size_list<struct>>) makes the page hold more rows than the list has. The nested readers cut a column by
/// its outer entries, so such a column is read whole and cut at the logical level instead.
bool sparse_rows_are_not_outer_entries(const pb::ColumnMetadata& column_metadata) {
    for (const auto& page : column_metadata.pages) {
        page_layout::PageLayout layout;
        std::string ignored;
        if (!page_layout::decode_page_layout(page.encoding, layout, ignored) ||
            layout.kind != page_layout::LayoutKind::kSparse || layout.sparse.layers.empty()) {
            continue;
        }
        const auto& outer = layout.sparse.layers.front();
        const std::uint64_t entries = outer.kind == page_layout::SparseLayer::Kind::kFixedSizeList
                                          ? outer.num_slots * outer.dimension
                                          : outer.num_slots;
        if (entries != page.length) {
            return true;
        }
    }
    return false;
}

}  // namespace

bool decode_lance_physical_column_rows(const EncodingsIo& io, const pb::Field& on_disk_field,
                                       const pb::ColumnMetadata& column_metadata,
                                       const std::vector<std::uint64_t>& rows, std::size_t value_bytes,
                                       ColumnValues& out, std::string& error) {
    if (sparse_rows_are_not_outer_entries(column_metadata)) {
        // Read whole, and the rows picked out of it: the rows come ascending, as the readers ask them.
        ColumnValues whole;
        if (!decode_lance_physical_column(io, on_disk_field, column_metadata, whole, error) ||
            !convert_fixed_size_list_layers(whole, error)) {
            return false;
        }
        const std::uint64_t total = whole.layers.empty() ? whole.rows : whole.layers.front().length;
        std::vector<std::uint8_t> keep(static_cast<std::size_t>(total), 0U);
        for (std::size_t i = 0; i < rows.size(); ++i) {
            if (rows[i] >= total || (i > 0U && rows[i] <= rows[i - 1U])) {
                error = "rows of a sparse column must be ascending and inside it";
                return false;
            }
            keep[static_cast<std::size_t>(rows[i])] = 1U;
        }
        return gather_column_values(whole, keep, total, value_bytes, out, error);
    }
    bool blob = false;
    const bool ok = decode_nested_blob_column(io, on_disk_field, column_metadata, out, error, blob,
                                              [&](const pb::Field& f, ColumnValues& v) {
                                                  return decode_lance_physical_column_rows_impl(
                                                      io, f, column_metadata, rows, 0, v, error);
                                              });
    if (blob) {
        return ok;
    }
    return decode_lance_physical_column_rows_impl(io, on_disk_field, column_metadata, rows, value_bytes,
                                                  out, error) &&
           attach_dictionary(io, on_disk_field, column_metadata, out, error);
}

bool decode_lance_physical_column(const EncodingsIo& io, const pb::Field& on_disk_field,
                                  const pb::ColumnMetadata& column_metadata, ColumnValues& out, std::string& error) {
    bool blob = false;
    const bool ok = decode_nested_blob_column(io, on_disk_field, column_metadata, out, error, blob,
                                              [&](const pb::Field& f, ColumnValues& v) {
                                                  return decode_lance_physical_column_impl(io, f,
                                                                                           column_metadata, v, error);
                                              });
    if (blob) {
        return ok;
    }
    return decode_lance_physical_column_impl(io, on_disk_field, column_metadata, out, error) &&
           attach_dictionary(io, on_disk_field, column_metadata, out, error);
}

bool decode_lance_physical_column_range(const EncodingsIo& io, const pb::Field& on_disk_field,
                                        const pb::ColumnMetadata& column_metadata, std::uint64_t first,
                                        std::uint64_t count, std::size_t value_bytes, ColumnValues& out,
                                        std::string& error) {
    if (sparse_rows_are_not_outer_entries(column_metadata)) {
        ColumnValues whole;
        if (!decode_lance_physical_column(io, on_disk_field, column_metadata, whole, error) ||
            !convert_fixed_size_list_layers(whole, error)) {
            return false;
        }
        const std::uint64_t total = whole.layers.empty() ? whole.rows : whole.layers.front().length;
        if (!slice_column_values(whole, first, count, total, value_bytes, error)) {
            return false;
        }
        out = std::move(whole);
        return true;
    }
    bool blob = false;
    const bool ok = decode_nested_blob_column(io, on_disk_field, column_metadata, out, error, blob,
                                              [&](const pb::Field& f, ColumnValues& v) {
                                                  return decode_lance_physical_column_range_impl(
                                                      io, f, column_metadata, first, count, 0, v, error);
                                              });
    if (blob) {
        return ok;
    }
    return decode_lance_physical_column_range_impl(io, on_disk_field, column_metadata, first, count,
                                                   value_bytes, out, error) &&
           attach_dictionary(io, on_disk_field, column_metadata, out, error);
}

// ---- Lance 2.1+ packed structs ----
//
// The writer stores a struct whose children are all fixed-width as ONE column: each row's child values, in
// struct order, back to back (row-major), with the descriptor's PackedStruct giving each child's width. The
// page layout unwraps that into its Flat (page_layout.hpp: MiniBlock::packed_bits), so the column decodes as
// one fixed-width value a row, `row_bytes` wide. A child is then its byte range inside every row.
//
// A struct with a variable-width child (utf8, binary) is one FullZip column of VariablePackedStruct rows instead:
// each row holds the children in struct order, a fixed child as its bytes and a variable child as a length prefix
// (4 bytes, or 8 when the child is large_utf8 / large_binary) and then its bytes. The column decodes as one
// variable-width column, one item a row, and a child is split out of every item. An empty item is a null row: the
// writer's placeholder, with no bytes for any child.

namespace {

bool has_variable_child(const std::vector<PackedChild>& children) {
    return std::any_of(children.begin(), children.end(), [](const PackedChild& c) { return c.variable; });
}

/// Every child's fixed width, in struct order (0 for a variable child).
std::vector<std::uint64_t> fixed_widths(const std::vector<PackedChild>& children) {
    std::vector<std::uint64_t> widths;
    widths.reserve(children.size());
    for (const auto& c : children) {
        widths.push_back(c.bytes);
    }
    return widths;
}

/// Makes FullZip pages read a VariablePackedStruct value as its row bytes while it is in scope (the packed child
/// readers below); take_variable_packed_child then splits each row.
struct PackedRowBytesScope {
    PackedRowBytesScope() { g_packed_variable_values = true; }
    ~PackedRowBytesScope() { g_packed_variable_values = false; }
    PackedRowBytesScope(const PackedRowBytesScope&) = delete;
    PackedRowBytesScope& operator=(const PackedRowBytesScope&) = delete;
};

/// A column with a variable-width child: every page a FullZip whose value encoding is a VariablePackedStruct with one
/// field per child, each one as the child is -- a fixed child a Flat of its width, a variable child a Variable whose
/// length prefix is the width its Arrow offsets have (32 bits, or 64 when `large`). Anything else is not such a
/// packed struct (a constant or mini-block page is not written that way), so the caller reads the leaves on their own.
bool variable_packed_struct_column(const pb::ColumnMetadata& column, const std::vector<PackedChild>& children) {
    for (const auto& page : column.pages) {
        page_layout::PageLayout layout;
        std::string ignored;
        if (!page_layout::decode_page_layout(page.encoding, layout, ignored)) {
            return false;
        }
        if (layout.kind != page_layout::LayoutKind::kFullZip || layout.full_zip.value_compression == nullptr) {
            return false;
        }
        const auto& value = *layout.full_zip.value_compression;
        if (value.kind != page_layout::CompressiveKind::kVariablePackedStruct ||
            value.packed_fields.size() != children.size()) {
            return false;
        }
        for (std::size_t i = 0; i < children.size(); ++i) {
            const auto& c = children[i];
            const auto& f = value.packed_fields[i];
            if (f.value == nullptr) {
                return false;
            }
            if (c.variable) {
                if (f.value->kind != page_layout::CompressiveKind::kVariable ||
                    f.bits_per_length != (c.large ? 64U : 32U)) {
                    return false;
                }
            } else {
                const std::uint64_t bits = c.bytes * 8U;
                if (c.bytes == 0U || f.value->kind != page_layout::CompressiveKind::kFlat ||
                    f.value->bits_per_value != bits || f.bits_per_value != bits) {
                    return false;
                }
            }
        }
    }
    return true;
}

}  // namespace

bool packed_struct_column(const EncodingsIo& io, const pb::ColumnMetadata& column,
                          const std::vector<PackedChild>& children) {
    if (column.pages.empty() || children.empty()) {
        return false;
    }
    if (has_variable_child(children)) {
        return variable_packed_struct_column(column, children);
    }
    const auto child_bytes = fixed_widths(children);
    std::uint64_t row_bytes = 0;
    for (const auto b : child_bytes) {
        if (b == 0U) {
            return false;  // a child that is not fixed-width is not packed with the others
        }
        row_bytes += b;
    }
    // A page that is all null carries no packed row, so it says nothing about the widths and is accepted as is. A
    // non-packed struct whose leaves are all null is then taken as packed here, but the file's column count does
    // not match (its leaves are two columns, the parent one), so the reader refuses it rather than misread it.
    for (const auto& page : column.pages) {
        page_layout::PageLayout layout;
        std::string ignored;
        if (!page_layout::decode_page_layout(page.encoding, layout, ignored)) {
            return false;
        }
        if (layout.kind == page_layout::LayoutKind::kConstant) {
            // Every row the same: the packed row is the value -- inline in the descriptor, or (too wide to inline)
            // the page's one scalar buffer.
            if (layout.constant.inline_value.has_value()) {
                if (layout.constant.inline_value->size() != row_bytes) {
                    return false;
                }
                continue;
            }
            if (page.buffer_offsets.empty() || page.buffer_sizes.empty()) {
                continue;  // all null
            }
            std::vector<std::uint8_t> scalar;
            std::vector<std::uint8_t> value;
            if (!io.read(page.buffer_offsets[0], page.buffer_sizes[0], scalar, ignored) ||
                !scalar_value::decode_variable(scalar, value, ignored) || value.size() != row_bytes) {
                return false;
            }
            continue;
        }
        const std::vector<std::uint64_t>* bits = nullptr;
        if (layout.kind == page_layout::LayoutKind::kMiniBlock) {
            bits = &layout.mini_block.packed_bits;
        } else if (layout.kind == page_layout::LayoutKind::kFullZip) {
            bits = &layout.full_zip.packed_bits;
        }
        if (bits == nullptr || bits->size() != child_bytes.size()) {
            return false;
        }
        for (std::size_t i = 0; i < bits->size(); ++i) {
            if ((*bits)[i] != child_bytes[i] * 8U) {
                return false;
            }
        }
    }
    return true;
}

namespace {

/// The struct's column as one column of rows the ordinary decoders read: fixed-width rows of the children's total
/// width, or (with a variable-width child) variable-width items, one packed row each.
bool packed_struct_raw_field(const EncodingsIo& io, const pb::Field& struct_field, const pb::ColumnMetadata& column,
                             const std::vector<PackedChild>& children, pb::Field& raw, std::uint64_t& row_bytes,
                             std::string& error) {
    if (!packed_struct_column(io, column, children)) {
        error = "a column that is not a packed struct of these children (" + struct_field.name + ")";
        return false;
    }
    raw = struct_field;
    if (has_variable_child(children)) {
        row_bytes = 0;
        raw.logical_type = "large_binary";
        raw.metadata.clear();
        return true;
    }
    row_bytes = 0;
    for (const auto& c : children) {
        row_bytes += c.bytes;
    }
    raw.logical_type = "fixed_size_binary:" + std::to_string(row_bytes);
    return true;
}

/// Child `child`'s bytes out of each row of the decoded packed column.
bool take_packed_child(ColumnValues& raw, const std::vector<std::uint64_t>& child_bytes, std::uint64_t row_bytes,
                       std::uint64_t expected_rows, std::size_t child, ColumnValues& out, std::string& error) {
    if (child >= child_bytes.size()) {
        error = "packed struct child " + std::to_string(child) + " of " + std::to_string(child_bytes.size());
        return false;
    }
    // One row per row asked for, each row_bytes wide: a constant whose value is not the packed row is refused here.
    if (raw.kind != ColumnValues::Kind::FixedWidth || raw.fixed_size() != expected_rows * row_bytes) {
        error = "packed struct rows do not decode as " + std::to_string(expected_rows) + " rows of " +
                std::to_string(row_bytes) + " bytes";
        return false;
    }
    std::uint64_t offset = 0;
    for (std::size_t i = 0; i < child; ++i) {
        offset += child_bytes[i];
    }
    const std::uint64_t width = child_bytes[child];
    const std::uint64_t rows = expected_rows;
    const std::uint8_t* src = raw.fixed_data();
    out = ColumnValues{};
    out.kind = ColumnValues::Kind::FixedWidth;
    out.fixed.resize(static_cast<std::size_t>(rows * width));
    for (std::uint64_t r = 0; r < rows; ++r) {
        std::memcpy(out.fixed.data() + r * width, src + r * row_bytes + offset, static_cast<std::size_t>(width));
    }
    if (!raw.layers.empty()) {
        error = "packed struct rows with levels of their own are not read yet";
        return false;
    }
    // The struct's own nulls (its rows' definition levels) are the struct above the child, as a nested leaf's
    // are: one struct layer, not the child's validity. The children of a packed struct are never null themselves.
    if (!raw.validity.empty()) {
        ColumnValues::NestedLayer layer;
        layer.is_list = false;
        layer.validity = std::move(raw.validity);
        layer.null_count = raw.null_count;
        layer.length = rows;
        out.layers.push_back(std::move(layer));
    }
    out.rows = rows;
    return true;
}

/// Child `child` of each item of a variable-width packed column (`raw`: one packed row a item, as the variable-width
/// decoders give it). Each row walks its children in struct order: a fixed child is its width, a variable child a
/// length prefix and its bytes. The walk must use the whole row. An empty item is a null row: a fixed child is zeros
/// and a variable child is empty, as the writer's placeholders are.
bool take_variable_packed_child(ColumnValues& raw, const std::vector<PackedChild>& children, std::size_t child,
                                ColumnValues& out, std::string& error) {
    if (child >= children.size()) {
        error = "packed struct child " + std::to_string(child) + " of " + std::to_string(children.size());
        return false;
    }
    if (raw.kind != ColumnValues::Kind::VariableWidth) {
        error = "packed struct rows do not decode as variable-width rows";
        return false;
    }
    if (!raw.layers.empty() && !raw.validity.empty()) {
        error = "packed struct items with validity under a list are not read yet";
        return false;
    }
    const auto& var = raw.variable;
    const std::size_t entry = var.large ? 8U : 4U;
    if (var.offsets.size() < entry || var.offsets.size() % entry != 0U) {
        error = "packed struct row offsets are malformed";
        return false;
    }
    const std::uint64_t items = var.offsets.size() / entry - 1U;
    const auto offset_at = [&](std::uint64_t i) -> std::uint64_t {
        if (var.large) {
            std::int64_t v = 0;
            std::memcpy(&v, var.offsets.data() + i * 8U, 8U);
            return static_cast<std::uint64_t>(v);
        }
        std::int32_t v = 0;
        std::memcpy(&v, var.offsets.data() + i * 4U, 4U);
        return static_cast<std::uint64_t>(v);
    };
    const PackedChild& target = children[child];
    out = ColumnValues{};
    out.kind = target.variable ? ColumnValues::Kind::VariableWidth : ColumnValues::Kind::FixedWidth;
    if (target.variable) {
        out.variable.large = target.large;
        append_list_offset(out.variable.offsets, 0, target.large);
    }
    for (std::uint64_t r = 0; r < items; ++r) {
        const auto begin = offset_at(r);
        const auto end = offset_at(r + 1U);
        if (end < begin || end > var.data.size()) {
            error = "packed struct row bounds exceed buffer";
            return false;
        }
        if (begin == end) {
            if (target.variable) {
                append_list_offset(out.variable.offsets, static_cast<std::int64_t>(out.variable.data.size()),
                                   target.large);
            } else {
                out.fixed.resize(out.fixed.size() + static_cast<std::size_t>(target.bytes), 0U);
            }
            continue;
        }
        std::uint64_t at = begin;
        for (std::size_t i = 0; i < children.size(); ++i) {
            const auto& c = children[i];
            if (c.variable) {
                const std::uint64_t prefix = c.large ? 8U : 4U;
                if (end - at < prefix) {
                    error = "packed struct variable child length prefix out of bounds";
                    return false;
                }
                std::uint64_t len = 0;
                std::memcpy(&len, var.data.data() + at, static_cast<std::size_t>(prefix));
                at += prefix;
                if (len > end - at) {
                    error = "packed struct variable child exceeds row bounds";
                    return false;
                }
                if (i == child) {
                    out.variable.data.insert(out.variable.data.end(), var.data.begin() + static_cast<std::ptrdiff_t>(at),
                                             var.data.begin() + static_cast<std::ptrdiff_t>(at + len));
                }
                at += len;
            } else {
                if (end - at < c.bytes) {
                    error = "packed struct fixed child exceeds row bounds";
                    return false;
                }
                if (i == child) {
                    out.fixed.insert(out.fixed.end(), var.data.begin() + static_cast<std::ptrdiff_t>(at),
                                     var.data.begin() + static_cast<std::ptrdiff_t>(at + c.bytes));
                }
                at += c.bytes;
            }
        }
        if (at != end) {
            error = "packed struct row parsing did not consume full row";
            return false;
        }
        if (target.variable) {
            append_list_offset(out.variable.offsets, static_cast<std::int64_t>(out.variable.data.size()),
                               target.large);
        }
    }
    // The struct's layers: the ones above the items (the lists, and the struct's nulls when the page carries them),
    // then the struct itself as a layer of its own. A struct under a list is a level of its schema even when none of
    // its items is null, so the layer is there whatever its validity: all valid when the item validity is empty.
    out.layers = raw.layers;
    const bool has_struct_layer = !raw.layers.empty() && !raw.layers.back().is_list;
    if (!has_struct_layer && (!raw.layers.empty() || !raw.validity.empty())) {
        ColumnValues::NestedLayer layer;
        layer.is_list = false;
        layer.validity = raw.validity;
        layer.null_count = raw.null_count;
        layer.length = items;
        out.layers.push_back(std::move(layer));
    }
    out.rows = raw.rows;
    return true;
}

}  // namespace

bool decode_lance_packed_struct_child(const EncodingsIo& io, const pb::Field& struct_field,
                                      const pb::ColumnMetadata& column, const std::vector<PackedChild>& children,
                                      std::size_t child, ColumnValues& out, std::string& error) {
    pb::Field raw;
    std::uint64_t row_bytes = 0;
    if (!packed_struct_raw_field(io, struct_field, column, children, raw, row_bytes, error)) {
        return false;
    }
    std::uint64_t rows = 0;
    for (const auto& page : column.pages) {
        rows += page.length;
    }
    ColumnValues values;
    if (has_variable_child(children)) {
        const PackedRowBytesScope scope;
        return decode_lance_physical_column(io, raw, column, values, error) &&
               take_variable_packed_child(values, children, child, out, error);
    }
    return decode_lance_physical_column(io, raw, column, values, error) &&
           take_packed_child(values, fixed_widths(children), row_bytes, rows, child, out, error);
}

bool decode_lance_packed_struct_child_range(const EncodingsIo& io, const pb::Field& struct_field,
                                            const pb::ColumnMetadata& column, const std::vector<PackedChild>& children,
                                            std::size_t child, std::uint64_t first, std::uint64_t count,
                                            std::size_t value_bytes, ColumnValues& out, std::string& error) {
    pb::Field raw;
    std::uint64_t row_bytes = 0;
    if (!packed_struct_raw_field(io, struct_field, column, children, raw, row_bytes, error)) {
        return false;
    }
    if (child >= children.size()) {
        error = "packed struct child " + std::to_string(child) + " of " + std::to_string(children.size());
        return false;
    }
    ColumnValues values;
    if (has_variable_child(children)) {
        const PackedRowBytesScope scope;
        return decode_lance_physical_column_range(io, raw, column, first, count, 0, values, error) &&
               take_variable_packed_child(values, children, child, out, error);
    }
    if (children[child].bytes != value_bytes) {
        error = "packed struct child width does not match the field's";
        return false;
    }
    return decode_lance_physical_column_range(io, raw, column, first, count, static_cast<std::size_t>(row_bytes),
                                              values, error) &&
           take_packed_child(values, fixed_widths(children), row_bytes, count, child, out, error);
}

bool decode_lance_packed_struct_child_rows(const EncodingsIo& io, const pb::Field& struct_field,
                                           const pb::ColumnMetadata& column, const std::vector<PackedChild>& children,
                                           std::size_t child, const std::vector<std::uint64_t>& rows,
                                           std::size_t value_bytes, ColumnValues& out, std::string& error) {
    pb::Field raw;
    std::uint64_t row_bytes = 0;
    if (!packed_struct_raw_field(io, struct_field, column, children, raw, row_bytes, error)) {
        return false;
    }
    if (child >= children.size()) {
        error = "packed struct child " + std::to_string(child) + " of " + std::to_string(children.size());
        return false;
    }
    ColumnValues values;
    if (has_variable_child(children)) {
        const PackedRowBytesScope scope;
        return decode_lance_physical_column_rows(io, raw, column, rows, 0, values, error) &&
               take_variable_packed_child(values, children, child, out, error);
    }
    if (children[child].bytes != value_bytes) {
        error = "packed struct child width does not match the field's";
        return false;
    }
    return decode_lance_physical_column_rows(io, raw, column, rows, static_cast<std::size_t>(row_bytes), values,
                                             error) &&
           take_packed_child(values, fixed_widths(children), row_bytes, rows.size(), child, out, error);
}

}  // namespace nano_lance
