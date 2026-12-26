// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Yoav Bendor

#include "base/utf8_path.hpp"
#include "nanolance/work_stats.hpp"
#include "nanolance/deletion_vector.hpp"
#include "nanolance/byte_source.hpp"
#include "nanolance/byte_sink.hpp"

#include <nanoarrow/nanoarrow.h>
#include <nanoarrow/nanoarrow_ipc.h>

#include <atomic>
#include <chrono>
#include <random>
#include <cerrno>
#include <memory>

#include "nanolance/base_paths.hpp"
#include "nanolance/read_safety.hpp"

#include <zstd.h>

#include <algorithm>
#include <cstring>
#include <fstream>
#include <bit>
#include <limits>
#include <optional>

namespace nano_lance {
namespace {

// --- little-endian readers, all bounds-checked --------------------------------------------------
//
// Every one takes the whole buffer and an absolute offset rather than a pointer, so a short or
// hostile file is a `false` rather than an over-read. These files come from disk and the manifest
// that names them is untrusted, exactly like the data files.

bool read_u16(const std::vector<std::uint8_t>& b, std::size_t at, std::uint16_t& out) {
    if (at + 2U > b.size()) {
        return false;
    }
    out = static_cast<std::uint16_t>(b[at]) | static_cast<std::uint16_t>(b[at + 1U] << 8U);
    return true;
}

bool read_u32(const std::vector<std::uint8_t>& b, std::size_t at, std::uint32_t& out) {
    if (at + 4U > b.size()) {
        return false;
    }
    out = static_cast<std::uint32_t>(b[at]) | (static_cast<std::uint32_t>(b[at + 1U]) << 8U) |
          (static_cast<std::uint32_t>(b[at + 2U]) << 16U) | (static_cast<std::uint32_t>(b[at + 3U]) << 24U);
    return true;
}

bool read_i32(const std::vector<std::uint8_t>& b, std::size_t at, std::int32_t& out) {
    std::uint32_t raw = 0;
    if (!read_u32(b, at, raw)) {
        return false;
    }
    std::memcpy(&out, &raw, sizeof(out));
    return true;
}

bool read_i64(const std::vector<std::uint8_t>& b, std::size_t at, std::int64_t& out) {
    if (at + 8U > b.size()) {
        return false;
    }
    std::uint64_t raw = 0;
    for (int i = 0; i < 8; ++i) {
        raw |= static_cast<std::uint64_t>(b[at + static_cast<std::size_t>(i)]) << (8U * static_cast<unsigned>(i));
    }
    std::memcpy(&out, &raw, sizeof(out));
    return true;
}

// --- minimal flatbuffer table reader -------------------------------------------------------------
//
// Arrow IPC metadata is flatbuffers. Only two tables are needed (Message and RecordBatch) and only a
// handful of their fields, so this reads the vtable directly rather than pulling in a generator.
//
// A flatbuffer table is: [soffset_t to vtable][field data...]. The vtable is
// [u16 vtable_bytes][u16 table_bytes][u16 offset per field], where a 0 offset means "absent, use the
// default". Field ids are positional and stable, which is what makes this safe to hand-roll.

/// Absolute offset of `field_id` within the table at `table`, or 0 when the field is absent.
/// One byte of a flatbuffer scalar field, or `fallback` when the field is absent (offset 0).
///
/// Reading through this instead of indexing `b[at]` is the whole point: `flatbuffer_field` proves an
/// offset is inside the buffer, and a caller that trusts that proof and indexes anyway inherits every
/// future weakening of it. The bounds check belongs next to the read.
bool flatbuffer_byte(const std::vector<std::uint8_t>& b, std::size_t at, std::uint8_t fallback,
                     std::uint8_t& out) {
    if (at == 0U) {
        out = fallback;
        return true;
    }
    if (at >= b.size()) {
        return false;
    }
    out = b[at];
    return true;
}

bool flatbuffer_field(const std::vector<std::uint8_t>& b, std::size_t table, std::size_t field_id,
                      std::size_t& out_absolute) {
    out_absolute = 0;
    std::int32_t vtable_delta = 0;
    if (!read_i32(b, table, vtable_delta)) {
        return false;
    }
    // The soffset points BACKWARDS from the table to its vtable.
    const auto signed_table = static_cast<std::int64_t>(table);
    const auto vtable_signed = signed_table - vtable_delta;
    if (vtable_signed < 0 || static_cast<std::uint64_t>(vtable_signed) > b.size()) {
        return false;
    }
    const auto vtable = static_cast<std::size_t>(vtable_signed);
    std::uint16_t vtable_bytes = 0;
    if (!read_u16(b, vtable, vtable_bytes) || vtable_bytes < 4U) {
        return false;
    }
    const std::size_t slot = 4U + field_id * 2U;
    if (slot + 2U > vtable_bytes) {
        return true;  // absent: the vtable is simply shorter than this field id
    }
    std::uint16_t field_offset = 0;
    if (!read_u16(b, vtable + slot, field_offset)) {
        return false;
    }
    if (field_offset == 0U) {
        return true;  // explicitly absent
    }
    out_absolute = table + field_offset;
    // Strictly inside, not "at most the end": every flatbuffer scalar is at least one byte, so an
    // offset equal to size() is not a position a present field can occupy. Returning it as present
    // is what let a caller index one past the buffer -- an ASan heap-buffer-overflow read that
    // fuzz_deletion_vector found once the allocation bugs above stopped masking it.
    return out_absolute < b.size();
}

/// Follow a uoffset stored at `at` (vectors and sub-tables are referenced indirectly).
bool flatbuffer_indirect(const std::vector<std::uint8_t>& b, std::size_t at, std::size_t& out) {
    std::uint32_t delta = 0;
    if (!read_u32(b, at, delta)) {
        return false;
    }
    out = at + delta;
    return out <= b.size();
}

constexpr std::size_t kArrowIpcAlignment = 8U;
constexpr std::uint32_t kIpcContinuation = 0xFFFFFFFFU;
constexpr std::int8_t kCompressionZstd = 1;  // Arrow CompressionType: 0 = LZ4_FRAME, 1 = ZSTD

/// One Arrow IPC buffer, which may carry an int64 uncompressed-length prefix.
///
/// With body compression on, Arrow prefixes every buffer with its uncompressed length; a length of
/// -1 means "this one did not compress, the rest is raw". Lance always asks for ZSTD, but small
/// buffers routinely come back as -1, so both spellings occur in practice.
bool materialize_ipc_buffer(const std::vector<std::uint8_t>& body, std::size_t offset, std::size_t length,
                            bool compressed, std::uint64_t max_bytes, std::vector<std::uint8_t>& out,
                            std::string& error) {
    if (offset > body.size() || length > body.size() - offset) {
        error = "deletion file buffer runs past the message body";
        return false;
    }
    if (!compressed) {
        out.assign(body.begin() + static_cast<std::ptrdiff_t>(offset),
                   body.begin() + static_cast<std::ptrdiff_t>(offset + length));
        return true;
    }
    if (length == 0U) {
        out.clear();
        return true;
    }
    std::int64_t uncompressed = 0;
    if (length < 8U || !read_i64(body, offset, uncompressed)) {
        error = "deletion file buffer is too short for its compression prefix";
        return false;
    }
    const auto payload = offset + 8U;
    const auto payload_len = length - 8U;
    if (uncompressed < 0) {
        out.assign(body.begin() + static_cast<std::ptrdiff_t>(payload),
                   body.begin() + static_cast<std::ptrdiff_t>(payload + payload_len));
        return true;
    }
    // `max_bytes` is what the CALLER knows this buffer can legitimately hold -- for a deletion file,
    // the manifest's deleted-row count times four. That is the only bound here that the file does not
    // get to choose, which is the whole point: both the Arrow length prefix and the zstd frame header
    // declare the uncompressed size, and both come out of the same untrusted bytes.
    // Defence in depth beside the manifest-derived ceiling: no zstd frame can decode to more than
    // kZstdMaxExpansion times its compressed size (see read_safety.hpp).
    if (static_cast<std::uint64_t>(uncompressed) > static_cast<std::uint64_t>(length - 8U) * kZstdMaxExpansion) {
        error = "deletion file declares more uncompressed bytes than its zstd frame can produce";
        return false;
    }
    if (static_cast<std::uint64_t>(uncompressed) > max_bytes) {
        error = "deletion file declares an implausible uncompressed size";
        return false;
    }
    // Cross-check the Arrow prefix against the zstd frame header. This catches an inconsistent file,
    // and it is NOT a bound: an earlier version of this code treated it as one, and CI's fuzzer
    // rejected that within twelve seconds. Both numbers are declared by the same untrusted input, so
    // an attacker simply sets both to 4 GiB and they agree. The bound is `max_bytes` above.
    const auto content = ZSTD_getFrameContentSize(body.data() + payload, payload_len);
    if (content == ZSTD_CONTENTSIZE_ERROR) {
        error = "deletion file buffer is not a valid zstd frame";
        return false;
    }
    if (content == ZSTD_CONTENTSIZE_UNKNOWN) {
        // Arrow compresses each buffer in one shot, so the size is always present. A frame without
        // one is not something any writer nanolance targets produces -- refuse it by name rather than
        // decompress into a guess.
        error = "deletion file buffer's zstd frame declares no content size";
        return false;
    }
    if (content != static_cast<unsigned long long>(uncompressed)) {
        error = "deletion file buffer's zstd frame holds " + std::to_string(content) +
                " bytes but its Arrow prefix declares " + std::to_string(uncompressed);
        return false;
    }
    out.assign(static_cast<std::size_t>(uncompressed), 0U);
    const auto produced = ZSTD_decompress(out.data(), out.size(), body.data() + payload, payload_len);
    if (ZSTD_isError(produced) || produced != out.size()) {
        error = "failed to decompress a deletion file buffer";
        return false;
    }
    return true;
}

/// The magic is followed by zero padding to the writer's alignment -- pyarrow and arrow-rs pad to 64, not
/// the 8 the format minimally requires -- so the first message is not at a fixed offset. Skip forward
/// over ZEROS only (never arbitrary bytes) to the first continuation marker.
bool skip_to_first_message(const std::vector<std::uint8_t>& bytes, std::size_t& pos, std::string& error) {
    while (pos + 8U <= bytes.size()) {
        std::uint32_t peek = 0;
        if (!read_u32(bytes, pos, peek) || peek == kIpcContinuation) {
            break;
        }
        if (peek != 0U) {
            error = "unexpected bytes between the Arrow IPC magic and its first message";
            return false;
        }
        pos += 8U;
    }
    return true;
}

/// An encapsulated IPC message: its flatbuffer, the header type, and where its body lies.
struct IpcMessage {
    std::size_t message = 0;
    std::uint8_t header_type = 0;
    std::int64_t body_length = 0;
    std::size_t padded_metadata = 0;  // where the body starts
};

enum class IpcStep { kError, kEnd, kMessage };

/// The message at `pos`: kEnd at the footer or the end-of-stream marker, kError with `error`.
IpcStep read_ipc_message(const std::vector<std::uint8_t>& bytes, std::size_t pos, IpcMessage& m, std::string& error) {
    std::uint32_t continuation = 0;
    if (!read_u32(bytes, pos, continuation)) {
        error = "truncated Arrow IPC message";
        return IpcStep::kError;
    }
    if (continuation != kIpcContinuation) {
        return IpcStep::kEnd;  // the footer, or end of the message stream
    }
    std::uint32_t metadata_len = 0;
    if (!read_u32(bytes, pos + 4U, metadata_len)) {
        error = "truncated Arrow IPC message header";
        return IpcStep::kError;
    }
    if (metadata_len == 0U) {
        return IpcStep::kEnd;  // end-of-stream marker
    }
    const std::size_t metadata_at = pos + 8U;
    if (metadata_len > bytes.size() - metadata_at) {
        error = "Arrow IPC message header runs past the file";
        return IpcStep::kError;
    }
    if (!flatbuffer_indirect(bytes, metadata_at, m.message)) {
        error = "malformed Arrow IPC message";
        return IpcStep::kError;
    }
    // Message: version(0), header_type(1), header(2), bodyLength(3).
    std::size_t header_type_at = 0;
    if (!flatbuffer_field(bytes, m.message, 1U, header_type_at) ||
        !flatbuffer_byte(bytes, header_type_at, 0U, m.header_type)) {
        error = "malformed Arrow IPC message header";
        return IpcStep::kError;
    }
    std::size_t body_length_at = 0;
    if (!flatbuffer_field(bytes, m.message, 3U, body_length_at) ||
        (body_length_at != 0U && !read_i64(bytes, body_length_at, m.body_length))) {
        error = "malformed Arrow IPC body length";
        return IpcStep::kError;
    }
    if (m.body_length < 0) {
        error = "negative Arrow IPC body length";
        return IpcStep::kError;
    }
    m.padded_metadata = (metadata_at + metadata_len + kArrowIpcAlignment - 1U) & ~(kArrowIpcAlignment - 1U);
    if (m.padded_metadata > bytes.size() ||
        static_cast<std::uint64_t>(m.body_length) > bytes.size() - m.padded_metadata) {
        error = "Arrow IPC message body runs past the file";
        return IpcStep::kError;
    }
    return IpcStep::kMessage;
}

/// The record batch's compression: none, or ZSTD (the one codec Lance writes here).
bool record_batch_compression(const std::vector<std::uint8_t>& bytes, std::size_t record_batch, bool& compressed,
                              std::string& error) {
    std::size_t compression_at = 0;
    if (!flatbuffer_field(bytes, record_batch, 3U, compression_at)) {
        error = "malformed Arrow IPC compression";
        return false;
    }
    compressed = compression_at != 0U;
    if (!compressed) {
        return true;
    }
    std::size_t compression = 0;
    if (!flatbuffer_indirect(bytes, compression_at, compression)) {
        error = "malformed Arrow IPC compression";
        return false;
    }
    std::size_t codec_at = 0;
    std::uint8_t codec_byte = 0;
    if (!flatbuffer_field(bytes, compression, 0U, codec_at) || !flatbuffer_byte(bytes, codec_at, 0U, codec_byte)) {
        error = "malformed Arrow IPC compression codec";
        return false;
    }
    if (static_cast<std::int8_t>(codec_byte) != kCompressionZstd) {
        error = "deletion file uses an Arrow IPC compression codec nanolance does not read";
        return false;
    }
    return true;
}

/// The values buffer's {offset, length} in the body: buffer 1 of the batch (0 is the validity slot).
bool values_buffer(const std::vector<std::uint8_t>& bytes, std::size_t record_batch, std::int64_t& offset,
                   std::int64_t& length, std::string& error) {
    std::size_t buffers_at = 0;
    if (!flatbuffer_field(bytes, record_batch, 2U, buffers_at) || buffers_at == 0U) {
        error = "Arrow IPC record batch has no buffers";
        return false;
    }
    std::size_t buffers = 0;
    if (!flatbuffer_indirect(bytes, buffers_at, buffers)) {
        error = "malformed Arrow IPC buffer vector";
        return false;
    }
    std::uint32_t buffer_count = 0;
    if (!read_u32(bytes, buffers, buffer_count) || buffer_count < 2U) {
        // validity + values for one column; Lance writes the column non-null, but Arrow still reserves
        // the validity slot.
        error = "Arrow IPC record batch does not look like one uint32 column";
        return false;
    }
    // Buffer is an inline struct {int64 offset, int64 length}; the values buffer is index 1.
    const std::size_t values_entry = buffers + 4U + 16U;
    if (!read_i64(bytes, values_entry, offset) || !read_i64(bytes, values_entry + 8U, length) || offset < 0 ||
        length < 0) {
        error = "malformed Arrow IPC values buffer descriptor";
        return false;
    }
    return true;
}

/// The record batch's table and its row count (an absent length is the flatbuffer default, 0: how a
/// zero-row batch is written).
bool record_batch_rows(const std::vector<std::uint8_t>& bytes, const IpcMessage& m, std::size_t& record_batch,
                       std::int64_t& rows, std::string& error) {
    std::size_t header_at = 0;
    if (!flatbuffer_field(bytes, m.message, 2U, header_at) || header_at == 0U ||
        !flatbuffer_indirect(bytes, header_at, record_batch)) {
        error = "malformed Arrow IPC record batch";
        return false;
    }
    // RecordBatch: length(0), nodes(1), buffers(2), compression(3).
    std::size_t length_at = 0;
    if (!flatbuffer_field(bytes, record_batch, 0U, length_at) ||
        (length_at != 0U && !read_i64(bytes, length_at, rows)) || rows < 0) {
        error = "malformed Arrow IPC record batch length";
        return false;
    }
    return true;
}

/// The one uint32 column of the record batch `m`, into `out_values`.
bool read_ipc_record_batch(const std::vector<std::uint8_t>& bytes, const IpcMessage& m,
                           std::vector<std::uint32_t>& out_values, std::string& error, std::uint64_t max_values) {
    std::size_t record_batch = 0;
    std::int64_t rows = 0;
    bool compressed = false;
    std::int64_t values_offset = 0;
    std::int64_t values_length = 0;
    if (!record_batch_rows(bytes, m, record_batch, rows, error) ||
        !record_batch_compression(bytes, record_batch, compressed, error) ||
        !values_buffer(bytes, record_batch, values_offset, values_length, error)) {
        return false;
    }
    const std::vector<std::uint8_t> body(
        bytes.begin() + static_cast<std::ptrdiff_t>(m.padded_metadata),
        bytes.begin() + static_cast<std::ptrdiff_t>(m.padded_metadata + static_cast<std::size_t>(m.body_length)));
    std::vector<std::uint8_t> values;
    // Four bytes per uint32 offset: the cap on values IS the cap on this buffer.
    const std::uint64_t value_budget =
        max_values != 0U ? max_values : default_read_limits().max_uncompressed_bytes / sizeof(std::uint32_t);
    std::uint64_t budget_bytes = 0;
    if (!checked_mul(value_budget, sizeof(std::uint32_t), budget_bytes)) {
        error = "deletion file value budget overflows";
        return false;
    }
    if (!materialize_ipc_buffer(body, static_cast<std::size_t>(values_offset), static_cast<std::size_t>(values_length),
                                compressed, budget_bytes, values, error)) {
        return false;
    }
    // `rows` is an int64 straight off the wire. It is already known non-negative, but `rows * 4`
    // OVERFLOWS uint64 once rows exceeds 2^62 -- the product wraps to something small, the comparison
    // below passes, and the resize then throws std::length_error out of a function whose contract is to
    // return false. An uncaught exception from a malformed file is a crash, not a refusal.
    // fuzz_deletion_vector found this after the allocation limits above stopped hiding it.
    std::uint64_t needed_bytes = 0;
    if (!checked_mul(static_cast<std::uint64_t>(rows), 4U, needed_bytes) || values.size() < needed_bytes ||
        !fits_size_t(static_cast<std::uint64_t>(rows))) {
        error = "Arrow IPC values buffer is shorter than its row count";
        return false;
    }
    out_values.resize(static_cast<std::size_t>(rows));
    for (std::int64_t i = 0; i < rows; ++i) {
        std::uint32_t v = 0;
        std::memcpy(&v, values.data() + static_cast<std::size_t>(i) * 4U, sizeof(v));
        out_values[static_cast<std::size_t>(i)] = v;
    }
    return true;
}

}  // namespace

bool parse_arrow_ipc_uint32_column(const std::vector<std::uint8_t>& bytes,
                                   std::vector<std::uint32_t>& out_values, std::string& error,
                                   std::uint64_t max_values) {
    out_values.clear();
    error.clear();

    // An Arrow IPC *file* is "ARROW1\0\0", then the same encapsulated messages a stream uses, then a
    // footer. Only the first RecordBatch is needed, so the footer is never reached.
    static constexpr std::uint8_t kMagic[] = {'A', 'R', 'R', 'O', 'W', '1', 0, 0};
    if (bytes.size() < sizeof(kMagic) || std::memcmp(bytes.data(), kMagic, sizeof(kMagic)) != 0) {
        error = "deletion file is not an Arrow IPC file";
        return false;
    }
    std::size_t pos = sizeof(kMagic);
    if (!skip_to_first_message(bytes, pos, error)) {
        return false;
    }
    while (pos + 8U <= bytes.size()) {
        IpcMessage m;
        const auto step = read_ipc_message(bytes, pos, m, error);
        if (step == IpcStep::kError) {
            return false;
        }
        if (step == IpcStep::kEnd) {
            break;
        }
        // MessageHeader: 1 = Schema, 3 = RecordBatch. Anything else (dictionaries, tensors) is not
        // something Lance writes here.
        if (m.header_type == 3U) {
            return read_ipc_record_batch(bytes, m, out_values, error, max_values);
        }
        pos = m.padded_metadata + static_cast<std::size_t>(m.body_length);
    }
    error = "Arrow IPC file holds no record batch";
    return false;
}

namespace {

/// A portable roaring bitmap (the deletion file of a large delete), read container by container.
class RoaringReader {
public:
    RoaringReader(const std::vector<std::uint8_t>& bytes, std::vector<std::uint32_t>& out, std::string& error,
                  std::uint64_t max_values)
        : bytes_(bytes), out_(out), error_(error),
          // This format amplifies violently: a run container is FOUR bytes on disk and can emit 65,536
          // values, and there can be 65,536 containers -- about 640 KiB of input for 16 GiB of output.
          // The `num_deleted_rows` cross-check at the end of read_deletion_vector catches a bad file,
          // but only after the allocation it was supposed to prevent; a budget is only a budget if it
          // is checked before each expansion. Found by fuzz_deletion_vector, which reached 614 MiB of
          // RSS on inputs under 8 KiB.
          budget_(max_values != 0U ? max_values
                                   : default_read_limits().max_uncompressed_bytes / sizeof(std::uint32_t)) {}

