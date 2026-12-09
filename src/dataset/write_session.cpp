// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Yoav Bendor

#include "base/utf8_path.hpp"
#include "dataset/write_session.hpp"

#include "nanolance/byte_sink.hpp"

#include "nanolance/array_accessor.hpp"
#include "nanolance/blob_builder.hpp"
#include "nanolance/blob_v2_external.hpp"
#include "nanolance/data_file_writer.hpp"
#include "nanolance/manifest_reader.hpp"
#include "nanolance/manifest_writer.hpp"
#include "nanolance/schema_mapper.hpp"
#include "encoding/encoding_choice.hpp"
#include "arrow/arrow_views.hpp"

#include <nanoarrow/nanoarrow.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <charconv>
#include <cstdlib>
#include <system_error>
#include <cstring>
#include <functional>
#include <filesystem>
#include <optional>
#include <memory>
#include <random>
#include <chrono>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

namespace nano_lance {


struct WriteSession::State {
    std::filesystem::path dataset_path;
    int compression_level = 0;
    std::uint64_t pending_batches = 0;
    std::uint64_t pending_rows = 0;
    nano_lance::LanceSchemaMapping schema_mapping;
    std::vector<nano_lance::ColumnValues> column_values;
    /// The top-level lance.blob.v2 columns (their field ids, in schema order) and their rows.
    std::vector<std::int32_t> blob_ids;
    std::vector<nano_lance::ColumnValues> blob_column_values;
    /// write_dataset's blob_pack_file_size_threshold: over each blob field's own (0: the field's).
    std::uint64_t blob_pack_file_size = 0;
    bool ignore_nullability = false;
    bool blob_uri_dictionary = false;
    bool compression = false;
    // Structural (lossless) re-encodings — bitpacking, ConstantLayout, RLE, dictionary, dict-RLE — are
    // independent of zstd byte compression and on by default: they shrink files and usually speed up
    // writes, and stay stock-Lance-readable. `compression` (set_compression) now controls ONLY zstd.
    bool structural = true;
    /// Per-field encoding declarations (set_column_encoding): "plain"/"bitpack"/"bss-zstd"/"zstd".
    /// A declared column skips the commit-time detection scans entirely. Absent == "auto".
    std::map<std::string, std::string> column_encodings;
    /// Borrow the caller's fixed-width Arrow buffers until commit instead of copying (zero-copy
    /// ingest for single-batch columns; multi-batch columns silently fall back to copying).
    bool borrow_buffers = false;
    bool has_schema = false;
    /// After the first successful manifest write, further commits must pass `is_append=true`.
    bool append_only_commits = false;
    bool closed = false;
    /// Memory budget for rows buffered between commits (set_max_pending_bytes); 0 = unlimited. When
    /// a write_batch takes the buffered data to this size, the writer commits a fragment itself.
    std::uint64_t max_pending_bytes = 0;
    /// write_batch has committed at least once on its own: the caller's final commit is then an
    /// append whatever it says, and a no-op when nothing is left pending.
    bool flushed_by_budget = false;
    /// Staged mode (NanoLanceWriteOptions::stage_fragments): a commit writes its data file and stages
    /// the fragment; nano_lance_writer_finish publishes them all as one version.
    bool stage = false;
    /// A progress tracker's data-file events (writer_set_file_events): begin (0) when a file's first rows
    /// are buffered, its name chosen then; complete (2) once the file is written.
    std::function<void(int, const std::string&, std::uint64_t)> file_events;
    std::string open_file_name;
    std::vector<nano_lance::NewFragment> staged;
    nano_lance::LanceSchemaMapping staged_schema;  // the on-disk schema the staged files were written with
    /// The Arrow schema metadata of the first batch, recorded in the manifest.
    std::map<std::string, std::vector<std::uint8_t>> schema_metadata;
    /// Global buffers of the data file, after the schema's (nano_lance_writer_add_global_buffer).
    std::vector<std::vector<std::uint8_t>> global_buffers;
    /// Table config recorded when the commit creates the dataset (nano_lance_writer_set_initial_config).
    std::map<std::string, std::string> initial_config;
    /// Create the dataset with stable row ids (nano_lance_writer_set_stable_row_ids).
    bool stable_row_ids = false;
    /// Base paths a dataset created by this writer registers (nano_lance_writer_set_initial_bases).
    std::vector<nano_lance::BasePath> initial_bases;
    /// Where each new fragment goes, in turn (nano_lance_writer_set_fragment_targets); none: the data dir.
    struct FragmentTarget {
        std::filesystem::path dir;
        std::uint32_t base_id = 0;  // 0: the dataset itself
    };
    std::vector<FragmentTarget> fragment_targets;
    std::uint64_t fragments_written = 0;
    /// Recorded in the finishing commit's transaction file (nano_lance_writer_set_transaction_property).
    std::map<std::string, std::string> transaction_properties;
    /// Field ids of the schema taken from the first batch start here (writer_set_field_id_base): new
    /// columns for an existing dataset, numbered after its fields.
    std::int32_t field_id_base = 0;
};

namespace {

/// Reads the `lance-encoding:` knobs that move nanolance's structural choices, named as pylance names them:
/// rle-threshold, dict-divisor and dict-size-ratio. A value that does not parse keeps the default, as pylance
/// does. A dict-size-ratio outside (0, 1] is refused by name here (pylance panics on it). Returns false with
/// `error` set on a refusal.
bool read_encoding_options(const LanceField& field, encoding_choice::ColumnEncodingOptions& out, std::string& error) {
    if (const auto it = field.metadata.find("lance-encoding:rle-threshold"); it != field.metadata.end()) {
        char* end = nullptr;
        const double value = std::strtod(it->second.c_str(), &end);
        if (end != it->second.c_str() && *end == '\0' && std::isfinite(value) && value >= 0.0) {
            out.rle_set = true;
            out.rle_threshold = value;
        }
    }
    if (const auto it = field.metadata.find("lance-encoding:dict-divisor"); it != field.metadata.end()) {
        std::size_t value = 0;
        const auto [end, ec] = std::from_chars(it->second.data(), it->second.data() + it->second.size(), value);
        if (ec == std::errc{} && end == it->second.data() + it->second.size()) {
            out.dict_divisor = value;
        }
    }
    if (const auto it = field.metadata.find("lance-encoding:dict-size-ratio"); it != field.metadata.end()) {
        char* end = nullptr;
        const double value = std::strtod(it->second.c_str(), &end);
        if (end != it->second.c_str() && *end == '\0' && !std::isnan(value)) {
            if (!(value > 0.0 && value <= 1.0)) {
                error = "lance-encoding:dict-size-ratio " + it->second + " on column '" + field.name +
                        "' is not in (0, 1]";
                return false;
            }
            out.dict_size_ratio = value;
        }
    }
    if (const auto it = field.metadata.find("lance-encoding:dict-values-compression"); it != field.metadata.end()) {
        out.dict_values_compression = it->second;
    }
    if (const auto it = field.metadata.find("lance-encoding:dict-values-compression-level"); it != field.metadata.end()) {
        int level = 0;
        const auto [end, ec] = std::from_chars(it->second.data(), it->second.data() + it->second.size(), level);
        if (ec == std::errc{} && end == it->second.data() + it->second.size()) {
            out.dict_values_level = level;  // a non-number is accepted and ignored, as pylance does
        }
    }
    return true;
}

/// Bytes the writer is holding for rows not yet committed: the capacity of every buffer it owns,
/// plus borrowed caller buffers, which stay pinned until the commit.
std::uint64_t held_bytes(const WriteSession::State& state) {
    const auto column_bytes = [](const nano_lance::ColumnValues& cv) {
        std::uint64_t n = cv.fixed.capacity() + cv.fixed_borrowed_size + cv.variable.offsets.capacity() +
                          cv.variable.data.capacity() + cv.validity.capacity() + cv.item_validity.capacity() +
                          cv.blob_v2.packed_payload.capacity() +
                          cv.blob_v2.row_packed_sizes.capacity() * sizeof(std::uint32_t);
        for (const auto& layer : cv.layers) {
            n += layer.offsets.capacity() * sizeof(std::int64_t) + layer.validity.capacity();
        }
        for (const auto& uri : cv.blob_v2.uri_dictionary) {
            n += uri.capacity();
        }
        return n;
    };
    std::uint64_t total = 0;
    for (const auto& cv : state.blob_column_values) {
        total += column_bytes(cv);
    }
    for (const auto& cv : state.column_values) {
        total += column_bytes(cv);
    }
    return total;
}

std::size_t count_non_blob_physical_columns(const nano_lance::LanceSchemaMapping& mapping) {
    std::size_t count = 0;
    for (const auto& field : mapping.fields) {
        if (nano_lance::lance_field_is_physical(field) && !nano_lance::lance_field_is_blob_v2_part(mapping, field)) {
            ++count;
        }
    }
    return count;
}

/// Empty row buffers for the writer's schema: one per column, one per blob column.
void reset_column_values(WriteSession::State& state) {
    state.blob_ids = nano_lance::blob_v2_parent_ids(state.schema_mapping);
    state.blob_column_values.assign(state.blob_ids.size(), nano_lance::ColumnValues{});
    state.column_values.clear();
    state.column_values.resize(count_non_blob_physical_columns(state.schema_mapping));
}

/// A new data file's name, as Lance names its files (generate_random_filename): a random UUID v4, its
/// first 3 bytes as 24 binary digits, then the other 13 as 26 hex digits -- 50 characters, ".lance".
/// Random because writers in other processes add files to the same `data/` at the same time: a name
/// derived from what is already there (a counter) could be taken twice, and the second file would
/// overwrite one the first writer has committed.
/// The bits come from the system's entropy source on every call: a seeded generator would be
/// copied into each process a writer forks, and those would then all draw the same names.
std::string new_data_file_name() {
    std::random_device device;
    std::array<std::uint8_t, 16> uuid{};
    for (std::size_t i = 0; i < uuid.size(); i += 4) {
        const auto bits = static_cast<std::uint32_t>(device());
        for (std::size_t k = 0; k < 4; ++k) {
            uuid[i + k] = static_cast<std::uint8_t>(bits >> (8U * k));
        }
    }
    uuid[6] = static_cast<std::uint8_t>((uuid[6] & 0x0FU) | 0x40U);  // version 4
    uuid[8] = static_cast<std::uint8_t>((uuid[8] & 0x3FU) | 0x80U);  // RFC 4122 variant
    static constexpr char kHex[] = "0123456789abcdef";
    std::string name;
    name.reserve(56);
    for (std::size_t i = 0; i < 3; ++i) {
        for (int bit = 7; bit >= 0; --bit) {
            name += ((uuid[i] >> bit) & 1U) != 0U ? '1' : '0';
        }
    }
    for (std::size_t i = 3; i < uuid.size(); ++i) {
        name += kHex[uuid[i] >> 4U];
        name += kHex[uuid[i] & 0xFU];
    }
    return name + ".lance";
}


// ---- commit_pending, in steps ----

/// The field of `schema` with id `id`, or nullptr.
LanceField* field_by_id(LanceSchemaMapping& schema, std::int32_t id) {
    for (auto& field : schema.fields) {
        if (field.id == id) {
            return &field;
        }
    }
    return nullptr;
}

/// The caller's own `lance-encoding:compression` on field `id`, from the schema as given; nullptr if none.
const std::string* own_codec_of(const WriteSession::State& state, std::int32_t id) {
    for (const auto& original : state.schema_mapping.fields) {
        if (original.id == id) {
            const auto it = original.metadata.find("lance-encoding:compression");
            return it == original.metadata.end() ? nullptr : &it->second;
        }
    }
    return nullptr;
}

/// Refuses a commit the writer's state does not allow. Returns Ok, or the status with `error` set.
WriteStatus check_commit_state(const WriteSession::State& state, bool is_append, bool object_store,
                               std::string& error) {
    // A staged writer may commit a batch of no rows on purpose: a Lance file of a schema alone.
    if (state.pending_rows == 0 && !(state.stage && state.pending_batches != 0U)) {
        error = "no pending rows to commit";
        return WriteStatus::InvalidState;
    }
    if (state.append_only_commits && !is_append && !state.stage) {
        error = "commit requires is_append=true after the first manifest was written";
        return WriteStatus::InvalidState;
    }
    if (state.blob_uri_dictionary && is_append) {
        error = "blob URI dictionary mode does not support append commits";
        return WriteStatus::Unsupported;
    }
    std::error_code fs_error;
    if (is_append && !object_store && !std::filesystem::exists(state.dataset_path, fs_error)) {
        error = "append requested but dataset path does not exist";
        return WriteStatus::IoError;
    }
    if (!state.has_schema) {
        error = "no complete Arrow IPC batches were written";
        return WriteStatus::InvalidState;
    }
    return WriteStatus::Ok;
}

/// `_versions/` and `data/` under a new local dataset.
WriteStatus create_dataset_dirs(const std::filesystem::path& root, std::string& error) {
    std::error_code fs_error;
    std::filesystem::create_directories(root / "_versions", fs_error);
    if (fs_error) {
        error = "failed to create dataset version directory: " + fs_error.message();
        return WriteStatus::IoError;
    }
    std::filesystem::create_directories(root / "data", fs_error);
    if (fs_error) {
        error = "failed to create dataset data directory: " + fs_error.message();
        return WriteStatus::IoError;
    }
    return WriteStatus::Ok;
}

/// The blob v2 fields of the schema as written, each URI dictionary on its blob field (dictionary mode
/// only) so the reader can resolve each row's URI by index.
WriteStatus prepare_blob_schema(const WriteSession::State& state, LanceSchemaMapping& disk_schema,
                                std::string& error) {
    if (state.blob_ids.empty()) {
        return WriteStatus::Ok;
    }
    if (!finalize_blob_v2_schema_for_write(disk_schema, error)) {
        return WriteStatus::Unsupported;
    }
    for (std::size_t b = 0; state.blob_uri_dictionary && b < state.blob_ids.size(); ++b) {
        const auto& dictionary = state.blob_column_values[b].blob_v2.uri_dictionary;
        if (dictionary.empty()) {
            continue;
        }
        for (auto& field : disk_schema.fields) {
            if (field.id == state.blob_ids[b]) {
                field.metadata[kBlobV2UriDictMetadataKey] = blob_v2_serialize_uri_dictionary(dictionary);
            }
        }
    }
    return WriteStatus::Ok;
}

/// A column encoding the caller declared (set_column_encoding): checked against the column's type, so a
/// bad declaration fails the commit loudly instead of writing a broken file. "plain" adds no tags.
WriteStatus tag_declared_encoding(LanceField& field, const std::string& declared, bool compression,
                                  std::string& error) {
    if (declared == "plain") {
        return WriteStatus::Ok;  // no tags: flat/variable pages, no structural encoding, no zstd
    }
    if (declared == "bitpack") {
        if (!lance_logical_type_is_bitpackable_integer(field.logical_type)) {
            error = "column encoding 'bitpack' requires an integer column: " + field.name;
            return WriteStatus::InvalidArgument;
        }
        field.metadata["nanolance:packing"] = "bitpack";
        return WriteStatus::Ok;
    }
    if (declared == "bss-zstd") {
        if (field.logical_type != "float" && field.logical_type != "double") {
            error = "column encoding 'bss-zstd' requires a float/double column: " + field.name;
            return WriteStatus::InvalidArgument;
        }
        field.metadata["nanolance:packing"] = "bss-zstd";
        return WriteStatus::Ok;
    }
    // declared == "zstd"
    if (!lance_field_is_variable_width(field.logical_type)) {
        error = "column encoding 'zstd' requires a string/binary column: " + field.name;
        return WriteStatus::InvalidArgument;
    }
    if (compression) {
        field.metadata["lance-encoding:compression"] = "zstd";
    }
    return WriteStatus::Ok;
}

/// Tags every physical field for encoding. zstd (a real CPU-for-size tradeoff) is opt-in via
/// set_compression and applies to variable-width columns and, for float/double, as byte-stream-split +
/// zstd (splitting each value into its byte planes before compressing, as stock Lance does for these
/// types). Integer bitpacking is a structural, lossless re-encoding, on with the (default-on) structural
/// switch. Stock Lance reads the encoding from the data file's PageLayout; this metadata is nanolance's
/// own read-side signal and an inert write hint to Lance. Declared encodings override the automatic
/// tags and later skip the detection scans: the caller vouched for the column's shape.
WriteStatus tag_encodings(const WriteSession::State& state, LanceSchemaMapping& disk_schema, std::string& error) {
    for (auto& field : disk_schema.fields) {
        if (!lance_field_is_physical(field) || lance_extension_is_lance_owned(field.extension_name)) {
            continue;
        }
        const auto declared = state.column_encodings.find(field.name);
        if (declared != state.column_encodings.end()) {
            if (const auto rc = tag_declared_encoding(field, declared->second, state.compression, error);
                rc != WriteStatus::Ok) {
                return rc;
            }
        } else if (lance_field_is_variable_width(field.logical_type)) {
            if (state.compression) {
                field.metadata["lance-encoding:compression"] = "zstd";
            }
        } else if (state.structural && lance_logical_type_is_bitpackable_integer(field.logical_type)) {
            field.metadata["nanolance:packing"] = "bitpack";
        } else if (state.compression && (field.logical_type == "float" || field.logical_type == "double")) {
            field.metadata["nanolance:packing"] = "bss-zstd";
        }
    }
    return WriteStatus::Ok;
}

/// The pending column values in physical-field order: blob columns slot in where their fields are.
WriteStatus gather_commit_columns(WriteSession::State& state, const LanceSchemaMapping& disk_schema,
                                  std::vector<ColumnValues>& out, std::string& error) {
    if (state.blob_ids.empty()) {
        out = std::move(state.column_values);
        return WriteStatus::Ok;
    }
    const auto physical = lance_physical_fields(disk_schema);
    out.reserve(physical.size());
    std::size_t non_blob_index = 0;
    for (const auto* field : physical) {
        const auto blob = std::find(state.blob_ids.begin(), state.blob_ids.end(), field->id);
        if (blob != state.blob_ids.end()) {
            out.push_back(std::move(state.blob_column_values[static_cast<std::size_t>(blob - state.blob_ids.begin())]));
            continue;
        }
        if (non_blob_index >= state.column_values.size()) {
            error = "missing column values for physical field " + field->name;
            return WriteStatus::InvalidState;
        }
        out.push_back(state.column_values[non_blob_index++]);
    }
    if (out.size() != physical.size() || non_blob_index != state.column_values.size()) {
        error = "blob dataset physical column layout mismatch";
        return WriteStatus::InvalidState;
    }
    return WriteStatus::Ok;
}

/// Whether no structural encoding is chosen for this column.
bool structural_encoding_skipped(const WriteSession::State& state, const LanceField& field, const ColumnValues& cv) {
    if (lance_extension_is_lance_owned(field.extension_name)) {
        return true;
    }
    // A fixed_size_list stays flat. Every structural encoding here would describe a row as one wide
    // scalar -- Constant, RLE, a dictionary -- with no FixedSizeList wrapper, and Lance reads the list
    // type from exactly that wrapper. (A constant one is doubly out: Lance's inline constant value is for
    // types with no child data.)
    std::string element;
    std::uint64_t items = 0;
    if (lance_fixed_size_list_parts(field.logical_type, element, items)) {
        return true;
    }
    // A leaf under a list writes its own pages (repetition levels, items): no structural encoding applies
    // to it, and its values count items, not rows.
    if (cv.needs_nested_pages()) {
        return true;
    }
    // Declared columns (set_column_encoding) skip ALL detection scans -- the encoding was decided by the
    // caller; these scans are exactly the work the declaration saves.
    return state.column_encodings.find(field.name) != state.column_encodings.end();
}

/// Whether every row of the column holds one value, and that value. A fixed-width constant is stored
/// INLINE in the page descriptor, and Lance allows at most 32 bytes there (ConstantLayout.inline_value):
/// wider values -- a 200-byte fixed_size_binary, a vector -- stay on the flat path.
bool column_constant_value(const LanceField& field, ColumnValues& cv, std::vector<std::uint8_t>& value) {
    if (cv.kind == ColumnValues::Kind::VariableWidth) {
        return encoding_choice::variable_column_constant_value(cv, value);
    }
    if (cv.kind != ColumnValues::Kind::FixedWidth) {
        return false;
    }
    const auto bpv = lance_logical_type_value_bytes(field.logical_type);
    if (bpv == 0U || bpv > kMaxInlineConstantBytes || cv.fixed_size() < bpv || cv.fixed_size() % bpv != 0U) {
        return false;
    }
    // A buffer is all-one-value iff it equals itself shifted by one element, so ONE overlapped memcmp over
    // the whole column does it (memcmp only reads, so overlap is fine; a 1-row column compares 0 bytes and
    // is correctly constant).
    if (std::memcmp(cv.fixed_data(), cv.fixed_data() + bpv, cv.fixed_size() - bpv) != 0) {
        return false;
    }
    value.assign(cv.fixed_data(), cv.fixed_data() + bpv);
    return true;
}

/// A structural dictionary; the writer-wide zstd tag goes unless the column has its own codec.
void tag_dictionary(LanceField& field, bool own_codec) {
    field.metadata["nanolance:packing"] = "dict";
    if (!own_codec) {
        field.metadata.erase("lance-encoding:compression");
    }
}

/// A 128-bit column -- decimal128, fixed_size_binary(16) -- is dictionary-encoded as Lance 12 does it (its
/// dictionary_encode takes 64- and 128-bit values): the same decision at 16 bytes an entry, the dictionary
/// stored by the general codec (W1p, 128-bit). Its own lance-encoding:compression keeps the codec's layout.
bool is_wide_dictionary_candidate(const LanceField& field, const ColumnValues& cv) {
    return cv.kind == ColumnValues::Kind::FixedWidth && lance_logical_type_value_bytes(field.logical_type) == 16U &&
           (field.logical_type.rfind("decimal:128:", 0) == 0 || field.logical_type == "fixed_size_binary:16");
}

void choose_wide_dictionary(LanceField& field, ColumnValues& cv,
                            const encoding_choice::ColumnEncodingOptions& options, bool own_codec) {
    if (own_codec && cv.null_count != 0U) {
        return;  // under its own codec only without nulls, as the 64-bit columns (W1r)
    }
    if (encoding_choice::fixed_column_dict_beneficial(cv, options, 16U)) {
        tag_dictionary(field, own_codec);
    }
}

/// Integers, and floats on their raw bits (W1s: pylance dictionary-encodes, RLEs and bitpacks float
/// columns with the integer rules). A 64-bit dictionary (W1p) is decided before RLE, as pylance does: a
/// dictionary column's indices are RLE'd when they have runs (W1p2, in fixed_column_dict_beneficial). A
/// column with its own lance-encoding:compression is still a dictionary when one pays (W1r), its indices
/// in the codec's layout; without one it keeps the codec's layout. Nullable ones keep the codec's layout
/// for now, and a float with the writer-wide bss-zstd keeps that.
/// Whether a float column keeps the layout it already has: the writer-wide bss-zstd, or its own codec's
/// (a dictionary under its own codec is for 64-bit columns without nulls only).
bool float_keeps_layout(const LanceField& field, const ColumnValues& cv, std::size_t bpv, bool own_codec) {
    const auto tag = field.metadata.find("nanolance:packing");
    const bool bss_tagged = tag != field.metadata.end() && tag->second == "bss-zstd";
    return bss_tagged || (own_codec && (bpv != 8U || cv.null_count != 0U));
}

/// Bitpacking where it beats flat pages. A float is bitpacked only where the integer estimate beats raw
/// (sign bit clear: uniform [0, 1) values, 63 bits); signed floats stay flat, as in Lance's estimate.
/// Incompressible integers (hashes, ids, random keys) lose their bitpack tag and write flat pages, which
/// is both smaller and cheaper to read.
void choose_bitpack_or_flat(LanceField& field, ColumnValues& cv, std::size_t bpv, bool is_float) {
    const bool bitpack_pays = encoding_choice::bitpack_beats_flat(cv, bpv);
    if (is_float) {
        if (bitpack_pays) {
            field.metadata["nanolance:packing"] = "bitpack";
        }
    } else if (!bitpack_pays) {
        field.metadata.erase("nanolance:packing");
    }
}

void choose_fixed_numeric(LanceField& field, ColumnValues& cv,
                          const encoding_choice::ColumnEncodingOptions& options, bool own_codec) {
    const auto bpv = lance_logical_type_value_bytes(field.logical_type);
    const bool is_float = lance_logical_type_is_float(field.logical_type);
    if (is_float && float_keeps_layout(field, cv, bpv, own_codec)) {
        return;
    }
    const bool dict_allowed = !own_codec || cv.null_count == 0U;
    if (bpv == 8U && dict_allowed && encoding_choice::fixed_column_dict_beneficial(cv, options)) {
        tag_dictionary(field, own_codec);
        return;
    }
    if (is_float && own_codec) {
        return;  // no dictionary: the codec's layout, as before
    }
    // Run-length encoding beats bitpacking when there are long runs.
    if (encoding_choice::fixed_column_rle_plan(cv, bpv, options)) {
        field.metadata["nanolance:packing"] = "rle";
        return;
    }
    choose_bitpack_or_flat(field, cv, bpv, is_float);
}

/// Strings and binaries: dictionary + RLE'd indices for low-cardinality runs, a dictionary for scattered
/// low-cardinality values, else FSST for strings (the data file writer still writes plain pages where it
/// does not pay). Under its own lance-encoding:compression a column with runs is a dictionary too, its
/// indices in the codec's layout, not RLE, as pylance writes it (W1r). The writer-wide compression flag
/// tagged every string column zstd; a dictionary replaces that tag by the caller's own codec, or drops it.
void choose_variable(LanceField& field, ColumnValues& cv, const encoding_choice::ColumnEncodingOptions& options,
                     const std::string* own_codec) {
    if (own_codec == nullptr && encoding_choice::variable_column_dict_rle_beneficial(cv, options)) {
        field.metadata["nanolance:packing"] = "dict-rle";
        field.metadata.erase("lance-encoding:compression");
        return;
    }
    if (encoding_choice::variable_column_dict_beneficial(cv, options) ||
        (own_codec != nullptr && encoding_choice::variable_column_dict_rle_beneficial(cv, options))) {
        field.metadata["nanolance:packing"] = "dict";
        if (own_codec != nullptr) {
            field.metadata["lance-encoding:compression"] = *own_codec;
        } else {
            field.metadata.erase("lance-encoding:compression");
        }
        return;
    }
    if (field.logical_type == "utf8" || field.logical_type == "large_utf8") {
        field.metadata["nanolance:packing"] = "fsst";
    }
}

/// One column's structural encoding: constant (ConstantLayout, the value inline in the page descriptor,
/// zero data bytes; overrides the bitpack tag), dictionary, RLE, bitpacking or FSST. These are structural
/// encodings, independent of zstd.
void choose_column_encoding(const WriteSession::State& state, LanceField& field, ColumnValues& cv,
                            const encoding_choice::ColumnEncodingOptions& options) {
    if (std::vector<std::uint8_t> value; column_constant_value(field, cv, value)) {
        field.metadata["nanolance:packing"] = "constant";
        field.metadata["nanolance:const-value"] = std::string(value.begin(), value.end());
        return;
    }
    const std::string* own_codec = own_codec_of(state, field.id);
    if (is_wide_dictionary_candidate(field, cv)) {
        choose_wide_dictionary(field, cv, options, own_codec != nullptr);
    } else if (cv.kind == ColumnValues::Kind::FixedWidth &&
               (lance_logical_type_is_bitpackable_integer(field.logical_type) ||
                lance_logical_type_is_float(field.logical_type))) {
        choose_fixed_numeric(field, cv, options, own_codec != nullptr);
    } else if (cv.kind == ColumnValues::Kind::VariableWidth) {
        choose_variable(field, cv, options, own_codec);
    }
}

/// The structural encodings, chosen from the data when the structural switch is on.
WriteStatus choose_structural_encodings(const WriteSession::State& state, LanceSchemaMapping& disk_schema,
                                        std::vector<ColumnValues>& columns, std::string& error) {
    if (!state.structural) {
        return WriteStatus::Ok;
    }
    const auto physical = lance_physical_fields(disk_schema);
    for (std::size_t i = 0; i < physical.size() && i < columns.size(); ++i) {
        encoding_choice::ColumnEncodingOptions options;
        if (!read_encoding_options(*physical[i], options, error)) {
            return WriteStatus::InvalidArgument;
        }
        if (structural_encoding_skipped(state, *physical[i], columns[i])) {
            continue;
        }
        if (auto* field = field_by_id(disk_schema, physical[i]->id); field != nullptr) {
            choose_column_encoding(state, *field, columns[i], options);
        }
    }
    return WriteStatus::Ok;
}

/// Writes the pending rows as one data file, then stages it or commits it as a new version.
WriteStatus write_pending_fragment(WriteSession::State& state, const LanceSchemaMapping& disk_schema,
                                   const std::vector<ColumnValues>& columns, bool is_append, std::string& error) {
    DataFileResult data_file;
    // A file a progress tracker began keeps its name.
    const auto data_file_name = state.open_file_name.empty() ? new_data_file_name() : state.open_file_name;
    state.open_file_name.clear();
    LanceFileExtras file_extras;
    file_extras.blob_pack_file_size = state.blob_pack_file_size;
    file_extras.schema_metadata = state.schema_metadata;  // Lance writes it into every data file
    file_extras.global_buffers = state.global_buffers;
    std::optional<std::uint32_t> base_id;
    if (!state.fragment_targets.empty()) {
        const auto& target = state.fragment_targets[state.fragments_written % state.fragment_targets.size()];
        file_extras.path = target.dir / data_file_name;
        if (target.base_id != 0U) {
            base_id = target.base_id;
        }
    }
    state.fragments_written++;
    // A memory budget means resident bytes matter more than speed: stream each column to the file.
    if (!write_lance_data_file(state.dataset_path, data_file_name, disk_schema, columns, state.pending_rows,
                               state.compression_level, state.compression, data_file, error,
                               state.max_pending_bytes == 0U, &file_extras)) {
        return WriteStatus::IoError;
    }
    if (state.stage) {
        state.staged.push_back(NewFragment{data_file, state.pending_rows, base_id});
        state.staged_schema = disk_schema;
        if (state.file_events) {
            state.file_events(2, data_file_name, state.pending_rows);
        }
        return WriteStatus::Ok;
    }
    std::uint64_t version = 0;
    CommitExtras extras;
    extras.schema_metadata = is_append ? nullptr : &state.schema_metadata;
    extras.stable_row_ids = state.stable_row_ids;
    extras.initial_bases = state.initial_bases.empty() ? nullptr : &state.initial_bases;
    if (!commit_dataset_version(state.dataset_path, disk_schema, {NewFragment{data_file, state.pending_rows, base_id}},
                                is_append ? CommitMode::Append : CommitMode::Overwrite, version, error, extras)) {
        return WriteStatus::IoError;
    }
    state.append_only_commits = true;
    return WriteStatus::Ok;
}

}  // namespace

WriteSession::WriteSession() = default;
WriteSession::~WriteSession() = default;

WriteStatus WriteSession::open(const std::string& path, const WriteOptions& opts) {
    error_.clear();

    if (path.empty()) {
        return fail(WriteStatus::InvalidArgument, "dataset path must not be empty");
    }
    // Local paths and registered object stores (s3://); any other URI would become a local directory
    // named after its scheme.
    if (path.find("://") != std::string::npos && !io::is_object_store_output(path)) {
        return fail(WriteStatus::Unsupported,
                         std::string("writes to this kind of URI are not supported (local paths and s3:// only): ") +
                             path);
    }
    if (opts.compression_level < 0 || opts.compression_level > 22) {
        return fail(WriteStatus::InvalidArgument, "zstd compression level must be in range 0..22");
    }
    if (opts.append && opts.blob_uri_dictionary) {
        // Same refusal, same code, as set_blob_uri_dictionary on an append writer.
        return fail(WriteStatus::Unsupported,
                         "blob URI dictionary mode is not supported for append datasets");
    }
    if (opts.max_pending_bytes != 0U && opts.blob_uri_dictionary) {
        // Every flush after the first is an append, which dictionary mode cannot do.
        return fail(WriteStatus::Unsupported,
                         "blob URI dictionary mode cannot be combined with max_pending_bytes");
    }

    auto state = std::make_unique<State>();
    state->dataset_path = path;
    state->compression_level = opts.compression_level;
    state->compression = opts.compression;
    state->structural = !opts.disable_structural_encoding;
    state->blob_uri_dictionary = opts.blob_uri_dictionary;
    state->borrow_buffers = opts.borrow_buffers;
    state->append_only_commits = opts.append;
    state->max_pending_bytes = opts.max_pending_bytes;
    state->stage = opts.stage_fragments;

    for (const auto& [field_name, encoding] : opts.column_encodings) {
        if (field_name.empty()) {
            return fail(WriteStatus::InvalidArgument, "field name must not be empty");
        }
        const std::string& enc = encoding;
        if (enc == "auto") {
            state->column_encodings.erase(field_name);
        } else if (enc == "plain" || enc == "bitpack" || enc == "bss-zstd" || enc == "zstd") {
            state->column_encodings[field_name] = enc;
        } else {
            return fail(WriteStatus::InvalidArgument,
                             "unknown column encoding (expected auto/plain/bitpack/bss-zstd/zstd): " + enc);
        }
    }

    if (opts.append) {
        std::error_code ec;
        // An object store has no directories: loading the latest manifest below checks it there.
        if (!io::is_object_store_output(utf8::string_of(state->dataset_path)) &&
            !std::filesystem::exists(state->dataset_path / "_versions", ec)) {
            return fail(WriteStatus::IoError, "init_append requires an existing dataset with _versions");
        }

        pb::Manifest manifest{};
        std::uint64_t manifest_version = 0;
        std::string load_error;
        if (!load_latest_manifest(state->dataset_path, manifest, manifest_version, load_error)) {
            return fail(WriteStatus::IoError, load_error);
        }
        // Refused here, before any data file is written (pylance leaves no file behind either).
        if (!check_manifest_writable(manifest, WriteKind::Insert, load_error)) {
            return fail(WriteStatus::Unsupported, load_error);
        }
        if (!lance_schema_mapping_from_manifest(manifest, state->schema_mapping, load_error)) {
            return fail(WriteStatus::Unsupported, load_error);
        }
        // The new fragment is one file with every column, whatever files the latest fragment has.
        renumber_columns_for_one_file(state->schema_mapping);

        reset_column_values(*state);
        state->has_schema = true;
    }

    state_ = std::move(state);
    return WriteStatus::Ok;
}

WriteStatus WriteSession::set_ignore_nullability(bool ignore_nullability) {
    auto* state = state_.get();
    if (state->pending_batches != 0 || state->pending_rows != 0) {
        return fail(WriteStatus::InvalidState, "ignore-nullability must be set before writing batches");
    }
    state->ignore_nullability = ignore_nullability;
    error_.clear();
    return WriteStatus::Ok;
}

WriteStatus WriteSession::set_blob_uri_dictionary(bool enable) {
    auto* state = state_.get();
    if (state->pending_batches != 0 || state->pending_rows != 0) {
        return fail(WriteStatus::InvalidState, "blob URI dictionary must be set before writing batches");
    }
    if (enable && state->append_only_commits) {
        return fail(WriteStatus::Unsupported, "blob URI dictionary mode is not supported for append datasets");
    }
    if (enable && state->max_pending_bytes != 0U) {
        return fail(WriteStatus::Unsupported,
                         "blob URI dictionary mode cannot be combined with max_pending_bytes");
    }
    state->blob_uri_dictionary = enable;
    error_.clear();
    return WriteStatus::Ok;
}

WriteStatus WriteSession::set_compression(bool enable) {
    auto* state = state_.get();
    if (state->pending_batches != 0 || state->pending_rows != 0) {
        return fail(WriteStatus::InvalidState, "compression must be set before writing batches");
    }
    state->compression = enable;
    error_.clear();
    return WriteStatus::Ok;
}

WriteStatus WriteSession::set_structural_encoding(bool enable) {
    auto* state = state_.get();
    if (state->pending_batches != 0 || state->pending_rows != 0) {
        return fail(WriteStatus::InvalidState,
                         "structural encoding must be set before writing batches");
    }
    state->structural = enable;
    error_.clear();
    return WriteStatus::Ok;
}

WriteStatus WriteSession::set_column_encoding(const char* field_name,
                                          const char* encoding) {
    auto* state = state_.get();
    if (state->pending_batches != 0 || state->pending_rows != 0) {
        return fail(WriteStatus::InvalidState,
                         "column encodings must be set before writing batches");
    }
    if (field_name == nullptr || field_name[0] == '\0') {
        return fail(WriteStatus::InvalidArgument, "field name must not be empty");
    }
    const std::string enc = encoding != nullptr ? encoding : "";
    if (enc == "auto") {
        state->column_encodings.erase(field_name);
    } else if (enc == "plain" || enc == "bitpack" || enc == "bss-zstd" || enc == "zstd") {
        state->column_encodings[field_name] = enc;
    } else {
        return fail(WriteStatus::InvalidArgument,
                         "unknown column encoding (expected auto/plain/bitpack/bss-zstd/zstd): " + enc);
    }
    error_.clear();
    return WriteStatus::Ok;
}

WriteStatus WriteSession::set_max_pending_bytes(uint64_t max_pending_bytes) {
    auto* state = state_.get();
    if (max_pending_bytes != 0U && state->blob_uri_dictionary) {
        return fail(WriteStatus::Unsupported,
                         "blob URI dictionary mode cannot be combined with max_pending_bytes");
    }
    state->max_pending_bytes = max_pending_bytes;
    error_.clear();
    return WriteStatus::Ok;
}

WriteStatus WriteSession::set_borrow_buffers(bool enable) {
    auto* state = state_.get();
    if (state->pending_batches != 0 || state->pending_rows != 0) {
        return fail(WriteStatus::InvalidState,
                         "borrow_buffers must be set before writing batches");
    }
    state->borrow_buffers = enable;
    error_.clear();
    return WriteStatus::Ok;
}

WriteStatus WriteSession::write_batch(struct ArrowArray* batch, struct ArrowSchema* schema) {
    auto* state = state_.get();
    if (state->closed) {
        return fail(WriteStatus::InvalidState, "writer is already closed");
    }
    if (batch == nullptr || schema == nullptr) {
        return fail(WriteStatus::InvalidArgument, "batch and schema must not be null");
    }
    if (batch->length < 0) {
        return fail(WriteStatus::InvalidArgument, "batch length must not be negative");
    }

    // Utf8View and BinaryView columns are written as string and binary, as pylance writes them. A batch without a
    // view column is not touched.
    std::string error;
    arrow_views::ViewlessBatch viewless;
    if (arrow_views::has_view_types(*schema)) {
        if (!viewless.convert(*schema, *batch, error)) {
            return fail(WriteStatus::Unsupported, error);
        }
        batch = viewless.array();
        schema = viewless.schema();
    }

    LanceSchemaMapping batch_mapping;
    if (!map_arrow_schema(*schema, batch_mapping, error, state->ignore_nullability) ||
        !refuse_unwritten_nested_dictionaries(batch_mapping, error) ||
        !refuse_unwritten_under_fixed_size_list(batch_mapping, error)) {
        return fail(WriteStatus::Unsupported, error);
    }
    // A struct marked `lance-encoding:packed` is read as one packed column (Lance 2.1+), but this writer
    // writes its children as ordinary columns. Writing the marker over them would make another reader decode
    // them as one packed column, so the marker is refused here rather than written.
    for (const auto& f : batch_mapping.fields) {
        const auto packed = f.metadata.find("lance-encoding:packed");
        if (f.logical_type == "struct" && packed != f.metadata.end() && packed->second != "false" &&
            packed->second != "0" && f.metadata.count("lance-encoding:blob") == 0U) {
            return fail(WriteStatus::Unsupported,
                        "column '" + f.name + "': a packed struct is read but not written yet");
        }
    }

    if (!state->has_schema) {
        ArrowMetadataReader reader;
        if (schema->metadata != nullptr && ArrowMetadataReaderInit(&reader, schema->metadata) == NANOARROW_OK) {
            ArrowStringView key;
            ArrowStringView value;
            while (reader.remaining_keys > 0 && ArrowMetadataReaderRead(&reader, &key, &value) == NANOARROW_OK) {
                const auto* bytes = reinterpret_cast<const std::uint8_t*>(value.data);
                state->schema_metadata[std::string(key.data, static_cast<std::size_t>(key.size_bytes))] =
                    std::vector<std::uint8_t>(bytes, bytes + value.size_bytes);
            }
        }
    }
    if (!state->has_schema) {
        state->schema_mapping = std::move(batch_mapping);
        if (state->field_id_base != 0) {
            for (auto& f : state->schema_mapping.fields) {
                f.id += state->field_id_base;
                if (f.parent_id >= 0) {
                    f.parent_id += state->field_id_base;
                }
            }
        }
        reset_column_values(*state);
        state->has_schema = true;
    } else if (!schema_mappings_equivalent(state->schema_mapping, batch_mapping)) {
        // `state->schema_mapping` is the ingest-shape mapping captured on the first batch; compare the
        // new batch's ingest mapping directly. (Finalization to the packed blob layout happens at commit,
        // not here — finalizing only the candidate made every 2nd+ blob batch look like a schema change.)
        return fail(WriteStatus::Unsupported,
                         "all batches in a writer session must share one schema (locked by the first "
                         "batch); " +
                             describe_schema_mapping_mismatch(state->schema_mapping,
                                                                          batch_mapping));
    }

    if (!append_batch_column_values(*batch,
                                                state->schema_mapping,
                                                state->column_values,
                                                error,
                                                !state->blob_ids.empty(),
                                                state->borrow_buffers)) {
        return fail(WriteStatus::Unsupported, error);
    }
    for (std::size_t b = 0; b < state->blob_ids.size(); ++b) {
        const LanceField* blob_field = nullptr;
        for (const auto& f : state->schema_mapping.fields) {
            blob_field = f.id == state->blob_ids[b] ? &f : blob_field;
        }
        if (blob_field == nullptr ||
            !append_blob_v2_batch_column_values(*batch,
                                                            state->schema_mapping,
                                                            *blob_field,
                                                            state->blob_uri_dictionary,
                                                            state->blob_column_values[b],
                                                            error)) {
            return fail(WriteStatus::Unsupported, error.empty() ? "blob column not found" : error);
        }
    }

    if (state->file_events && state->pending_rows == 0 && batch->length > 0) {
        state->open_file_name = new_data_file_name();
        state->file_events(0, state->open_file_name, 0);
    }
    ++state->pending_batches;
    state->pending_rows += static_cast<std::uint64_t>(batch->length);
    if (state->max_pending_bytes != 0U && state->pending_rows != 0U &&
        held_bytes(*state) >= state->max_pending_bytes) {
        // Over budget: write what is buffered as a fragment now and free it. The first flush of a
        // create-mode writer creates the dataset; every later one appends.
        const auto rc = commit_pending(state->append_only_commits);
        if (rc != WriteStatus::Ok) {
            return rc;
        }
        state->flushed_by_budget = true;
    }
    error_.clear();
    return WriteStatus::Ok;
}

WriteStatus WriteSession::commit(bool is_append) {
    auto* state = state_.get();
    if (state->closed) {
        return fail(WriteStatus::InvalidState, "writer is already closed");
    }
    if (state->flushed_by_budget) {
        // write_batch already committed on its own (max_pending_bytes): the dataset exists, so this
        // commit appends -- the caller wrote the same code it would without a budget -- and with
        // nothing left pending there is nothing to do.
        if (state->pending_rows == 0) {
            error_.clear();
            return WriteStatus::Ok;
        }
        is_append = true;
    }
    return commit_pending(is_append);
}

WriteStatus WriteSession::commit_pending(bool is_append) {
    auto* state = state_.get();
    const bool object_store = io::is_object_store_output(utf8::string_of(state->dataset_path));
    std::string writer_error;
    auto rc = check_commit_state(*state, is_append, object_store, writer_error);
    if (rc == WriteStatus::Ok && !is_append && !object_store) {
        rc = create_dataset_dirs(state->dataset_path, writer_error);
    }
    if (rc != WriteStatus::Ok) {
        return fail(rc, writer_error);
    }
    LanceSchemaMapping disk_schema = state->schema_mapping;
    std::vector<ColumnValues> commit_columns;
    rc = prepare_blob_schema(*state, disk_schema, writer_error);
    if (rc == WriteStatus::Ok) {
        rc = tag_encodings(*state, disk_schema, writer_error);
    }
    if (rc == WriteStatus::Ok) {
        rc = gather_commit_columns(*state, disk_schema, commit_columns, writer_error);
    }
    if (rc == WriteStatus::Ok) {
        rc = choose_structural_encodings(*state, disk_schema, commit_columns, writer_error);
    }
    if (rc == WriteStatus::Ok) {
        rc = write_pending_fragment(*state, disk_schema, commit_columns, is_append, writer_error);
    }
    if (rc != WriteStatus::Ok) {
        return fail(rc, writer_error);
    }
    state->pending_batches = 0;
    state->pending_rows = 0;
    reset_column_values(*state);
    error_.clear();
    return WriteStatus::Ok;
}

WriteStatus WriteSession::finish(int mode, uint64_t* version_out) {
    auto* state = state_.get();
    if (state->closed) {
        return fail(WriteStatus::InvalidState, "writer is already closed");
    }
    if (!state->stage) {
        return fail(WriteStatus::InvalidState, "finish needs a writer opened with stage_fragments");
    }
    CommitMode commit_mode;
    switch (mode) {
        case kCommitCreate: commit_mode = CommitMode::Create; break;
        case kCommitAppend: commit_mode = CommitMode::Append; break;
        case kCommitOverwrite: commit_mode = CommitMode::Overwrite; break;
        case kCommitCreateOrAppend: commit_mode = CommitMode::CreateOrAppend; break;
        default: return fail(WriteStatus::InvalidArgument, "unknown commit mode");
    }
    std::error_code ec;
    std::string error;
    if (commit_mode == CommitMode::Create &&
        highest_manifest_version(state->dataset_path, error) != 0U) {
        return fail(WriteStatus::InvalidState,
                         "Dataset already exists: " + state->dataset_path.string());
    }
    if (state->pending_rows != 0U) {
        const auto rc = commit_pending(commit_mode == CommitMode::Append);
        if (rc != WriteStatus::Ok) {
            return rc;
        }
    }
    if (!state->has_schema) {
        return fail(WriteStatus::InvalidState, "no schema: write at least one batch");
    }
    const auto& mapping = state->staged.empty() ? state->schema_mapping : state->staged_schema;
    std::uint64_t version = 0;
    CommitExtras extras;
    extras.schema_metadata = commit_mode == CommitMode::Append ? nullptr : &state->schema_metadata;
    extras.initial_config = state->initial_config;
    extras.transaction_properties = state->transaction_properties;
    extras.stable_row_ids = state->stable_row_ids;
    extras.initial_bases = state->initial_bases.empty() ? nullptr : &state->initial_bases;
    if (!io::is_object_store_output(utf8::string_of(state->dataset_path))) {
        std::filesystem::create_directories(state->dataset_path / "data", ec);
    }
    if (!commit_dataset_version(state->dataset_path, mapping, state->staged, commit_mode, version, error,
                                            extras)) {
        return fail(WriteStatus::IoError, error);
    }
    state->staged.clear();
    if (version_out != nullptr) {
        *version_out = version;
    }
    error_.clear();
    return WriteStatus::Ok;
}

WriteStatus WriteSession::set_initial_config(const char* key, const char* value) {
    auto* state = state_.get();
    if (key == nullptr || value == nullptr || key[0] == '\0') {
        return fail(WriteStatus::InvalidArgument, "config key and value are required");
    }
    state->initial_config[key] = value;
    error_.clear();
    return WriteStatus::Ok;
}

WriteStatus WriteSession::add_global_buffer(const uint8_t* data, size_t size) {
    auto* state = state_.get();
    if (data == nullptr && size != 0U) {
        return fail(WriteStatus::InvalidArgument, "a global buffer needs its bytes");
    }
    state->global_buffers.emplace_back(data, data + size);
    error_.clear();
    return WriteStatus::Ok;
}

WriteStatus WriteSession::set_schema_metadata_entry(const char* key, const uint8_t* value,
                                                size_t size) {
    auto* state = state_.get();
    if (key == nullptr || key[0] == '\0' || (value == nullptr && size != 0U)) {
        return fail(WriteStatus::InvalidArgument, "schema metadata needs a key and a value");
    }
    state->schema_metadata[key] = std::vector<std::uint8_t>(value, value + size);
    error_.clear();
    return WriteStatus::Ok;
}

WriteStatus WriteSession::set_stable_row_ids(int enable) {
    auto* state = state_.get();
    state->stable_row_ids = enable != 0;
    error_.clear();
    return WriteStatus::Ok;
}

WriteStatus WriteSession::set_initial_bases(size_t count, const char* const* paths,
                                        const char* const* names, const int* is_dataset_root) {
    auto* state = state_.get();
    if (count > 0 && paths == nullptr) {
        return fail(WriteStatus::InvalidArgument, "base paths are required");
    }
    std::vector<BasePath> bases;
    for (size_t i = 0; i < count; ++i) {
        if (paths[i] == nullptr || paths[i][0] == '\0') {
            return fail(WriteStatus::InvalidArgument, "a base path is empty");
        }
        BasePath base;
        base.id = static_cast<std::uint32_t>(i + 1U);
        base.path = paths[i];
        if (names != nullptr && names[i] != nullptr) {
            base.name = names[i];
            base.has_name = true;
        }
        base.is_dataset_root = is_dataset_root != nullptr && is_dataset_root[i] != 0;
        bases.push_back(std::move(base));
    }
    state->initial_bases = std::move(bases);
    error_.clear();
    return WriteStatus::Ok;
}

WriteStatus WriteSession::set_fragment_targets(size_t count, const char* const* dirs,
                                           const uint32_t* base_ids) {
    auto* state = state_.get();
    if (count > 0 && (dirs == nullptr || base_ids == nullptr)) {
        return fail(WriteStatus::InvalidArgument, "fragment targets need directories and base ids");
    }
    std::vector<State::FragmentTarget> targets;
    for (size_t i = 0; i < count; ++i) {
        if (dirs[i] == nullptr || dirs[i][0] == '\0') {
            return fail(WriteStatus::InvalidArgument, "a fragment target directory is empty");
        }
        targets.push_back(State::FragmentTarget{utf8::from_utf8(dirs[i]), base_ids[i]});
    }
    state->fragment_targets = std::move(targets);
    error_.clear();
    return WriteStatus::Ok;
}

WriteStatus WriteSession::set_blob_pack_file_size(uint64_t bytes) {
    auto* state = state_.get();
    state->blob_pack_file_size = bytes;
    error_.clear();
    return WriteStatus::Ok;
}

WriteStatus WriteSession::set_transaction_property(const char* key, const char* value) {
    auto* state = state_.get();
    if (key == nullptr || value == nullptr) {
        return fail(WriteStatus::InvalidArgument, "property key and value are required");
    }
    state->transaction_properties[key] = value;
    error_.clear();
    return WriteStatus::Ok;
}

std::uint64_t WriteSession::pending_batches() const {
    return state_ == nullptr ? 0U : state_->pending_batches;
}

std::uint64_t WriteSession::pending_rows() const {
    return state_ == nullptr ? 0U : state_->pending_rows;
}

std::uint64_t WriteSession::pending_bytes() const {
    return state_ == nullptr ? 0U : held_bytes(*state_);
}

bool WriteSession::set_field_id_base(std::int32_t first_id, std::string& error) {
    auto* state = state_.get();
    if (state == nullptr || state->has_schema) {
        error = "the field id base must be set on a new writer before its first batch";
        return false;
    }
    state->field_id_base = first_id;
    return true;
}

bool WriteSession::project_append(const std::vector<std::string>& keep, std::string& error) {
    auto* state = state_.get();
    if (state == nullptr || !state->append_only_commits || !state->has_schema || state->pending_batches != 0U ||
        !state->staged.empty()) {
        error = "only a new append writer can write part of the schema";
        return false;
    }
    // A field is kept when its top-level ancestor is; parents come before their children.
    std::map<std::int32_t, bool> kept;
    LanceSchemaMapping projected;
    for (const auto& f : state->schema_mapping.fields) {
        const bool keep_it = f.parent_id < 0 ? std::find(keep.begin(), keep.end(), f.name) != keep.end()
                                             : kept[f.parent_id];
        kept[f.id] = keep_it;
        if (keep_it) {
            projected.fields.push_back(f);
        }
    }
    for (const auto& name : keep) {
        const bool found = std::any_of(projected.fields.begin(), projected.fields.end(), [&](const LanceField& f) {
            return f.parent_id < 0 && f.name == name;
        });
        if (!found) {
            error = "no column '" + name + "' in the dataset";
            return false;
        }
    }
    renumber_columns_for_one_file(projected);
    state->schema_mapping = std::move(projected);
    reset_column_values(*state);
    return true;
}

bool WriteSession::set_file_events(std::function<void(int, const std::string&, std::uint64_t)> events,
                            std::string& error) {
    auto* state = state_.get();
    if (state == nullptr || !state->stage) {
        error = "not a staged writer";
        return false;
    }
    state->file_events = std::move(events);
    return true;
}

bool WriteSession::take_staged(std::vector<NewFragment>& out, LanceSchemaMapping& mapping,
                        std::string& error, bool keep_empty) {
    auto* state = state_.get();
    if (state == nullptr || !state->stage) {
        error = "not a staged writer";
        return false;
    }
    if (state->pending_rows != 0U || (keep_empty && state->pending_batches != 0U)) {
        if (commit_pending(state->append_only_commits) != WriteStatus::Ok) {
            error = error_;
            return false;
        }
    }
    out = std::move(state->staged);
    state->staged.clear();
    mapping = out.empty() ? state->schema_mapping : state->staged_schema;
    return true;
}

}  // namespace nano_lance