    bool run() {
        if (!read_header() || !read_descriptors() || !skip_offsets() || !check_declared_total()) {
            return false;
        }
        for (std::uint32_t i = 0; i < container_count_; ++i) {
            if (!read_container(i)) {
                return false;
            }
        }
        // Containers are stored in key order and values within them are sorted, so this is already
        // sorted -- but the file is untrusted, and the caller relies on the ordering.
        std::sort(out_.begin(), out_.end());
        out_.erase(std::unique(out_.begin(), out_.end()), out_.end());
        return true;
    }

private:
    // Portable roaring serialization. Two cookies exist: SERIAL_COOKIE carries the container count in
    // its high half and is followed by a run-container bitmap; SERIAL_COOKIE_NO_RUNCONTAINER is
    // followed by a u32 count and never has run containers.
    static constexpr std::uint32_t kCookieWithRuns = 12347U;
    static constexpr std::uint32_t kCookieNoRuns = 12346U;
    static constexpr std::uint32_t kNoOffsetThreshold = 4U;
    static constexpr std::size_t kBitmapContainerBytes = 8192U;
    static constexpr const char* kOverBudget = "deletion bitmap expands past the read budget";

    struct Descriptor {
        std::uint16_t key = 0;
        std::uint32_t cardinality = 0;
    };

    bool fail(std::string message) {
        error_ = std::move(message);
        return false;
    }

    bool within_budget(std::uint64_t extra) const {
        return static_cast<std::uint64_t>(out_.size()) + extra <= budget_;
    }

    /// The cookie, the container count and (for the run cookie) the run-container flags.
    bool read_header() {
        std::uint32_t cookie = 0;
        if (!read_u32(bytes_, 0, cookie)) {
            return fail("deletion bitmap is truncated");
        }
        pos_ = 4U;
        has_runs_ = (cookie & 0xFFFFU) == kCookieWithRuns;
        if (has_runs_) {
            container_count_ = ((cookie >> 16U) & 0xFFFFU) + 1U;
            const std::size_t flag_bytes = (container_count_ + 7U) / 8U;
            if (pos_ + flag_bytes > bytes_.size()) {
                return fail("deletion bitmap run header is truncated");
            }
            run_flags_.assign(bytes_.begin() + static_cast<std::ptrdiff_t>(pos_),
                              bytes_.begin() + static_cast<std::ptrdiff_t>(pos_ + flag_bytes));
            pos_ += flag_bytes;
        } else if (cookie == kCookieNoRuns) {
            if (!read_u32(bytes_, pos_, container_count_)) {
                return fail("deletion bitmap is truncated");
            }
            pos_ += 4U;
        } else {
            return fail("deletion bitmap has an unrecognized cookie");
        }
        // A fragment cannot have more deleted rows than u32 can address, so the container count is
        // bounded by 65536 (one per high-16 key) regardless of what the header claims.
        if (container_count_ > 65536U) {
            return fail("deletion bitmap declares an implausible container count");
        }
        return true;
    }

    bool read_descriptors() {
        descriptors_.resize(container_count_);
        for (std::uint32_t i = 0; i < container_count_; ++i) {
            std::uint16_t key = 0;
            std::uint16_t cardinality_minus_one = 0;
            if (!read_u16(bytes_, pos_, key) || !read_u16(bytes_, pos_ + 2U, cardinality_minus_one)) {
                return fail("deletion bitmap descriptor header is truncated");
            }
            descriptors_[i].key = key;
            descriptors_[i].cardinality = static_cast<std::uint32_t>(cardinality_minus_one) + 1U;
            pos_ += 4U;
        }
        return true;
    }

    /// The offset header is present for the no-run cookie always, and for the run cookie only once
    /// there are enough containers to be worth indexing. Containers follow in order either way, so it
    /// is skipped rather than used.
    bool skip_offsets() {
        if (!has_runs_ || container_count_ >= kNoOffsetThreshold) {
            const std::size_t offset_bytes = static_cast<std::size_t>(container_count_) * 4U;
            if (offset_bytes > bytes_.size() - std::min(pos_, bytes_.size())) {
                return fail("deletion bitmap offset header is truncated");
            }
            pos_ += offset_bytes;
        }
        return true;
    }

    /// The descriptive header already states every container's cardinality, so the total is known
    /// before a single value is materialized -- check it once, here, instead of discovering it by
    /// growing into it. Each container costs four header bytes, so this total is backed by real input
    /// rather than by a number the file made up.
    bool check_declared_total() {
        std::uint64_t declared_total = 0;
        for (const auto& descriptor : descriptors_) {
            declared_total += descriptor.cardinality;
        }
        if (declared_total > budget_) {
            return fail(kOverBudget);
        }
        // Reserve a working amount, NOT the declared total. `declared_total` is a number the file
        // chose; passing the budget check above proves it is allowed, not that it is real, and
        // reserving it hands a small file a huge allocation directly -- fuzz_deletion_vector caught
        // exactly that as a 4 GiB malloc from an input of a few kilobytes, introduced by an earlier
        // version of this very check. Growth past this point is paid for one container at a time, and
        // every container is measured against the budget before it expands.
        constexpr std::uint64_t kReserveCap = 1U << 20U;  // 1M offsets = 4 MiB, past any real deletion file
        out_.reserve(static_cast<std::size_t>(std::min(declared_total, kReserveCap)));
        return true;
    }

    bool read_container(std::uint32_t i) {
        const std::uint32_t base = static_cast<std::uint32_t>(descriptors_[i].key) << 16U;
        const bool is_run = has_runs_ && (run_flags_[i / 8U] & static_cast<std::uint8_t>(1U << (i % 8U))) != 0U;
        if (is_run) {
            return read_run_container(base, descriptors_[i].cardinality);
        }
        if (descriptors_[i].cardinality > 4096U) {
            return read_bitmap_container(base, descriptors_[i].cardinality);
        }
        return read_array_container(base, descriptors_[i].cardinality);
    }

    bool read_run_container(std::uint32_t base, std::uint32_t cardinality) {
        std::uint16_t run_count = 0;
        if (!read_u16(bytes_, pos_, run_count)) {
            return fail("deletion bitmap run container is truncated");
        }
        pos_ += 2U;
        const std::size_t container_start = out_.size();
        for (std::uint16_t r = 0; r < run_count; ++r) {
            std::uint16_t start = 0;
            std::uint16_t length_minus_one = 0;
            if (!read_u16(bytes_, pos_, start) || !read_u16(bytes_, pos_ + 2U, length_minus_one)) {
                return fail("deletion bitmap run container is truncated");
            }
            pos_ += 4U;
            if (!within_budget(static_cast<std::uint64_t>(length_minus_one) + 1U)) {
                return fail(kOverBudget);
            }
            for (std::uint32_t v = start; v <= static_cast<std::uint32_t>(start) + length_minus_one; ++v) {
                out_.push_back(base | v);
            }
        }
        // Same invariant the bitmap container is held to: a container must produce exactly the number
        // of values its own header declared. Without this a run container could claim a cardinality of
        // 1 in the header -- passing the up-front budget -- and then expand 65,536 values per run.
        const std::uint64_t produced = out_.size() - container_start;
        if (produced != cardinality) {
            return fail("deletion bitmap run container holds " + std::to_string(produced) +
                        " values but its header declares " + std::to_string(cardinality));
        }
        return true;
    }

    /// A bitmap container: a fixed 8192-byte bitset, one bit per value in the 16-bit key space.
    bool read_bitmap_container(std::uint32_t base, std::uint32_t cardinality) {
        if (pos_ + kBitmapContainerBytes > bytes_.size()) {
            return fail("deletion bitmap container is truncated");
        }
        // Count the bits before expanding them. The descriptive header already states this container's
        // cardinality, and for a bitmap container that IS its popcount, so a disagreement means the
        // file is inconsistent with itself -- worth refusing on its own, and it is what makes the
        // budget check below exact rather than a guess at the container's 65,536-value maximum (which
        // would reject an honest file whose budget is its real, much smaller, deleted-row count).
        std::uint32_t set_bits = 0;
        for (std::size_t b = 0; b < kBitmapContainerBytes; ++b) {
            set_bits += static_cast<std::uint32_t>(std::popcount(bytes_[pos_ + b]));
        }
        if (set_bits != cardinality) {
            return fail("deletion bitmap container holds " + std::to_string(set_bits) +
                        " values but its header declares " + std::to_string(cardinality));
        }
        if (!within_budget(set_bits)) {
            return fail(kOverBudget);
        }
        for (std::uint32_t bit = 0; bit < 65536U; ++bit) {
            if ((bytes_[pos_ + (bit / 8U)] & static_cast<std::uint8_t>(1U << (bit % 8U))) != 0U) {
                out_.push_back(base | bit);
            }
        }
        pos_ += kBitmapContainerBytes;
        return true;
    }

    /// An array container: the values themselves, as sorted u16.
    bool read_array_container(std::uint32_t base, std::uint32_t cardinality) {
        const std::size_t needed = static_cast<std::size_t>(cardinality) * 2U;
        if (pos_ + needed > bytes_.size()) {
            return fail("deletion bitmap array container is truncated");
        }
        if (!within_budget(cardinality)) {
            return fail(kOverBudget);
        }
        for (std::uint32_t v = 0; v < cardinality; ++v) {
            std::uint16_t value = 0;
            if (!read_u16(bytes_, pos_ + static_cast<std::size_t>(v) * 2U, value)) {
                return fail("deletion bitmap array container is truncated");
            }
            out_.push_back(base | value);
        }
        pos_ += needed;
        return true;
    }

    const std::vector<std::uint8_t>& bytes_;
    std::vector<std::uint32_t>& out_;
    std::string& error_;
    const std::uint64_t budget_;
    std::size_t pos_ = 0;
    std::uint32_t container_count_ = 0;
    bool has_runs_ = false;
    std::vector<std::uint8_t> run_flags_;
    std::vector<Descriptor> descriptors_;
};

}  // namespace

bool parse_roaring_bitmap(const std::vector<std::uint8_t>& bytes,
                          std::vector<std::uint32_t>& out_sorted_values, std::string& error,
                          std::uint64_t max_values) {
    out_sorted_values.clear();
    error.clear();
    return RoaringReader(bytes, out_sorted_values, error, max_values).run();
}

bool read_deletion_vector(const std::filesystem::path& deletions_dir, std::uint64_t fragment_id,
                          const pb::DeletionFile& deletion_file,
                          std::vector<std::uint32_t>& out_sorted_offsets, std::string& error) {
    out_sorted_offsets.clear();
    error.clear();
    if (!deletion_file.present) {
        return true;
    }

    const bool bitmap = deletion_file.file_type == 1U;
    const std::string name = std::to_string(fragment_id) + "-" + std::to_string(deletion_file.read_version) +
                             "-" + std::to_string(deletion_file.id) + (bitmap ? ".bin" : ".arrow");
    const auto path = deletions_dir / name;

    std::string io_error;
    const auto source = io::open_source(utf8::string_of(path), io_error);
    if (!source) {
        error = "failed to open deletion file " + name;
        return false;
    }
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(source->size()));
    if (!bytes.empty() && !source->read_at(0, bytes.size(), bytes.data(), io_error)) {
        error = "failed to read deletion file " + name;
        return false;
    }
    work_stats::count_read(bytes.size());

    if (bitmap) {
        // The manifest's count is the exact answer, so it is also the exact budget -- a file that
        // needs more than it claims is already wrong, and this refuses it before it allocates.
        if (!parse_roaring_bitmap(bytes, out_sorted_offsets, error, deletion_file.num_deleted_rows)) {
            return false;
        }
    } else {
        if (!parse_arrow_ipc_uint32_column(bytes, out_sorted_offsets, error,
                                           deletion_file.num_deleted_rows)) {
            return false;
        }
        std::sort(out_sorted_offsets.begin(), out_sorted_offsets.end());
        out_sorted_offsets.erase(std::unique(out_sorted_offsets.begin(), out_sorted_offsets.end()),
                                 out_sorted_offsets.end());
    }

    // The manifest states the count; a disagreement means one of the two is wrong and we must not
    // guess which. Filtering by a vector that does not match the manifest would silently return the
    // wrong number of rows, which is the whole failure class this work exists to close.
    if (deletion_file.num_deleted_rows != 0U &&
        out_sorted_offsets.size() != deletion_file.num_deleted_rows) {
        error = "deletion file holds " + std::to_string(out_sorted_offsets.size()) +
                " offsets but the manifest claims " + std::to_string(deletion_file.num_deleted_rows);
        return false;
    }
    return true;
}

bool read_manifest_deletion_vector(const std::filesystem::path& dataset_path, const pb::Manifest& manifest,
                                   std::uint64_t fragment_id, const pb::DeletionFile& deletion_file,
                                   std::vector<std::uint32_t>& out_sorted_offsets, std::string& error) {
    std::filesystem::path deletions_dir;
    if (!deletion_file_dir(dataset_path, manifest, deletion_file, deletions_dir, error)) {
        out_sorted_offsets.clear();
        return false;
    }
    return read_deletion_vector(deletions_dir, fragment_id, deletion_file, out_sorted_offsets, error);
}

namespace {

// The Arrow IPC stream writes into an io::OutputFile (a local file, or an object through the s3 sink).
ArrowErrorCode write_to_output(ArrowIpcOutputStream* stream, const void* buf, int64_t size, int64_t* written,
                               ArrowError* error) {
    auto* out = static_cast<io::OutputFile*>(stream->private_data);
    out->write(static_cast<const char*>(buf), static_cast<std::streamsize>(size));
    if (!*out) {
        *written = 0;
        if (error != nullptr) {
            ArrowErrorSet(error, "the output stream failed");
        }
        return EIO;
    }
    *written = size;
    return NANOARROW_OK;
}

// The output is owned by the caller; the stream only borrows it.
void release_output_stream(ArrowIpcOutputStream* stream) {
    stream->release = nullptr;
}

}  // namespace

bool write_deletion_file(const std::filesystem::path& dataset_path, std::uint64_t fragment_id,
                         std::uint64_t read_version, const std::vector<std::uint32_t>& deleted,
                         pb::DeletionFile& out, std::string& error) {
    error.clear();
    // Random as well as clock-based: writers in other processes name files in the same directory.
    static std::atomic<std::uint64_t> counter{0};
    // (Drawn from the entropy source each time: a seeded generator would be shared by forked processes.)
    std::random_device device;
    const std::uint64_t random = (static_cast<std::uint64_t>(device()) << 32U) ^ device();
    const std::uint64_t id =
        (static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count()) * 0x9E3779B97F4A7C15ULL) ^
        (counter.fetch_add(1) + 1U) ^ (static_cast<std::uint64_t>(fragment_id) << 40U) ^ random;
    const auto name = std::to_string(fragment_id) + "-" + std::to_string(read_version) + "-" +
                      std::to_string(id & 0x7FFFFFFFFFFFFFFFULL) + ".arrow";
    const auto path = dataset_path / "_deletions" / name;

    // One non-nullable uint32 column, "row_id": what Lance writes (and reads) as an ARROW_ARRAY
    // deletion file.
    ArrowSchema schema{};
    ArrowArray array{};
    ArrowArrayView view{};
    ArrowIpcOutputStream stream{};
    ArrowIpcWriter writer{};
    ArrowError aerr{};
    bool view_init = false;
    bool writer_init = false;
    auto cleanup = [&] {
        if (writer_init) {
            ArrowIpcWriterReset(&writer);
        } else if (stream.release != nullptr) {
            stream.release(&stream);
        }
        if (view_init) {
            ArrowArrayViewReset(&view);
        }
        if (array.release != nullptr) {
            array.release(&array);
        }
        if (schema.release != nullptr) {
            schema.release(&schema);
        }
    };
    ArrowSchemaInit(&schema);
    bool ok = ArrowSchemaSetTypeStruct(&schema, 1) == NANOARROW_OK &&
              ArrowSchemaSetType(schema.children[0], NANOARROW_TYPE_UINT32) == NANOARROW_OK &&
              ArrowSchemaSetName(schema.children[0], "row_id") == NANOARROW_OK;
    if (ok) {
        schema.children[0]->flags = 0;
        ok = ArrowArrayInitFromSchema(&array, &schema, &aerr) == NANOARROW_OK &&
             ArrowArrayStartAppending(&array) == NANOARROW_OK;
    }
    for (std::size_t i = 0; ok && i < deleted.size(); ++i) {
        ok = ArrowArrayAppendUInt(array.children[0], deleted[i]) == NANOARROW_OK;
    }
    if (ok) {
        array.length = static_cast<std::int64_t>(deleted.size());
        ok = ArrowArrayFinishBuildingDefault(&array, &aerr) == NANOARROW_OK &&
             ArrowArrayViewInitFromSchema(&view, &schema, &aerr) == NANOARROW_OK;
        view_init = ok;
        ok = ok && ArrowArrayViewSetArray(&view, &array, &aerr) == NANOARROW_OK;
    }
    std::unique_ptr<io::OutputFile> file;
    if (ok) {
        file = io::open_output(utf8::string_of(path), error);
        if (!file) {
            cleanup();
            return false;
        }
        stream.write = &write_to_output;
        stream.release = &release_output_stream;
        stream.private_data = file.get();
        ok = ArrowIpcWriterInit(&writer, &stream) == NANOARROW_OK;
        writer_init = ok;
    }
    ok = ok && ArrowIpcWriterStartFile(&writer, &aerr) == NANOARROW_OK &&
         ArrowIpcWriterWriteSchema(&writer, &schema, &aerr) == NANOARROW_OK &&
         ArrowIpcWriterWriteArrayView(&writer, &view, &aerr) == NANOARROW_OK &&
         ArrowIpcWriterFinalizeFile(&writer, &aerr) == NANOARROW_OK;
    cleanup();
    if (!ok) {
        error = aerr.message[0] != '\0' ? "failed to write the deletion file: " + std::string(aerr.message)
                                        : "failed to write the deletion file";
    } else if (!file->commit(error)) {
        ok = false;
    }
    if (!ok) {
        // Close the output before removing what it may have left (a local file; an object store has none).
        const bool opened = file != nullptr;
        file.reset();
        if (opened) {
            std::string ignored;
            io::remove_output(utf8::string_of(path), ignored);
        }
        return false;
    }
    work_stats::count_written_file(path);
    out = pb::DeletionFile{};
    out.present = true;
    out.file_type = 0;
    out.read_version = read_version;
    out.id = id & 0x7FFFFFFFFFFFFFFFULL;
    out.num_deleted_rows = deleted.size();
    return true;
}

}  // namespace nano_lance
