// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Yoav Bendor
//
// Dataset changes (dataset_ops.hpp), each one version: read what the change needs through the scan
// machinery (filters, row addresses), write new data through the staged writer, and commit the
// latest manifest with the changed fragments and schema.

#include "base/utf8_path.hpp"
#include "nanolance/compat.hpp"
#include "nanolance/frag_reuse.hpp"
#include "nanolance/dataset_ops.hpp"
#include "nanolance/row_ids.hpp"
#include "nanolance/index_optimize.hpp"

#include "nanolance/arrow_slice.hpp"
#include "nanolance/dataset_commit.hpp"
#include "nanolance/deletion_vector.hpp"
#include "nanolance/expr.hpp"
#include "nanolance/index_maintenance.hpp"
#include "nanolance/lance_table_reader.hpp"
#include "nanolance/index_search.hpp"
#include "nanolance/manifest_reader.hpp"
#include "nanolance/manifest_writer.hpp"
#include "nanolance/schema_mapper.hpp"
#include "nanolance/work_stats.hpp"
#include "dataset/write_session.hpp"

#include "lance_minimal.pb.hpp"
#include "table/transaction_file.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <optional>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <unordered_map>
#include <unordered_set>
#include <chrono>
#include <random>
#include <thread>

namespace nano_lance {
namespace {

// ── Arrow helpers ───────────────────────────────────────────────────────────────────────────────

struct OwnedSchema {
    ArrowSchema s{};
    ~OwnedSchema() {
        if (s.release != nullptr) {
            s.release(&s);
        }
    }
};

struct OwnedBatches {
    std::vector<ArrowArray> v;
    ~OwnedBatches() {
        for (auto& a : v) {
            if (a.release != nullptr) {
                a.release(&a);
            }
        }
    }
};

int64_t child_index(const ArrowSchema& schema, const std::string& name) {
    for (int64_t i = 0; i < schema.n_children; ++i) {
        if (schema.children[i]->name != nullptr && name == schema.children[i]->name) {
            return i;
        }
    }
    return -1;
}

/// A struct array of `children` (moved in), `length` rows.
bool make_struct(std::vector<ArrowArray>& children, int64_t length, ArrowArray& out, std::string& error) {
    if (ArrowArrayInitFromType(&out, NANOARROW_TYPE_STRUCT) != NANOARROW_OK ||
        ArrowArrayAllocateChildren(&out, static_cast<int64_t>(children.size())) != NANOARROW_OK) {
        if (out.release != nullptr) {
            out.release(&out);
        }
        error = "failed to build a batch";
        return false;
    }
    for (std::size_t i = 0; i < children.size(); ++i) {
        ArrowArrayMove(&children[i], out.children[i]);
    }
    out.length = length;
    out.null_count = 0;
    return true;
}

/// A struct schema of copies of `fields`.
bool make_struct_schema(const std::vector<const ArrowSchema*>& fields, ArrowSchema& out, std::string& error) {
    ArrowSchemaInit(&out);
    if (ArrowSchemaSetTypeStruct(&out, static_cast<int64_t>(fields.size())) != NANOARROW_OK) {
        out.release(&out);
        error = "failed to build a schema";
        return false;
    }
    for (std::size_t i = 0; i < fields.size(); ++i) {
        out.children[i]->release(out.children[i]);
        if (ArrowSchemaDeepCopy(fields[i], out.children[i]) != NANOARROW_OK) {
            out.release(&out);
            error = "failed to copy a field";
            return false;
        }
    }
    return true;
}

// ── reading ─────────────────────────────────────────────────────────────────────────────────────

bool scan(const std::filesystem::path& path, const LanceScanRequest& request, OwnedSchema& schema, OwnedBatches& batches,
          std::string& error) {
    return lance_dataset_scan(path, request, schema.s, batches.v, error);
}

/// The physical offsets, by fragment, of the rows of version `version` where `predicate` is TRUE
/// (every row when null).
bool matching_rows(const std::filesystem::path& path, std::uint64_t version, const std::string* predicate,
                   std::map<std::uint64_t, std::vector<std::uint32_t>>& out, std::uint64_t& count, std::string& error) {
    LanceScanRequest request;
    request.has_version = true;
    request.version = version;
    const std::vector<std::string> none;
    request.columns = &none;
    request.with_row_address = true;
    request.filter = predicate;
    request.index_candidates = nano_lance::index_candidates;
    OwnedSchema schema;
    OwnedBatches batches;
    if (!scan(path, request, schema, batches, error)) {
        return false;
    }
    count = 0;
    for (const auto& b : batches.v) {
        const ArrowArray* addr = b.children[b.n_children - 1];
        const auto* values = static_cast<const std::uint64_t*>(addr->buffers[1]) + addr->offset;
        for (int64_t i = 0; i < b.length; ++i) {
            out[values[i] >> 32U].push_back(static_cast<std::uint32_t>(values[i] & 0xFFFFFFFFULL));
        }
        count += static_cast<std::uint64_t>(b.length);
    }
    return true;
}

/// Mark `deleted` rows of `manifest`'s fragments deleted: each touched fragment gets a new deletion
/// file with its old deletions and the new ones; a fragment left with no rows is removed.
bool apply_deletions(const std::filesystem::path& path, pb::Manifest& manifest, std::uint64_t read_version,
                     const std::map<std::uint64_t, std::vector<std::uint32_t>>& deleted, std::string& error) {
    std::vector<pb::DataFragment> kept;
    bool any_deletion_file = false;
    for (auto& fragment : manifest.fragments) {
        const auto it = deleted.find(fragment.id);
        if (it != deleted.end() && !it->second.empty()) {
            std::vector<std::uint32_t> rows;
            if (!read_manifest_deletion_vector(path, manifest, fragment.id, fragment.deletion_file, rows, error)) {
                return false;
            }
            rows.insert(rows.end(), it->second.begin(), it->second.end());
            std::sort(rows.begin(), rows.end());
            rows.erase(std::unique(rows.begin(), rows.end()), rows.end());
            if (rows.size() >= fragment.physical_rows) {
                continue;  // every row deleted: the fragment goes
            }
            if (!write_deletion_file(path, fragment.id, read_version, rows, fragment.deletion_file, error)) {
                return false;
            }
        }
        any_deletion_file = any_deletion_file || fragment.deletion_file.present;
        kept.push_back(std::move(fragment));
    }
    manifest.fragments = std::move(kept);
    if (any_deletion_file) {
        manifest.reader_feature_flags |= pb::kFlagDeletionFiles;
        manifest.writer_feature_flags |= pb::kFlagDeletionFiles;
    }
    return true;
}

std::uint64_t next_fragment_id(const pb::Manifest& manifest) {
    std::uint64_t next = manifest.has_max_fragment_id ? static_cast<std::uint64_t>(manifest.max_fragment_id) + 1U : 0U;
    next = std::max(next, first_fragment_id_after_indices(manifest.indices));
    for (const auto& f : manifest.fragments) {
        next = std::max(next, f.id + 1U);
    }
    return next;
}

void note_fragment_id(pb::Manifest& manifest, std::uint64_t id) {
    if (!manifest.has_max_fragment_id || id > manifest.max_fragment_id) {
        manifest.has_max_fragment_id = true;
        manifest.max_fragment_id = static_cast<std::uint32_t>(id);
    }
}

// ── writing ─────────────────────────────────────────────────────────────────────────────────────

/// A staged writer: data files under the dataset, no manifest; the caller commits them.
class StagedFiles {
public:
    /// `append`: rows of the dataset's own schema. Otherwise new columns, numbered from `field_id_base`.
    bool open(const std::filesystem::path& path, bool append, std::int32_t field_id_base, std::string& error) {
        if (append) {
            // The writer refuses an unsupported writer word with the insert wording. This operation (an update,
            // merge or compaction) is worded as any other commit, so it is checked here, before its writer opens.
            pb::Manifest latest;
            std::uint64_t latest_version = 0;
            if (!load_latest_manifest(path, latest, latest_version, error) ||
                !check_manifest_writable(latest, WriteKind::Commit, error)) {
                return false;
            }
        }
        WriteOptions options;
        options.append = append;
        options.stage_fragments = true;
        if (writer_.open(utf8::string_of(path), options) != WriteStatus::Ok) {
            error = writer_.error();
            return false;
        }
        writer_.set_ignore_nullability(true);
        return append || writer_.set_field_id_base(field_id_base, error);
    }

    bool set_fragment_targets(const std::vector<std::string>& dirs, const std::vector<std::uint32_t>& base_ids,
                              std::string& error) {
        std::vector<const char*> paths;
        for (const auto& dir : dirs) {
            paths.push_back(dir.c_str());
        }
        if (writer_.set_fragment_targets(paths.size(), paths.data(), base_ids.data()) != WriteStatus::Ok) {
            error = writer_.error();
            return false;
        }
        return true;
    }

    /// On an append writer: write only these top-level columns, with the dataset's field ids.
    bool project(const std::vector<std::string>& columns, std::string& error) {
        return writer_.project_append(columns, error);
    }

    bool write(ArrowArray& batch, ArrowSchema& schema, std::string& error) {
        if (writer_.write_batch(&batch, &schema) != WriteStatus::Ok) {
            error = writer_.error();
            return false;
        }
        rows_ += static_cast<std::uint64_t>(batch.length);
        return true;
    }

    /// End the current data file (the next write starts another).
    bool cut(std::string& error, bool keep_empty = false) {
        if (rows_ == 0U && !keep_empty) {
            return true;
        }
        std::vector<NewFragment> files;
        if (!writer_.take_staged(files, mapping_, error, keep_empty)) {
            return false;
        }
        for (auto& f : files) {
            files_.push_back(std::move(f));
        }
        rows_ = 0;
        return true;
    }

    bool finish(std::string& error) { return cut(error); }

    /// End a data file whenever the rows buffered reach `bytes` (0: never).
    void set_max_bytes(std::uint64_t bytes) {
        if (bytes > 0U) {
            writer_.set_max_pending_bytes(bytes);
        }
    }

    std::vector<NewFragment>& files() { return files_; }
    const LanceSchemaMapping& mapping() const { return mapping_; }

private:
    WriteSession writer_;
    std::uint64_t rows_ = 0;
    std::vector<NewFragment> files_;
    LanceSchemaMapping mapping_;
};

/// Append `files` (rows of the dataset's schema, written with `mapping`) as new fragments.
void add_fragments(pb::Manifest& manifest, const LanceSchemaMapping& mapping, const std::vector<NewFragment>& files) {
    auto id = next_fragment_id(manifest);
    for (const auto& f : files) {
        if (f.rows == 0U) {
            continue;
        }
        manifest.fragments.push_back(make_data_fragment(mapping, f, id));
        note_fragment_id(manifest, id);
        ++id;
    }
}

/// Publish `manifest` as the next version. With `retain_indices`, an index on a field the change
/// removed goes too -- Lance's retain_relevant_indices, which its Delete, Update, Merge and Project
/// commits apply (a compaction narrows coverage instead; see index_maintenance.hpp).
bool commit(const std::filesystem::path& path, pb::Manifest manifest, std::uint64_t& new_version, std::string& error,
            bool retain_indices = true, const AffectedRows* affected = nullptr) {
    if (retain_indices) {
        retain_relevant_indices(manifest.indices, manifest.fields, manifest.fragments);
    }
    // Lance keeps fragments in id order, and validate() refuses a dataset whose fragments are not: a
    // compaction's new fragments (the highest ids) go last, not where the fragments they replace were.
    std::stable_sort(manifest.fragments.begin(), manifest.fragments.end(),
                     [](const pb::DataFragment& a, const pb::DataFragment& b) { return a.id < b.id; });
    return commit_next_version(path, std::move(manifest), new_version, error, affected);
}

bool is_stable(const pb::Manifest& manifest) {
    return (manifest.reader_feature_flags & pb::kFlagStableRowIds) != 0U;
}

/// The version each row at `addresses` was created at, from the fragments' created-at sequences
/// (1 for a fragment that carries none, as Lance reads it).
bool created_versions_of(const pb::Manifest& manifest, const std::vector<std::uint64_t>& addresses,
                         std::vector<std::uint64_t>& out, std::string& error) {
    std::map<std::uint64_t, const pb::DataFragment*> fragments;
    for (const auto& f : manifest.fragments) {
        fragments.emplace(f.id, &f);
    }
    std::map<std::uint64_t, std::optional<RowVersionSequence>> cache;
    out.clear();
    out.reserve(addresses.size());
    for (const auto address : addresses) {
        const auto fragment_id = address >> 32U;
        auto slot = cache.find(fragment_id);
        if (slot == cache.end()) {
            std::optional<RowVersionSequence> seq;
            const auto it = fragments.find(fragment_id);
            if (it != fragments.end()) {
                FragmentRowMeta meta;
                if (!read_fragment_row_meta(*it->second, meta, error)) {
                    return false;
                }
                if (meta.has_created) {
                    RowVersionSequence decoded;
                    if (!RowVersionSequence::decode(meta.created.data(), meta.created.size(), decoded, error)) {
                        return false;
                    }
                    seq = std::move(decoded);
                }
            }
            slot = cache.emplace(fragment_id, std::move(seq)).first;
        }
        const auto offset = address & 0xFFFFFFFFULL;
        const std::uint64_t version = slot->second ? slot->second->at(offset) : 0U;
        out.push_back(version == 0U ? 1U : version);
    }
    return true;
}

constexpr std::uint64_t kNewRow = UINT64_MAX;  // an address in a list of moved rows that is no row yet

/// For rows at `addresses` (kNewRow: a row that does not exist yet), their ids and creation versions.
/// New rows are marked kNewRow in `ids`, for stamp_new_fragments to number.
bool moved_row_meta(const pb::Manifest& manifest, const std::vector<std::uint64_t>& addresses,
                    std::vector<std::uint64_t>& ids, std::vector<std::uint64_t>& created, std::string& error) {
    std::map<std::uint64_t, const pb::DataFragment*> fragments;
    for (const auto& f : manifest.fragments) {
        fragments.emplace(f.id, &f);
    }
    struct Known {
        std::optional<RowIdSequence> ids;
        std::optional<RowVersionSequence> created;
    };
    std::map<std::uint64_t, Known> cache;
    ids.clear();
    created.clear();
    for (const auto address : addresses) {
        if (address == kNewRow) {
            ids.push_back(kNewRow);
            created.push_back(0);
            continue;
        }
        const auto fragment_id = address >> 32U;
        auto slot = cache.find(fragment_id);
        if (slot == cache.end()) {
            Known known;
            const auto it = fragments.find(fragment_id);
            if (it == fragments.end()) {
                error = "internal error: a moved row's fragment is gone";
                return false;
            }
            RowIdSequence seq;
            if (!fragment_row_ids(*it->second, seq, error)) {
                return false;
            }
            known.ids = std::move(seq);
            FragmentRowMeta meta;
            if (!read_fragment_row_meta(*it->second, meta, error)) {
                return false;
            }
            if (meta.has_created) {
                RowVersionSequence decoded;
                if (!RowVersionSequence::decode(meta.created.data(), meta.created.size(), decoded, error)) {
                    return false;
                }
                known.created = std::move(decoded);
            }
            slot = cache.emplace(fragment_id, std::move(known)).first;
        }
        const auto offset = address & 0xFFFFFFFFULL;
        if (offset >= slot->second.ids->size()) {
            error = "internal error: a moved row is past its fragment";
            return false;
        }
        ids.push_back(slot->second.ids->at(offset));
        const std::uint64_t version = slot->second.created ? slot->second.created->at(offset) : 0U;
        created.push_back(version == 0U ? 1U : version);
    }
    return true;
}

/// Give `fragments` from index `first` on -- new files holding rows that moved or arrived -- their rows'
/// ids and versions. `ids`, `created` and `updated` are per row, in the order the rows were written; a
/// row whose id is kNewRow is a new row: the next id from `next_row_id`, created and updated at
/// `new_version`.
bool stamp_fragments(std::vector<pb::DataFragment>& fragments, std::size_t first, const std::vector<std::uint64_t>& ids,
                     const std::vector<std::uint64_t>& created, const std::vector<std::uint64_t>& updated,
                     std::uint64_t& next_row_id, std::uint64_t new_version, std::string& error) {
    std::size_t at = 0;
    for (std::size_t f = first; f < fragments.size(); ++f) {
        auto& fragment = fragments[f];
        std::vector<std::uint64_t> frag_ids;
        std::vector<std::uint64_t> frag_created;
        std::vector<std::uint64_t> frag_updated;
        frag_ids.reserve(static_cast<std::size_t>(fragment.physical_rows));
        for (std::uint64_t r = 0; r < fragment.physical_rows; ++r, ++at) {
            if (at < ids.size() && ids[at] != kNewRow) {
                frag_ids.push_back(ids[at]);
                frag_created.push_back(created[at]);
                frag_updated.push_back(updated[at]);
            } else {
                frag_ids.push_back(next_row_id++);
                frag_created.push_back(new_version);
                frag_updated.push_back(new_version);
            }
        }
        FragmentRowMeta meta;
        meta.has_row_ids = true;
        meta.row_ids = RowIdSequence::from_values(std::move(frag_ids)).encode();
        meta.has_created = meta.has_last_updated = true;
        meta.created = RowVersionSequence::from_values(frag_created).encode();
        meta.last_updated = RowVersionSequence::from_values(frag_updated).encode();
        write_fragment_row_meta(fragment, meta);
    }
    if (at < ids.size()) {
        error = "internal error: rows moved to new fragments are missing";
        return false;
    }
    return true;
}

/// stamp_fragments for an update: the moved rows were last updated now.
bool stamp_new_fragments(pb::Manifest& manifest, std::size_t first, const std::vector<std::uint64_t>& ids,
                         const std::vector<std::uint64_t>& created, std::uint64_t new_version, std::string& error) {
    const std::vector<std::uint64_t> updated(ids.size(), new_version);
    return stamp_fragments(manifest.fragments, first, ids, created, updated, manifest.next_row_id, new_version, error);
}

/// The live rows of `fragment` in order: their ids, creation and last update versions.
bool live_row_meta(const std::filesystem::path& dataset_path, const pb::Manifest& manifest,
                   const pb::DataFragment& fragment,
                   std::vector<std::uint64_t>& ids, std::vector<std::uint64_t>& created,
                   std::vector<std::uint64_t>& updated, std::string& error) {
    RowIdSequence sequence;
    if (!fragment_row_ids(fragment, sequence, error)) {
        return false;
    }
    FragmentRowMeta meta;
    if (!read_fragment_row_meta(fragment, meta, error)) {
        return false;
    }
    std::vector<std::uint64_t> created_all;
    std::vector<std::uint64_t> updated_all;
    RowVersionSequence decoded;
    if (meta.has_created) {
        if (!RowVersionSequence::decode(meta.created.data(), meta.created.size(), decoded, error)) {
            return false;
        }
        created_all = decoded.to_vector();
    }
    if (meta.has_last_updated) {
        if (!RowVersionSequence::decode(meta.last_updated.data(), meta.last_updated.size(), decoded, error)) {
            return false;
        }
        updated_all = decoded.to_vector();
    }
    std::vector<std::uint32_t> deleted;
    if (fragment.deletion_file.present &&
        !read_manifest_deletion_vector(dataset_path, manifest, fragment.id, fragment.deletion_file, deleted, error)) {
        return false;
    }
    std::size_t next_deleted = 0;
    for (std::uint64_t i = 0; i < sequence.size(); ++i) {
        while (next_deleted < deleted.size() && deleted[next_deleted] < i) {
            ++next_deleted;
        }
        if (next_deleted < deleted.size() && deleted[next_deleted] == i) {
            continue;
        }
        ids.push_back(sequence.at(i));
        created.push_back(i < created_all.size() ? created_all[i] : 1U);
        updated.push_back(i < updated_all.size() ? updated_all[i] : 1U);
    }
    return true;
}

// ── keys (merge insert) ─────────────────────────────────────────────────────────────────────────

/// How a scalar key value is encoded, by its storage type: 'i' a signed integer or boolean (also dates, times,
/// timestamps and durations), 'u' unsigned, 'f' floating point, 'd' decimal, 's' string or binary; 0 for a
/// type that is not a scalar key (a list or struct, or one with no encoding here).
char scalar_key_tag(ArrowType type) {
    // A table by type, built once: this runs for every key value of every dataset row.
    static const auto tags = [] {
        std::array<char, NANOARROW_TYPE_LARGE_LIST_VIEW + 1> t{};
        const std::pair<ArrowType, char> entries[] = {
            {NANOARROW_TYPE_BOOL, 'i'},        {NANOARROW_TYPE_INT8, 'i'},         {NANOARROW_TYPE_INT16, 'i'},
            {NANOARROW_TYPE_INT32, 'i'},       {NANOARROW_TYPE_INT64, 'i'},        {NANOARROW_TYPE_UINT8, 'u'},
            {NANOARROW_TYPE_UINT16, 'u'},      {NANOARROW_TYPE_UINT32, 'u'},       {NANOARROW_TYPE_UINT64, 'u'},
            {NANOARROW_TYPE_HALF_FLOAT, 'f'},  {NANOARROW_TYPE_FLOAT, 'f'},        {NANOARROW_TYPE_DOUBLE, 'f'},
            {NANOARROW_TYPE_DECIMAL32, 'd'},   {NANOARROW_TYPE_DECIMAL64, 'd'},    {NANOARROW_TYPE_DECIMAL128, 'd'},
            {NANOARROW_TYPE_DECIMAL256, 'd'},  {NANOARROW_TYPE_STRING, 's'},       {NANOARROW_TYPE_LARGE_STRING, 's'},
            {NANOARROW_TYPE_STRING_VIEW, 's'}, {NANOARROW_TYPE_BINARY, 's'},       {NANOARROW_TYPE_LARGE_BINARY, 's'},
            {NANOARROW_TYPE_BINARY_VIEW, 's'}, {NANOARROW_TYPE_FIXED_SIZE_BINARY, 's'},
        };
        for (const auto& [arrow_type, tag] : entries) {
            t[static_cast<std::size_t>(arrow_type)] = tag;
        }
        return t;
    }();
    const auto i = static_cast<std::size_t>(type);
    return i < tags.size() ? tags[i] : '\0';
}

/// Whether a merge key may be of `schema`'s type: a scalar_key_tag type, or a list, fixed-size list or struct
/// of them. A dictionary, map, union, interval or null key is refused before the merge reads or writes
/// anything: its values have no encoding here, and comparing raw bytes would match distinct keys.
bool merge_key_type_supported(const ArrowSchema& schema) {
    ArrowSchemaView sv;
    if (ArrowSchemaViewInit(&sv, &schema, nullptr) != NANOARROW_OK || schema.dictionary != nullptr) {
        return false;
    }
    if (scalar_key_tag(sv.storage_type) != '\0') {
        return true;
    }
    switch (sv.storage_type) {
        case NANOARROW_TYPE_LIST:
        case NANOARROW_TYPE_LARGE_LIST:
        case NANOARROW_TYPE_FIXED_SIZE_LIST:
            return schema.n_children == 1 && merge_key_type_supported(*schema.children[0]);
        case NANOARROW_TYPE_STRUCT:
            return std::all_of(schema.children, schema.children + schema.n_children,
                               [](const ArrowSchema* child) { return merge_key_type_supported(*child); });
        default:
            return false;
    }
}

void append_key_value(const ArrowArrayView* v, int64_t at, std::string& key);

/// A list's (or fixed-size list's) items at `at`: its length, then each item, a null one as 'n'.
void append_key_list(const ArrowArrayView* v, int64_t at, std::string& key) {
    const ArrowArrayView* items = v->children[0];
    int64_t begin = 0;
    int64_t end = 0;
    if (v->storage_type == NANOARROW_TYPE_FIXED_SIZE_LIST) {
        const int64_t n = v->layout.child_size_elements;
        begin = (at + v->offset) * n;
        end = begin + n;
    } else {
        begin = ArrowArrayViewListChildOffset(v, at + v->offset);
        end = ArrowArrayViewListChildOffset(v, at + v->offset + 1);
    }
    const auto length = static_cast<std::uint64_t>(end - begin);
    key += 'L';
    key.append(reinterpret_cast<const char*>(&length), sizeof(length));
    for (int64_t j = begin; j < end; ++j) {
        append_key_value(items, j, key);
    }
}

/// Scalar value `at` of `v`, encoded by its scalar_key_tag.
void append_scalar_key(const ArrowArrayView* v, int64_t at, char tag, std::string& key) {
    switch (tag) {
        case 'i': {
            const std::int64_t x = ArrowArrayViewGetIntUnsafe(v, at);
            key += 'i';
            key.append(reinterpret_cast<const char*>(&x), sizeof(x));
            return;
        }
        case 'u': {  // an unsigned value that fits int64 is keyed as the signed one: 7u matches 7
            const std::uint64_t x = ArrowArrayViewGetUIntUnsafe(v, at);
            key += x <= static_cast<std::uint64_t>(INT64_MAX) ? 'i' : 'u';
            key.append(reinterpret_cast<const char*>(&x), sizeof(x));
            return;
        }
        case 'f': {
            const double x = ArrowArrayViewGetDoubleUnsafe(v, at);
            key += 'f';
            key.append(reinterpret_cast<const char*>(&x), sizeof(x));
            return;
        }
        case 'd': {
            const auto width = static_cast<std::size_t>(v->layout.element_size_bits[1] / 8);
            key += 'd';
            key.append(reinterpret_cast<const char*>(v->buffer_views[1].data.as_uint8) +
                           static_cast<std::size_t>(at + v->offset) * width,
                       width);
            return;
        }
        default: {
            const auto bv = ArrowArrayViewGetBytesUnsafe(v, at);
            const auto n = static_cast<std::uint64_t>(bv.size_bytes);
            key += 's';
            key.append(reinterpret_cast<const char*>(&n), sizeof(n));
            key.append(static_cast<const char*>(bv.data.data), static_cast<std::size_t>(n));
        }
    }
}

/// Value `at` of `v` (a logical index: the view applies its own offset), appended to `key` typed, with explicit
/// lengths and each nested value's validity, so two keys are equal exactly when the values are: integers of
/// any width and signedness alike, a list and a large list alike. The type was checked by
/// merge_key_type_supported.
void append_key_value(const ArrowArrayView* v, int64_t at, std::string& key) {
    if (ArrowArrayViewIsNull(v, at)) {
        key += 'n';
        return;
    }
    const char tag = scalar_key_tag(v->storage_type);
    if (tag != '\0') {
        append_scalar_key(v, at, tag, key);
    } else if (v->storage_type == NANOARROW_TYPE_STRUCT) {
        const auto n = static_cast<std::uint64_t>(v->n_children);
        key += 'S';
        key.append(reinterpret_cast<const char*>(&n), sizeof(n));
        for (int64_t c = 0; c < v->n_children; ++c) {
            append_key_value(v->children[c], at + v->offset, key);
        }
    } else {
        append_key_list(v, at, key);
    }
}

/// A row's key over `columns` of a viewed batch, as bytes that compare equal exactly when the values
/// are equal (append_key_value). False when a key value is null (a null inside a list or struct is a value).
/// A key of one integer-valued column (the integer types, and dates, times, timestamps, durations by their
/// storage): its value can
/// be tested against the source's before the key string is built.
bool integer_key(const ArrowArrayView& batch, const std::vector<int64_t>& columns) {
    if (columns.size() != 1U) {
        return false;
    }
    static constexpr std::array<ArrowType, 8> kIntegers = {
        NANOARROW_TYPE_INT8,  NANOARROW_TYPE_UINT8,  NANOARROW_TYPE_INT16, NANOARROW_TYPE_UINT16,
        NANOARROW_TYPE_INT32, NANOARROW_TYPE_UINT32, NANOARROW_TYPE_INT64, NANOARROW_TYPE_UINT64};
    const ArrowType type = batch.children[columns[0]]->storage_type;  // a date or timestamp's is its integer
    return std::find(kIntegers.begin(), kIntegers.end(), type) != kIntegers.end();
}

/// A set of integers for the test "could this dataset row's key be a source key": open addressing, a lookup a
/// multiply and a probe or two. It may say yes to a value no source row has under the same type (an int64 and a
/// uint64 of equal bits); the key string decides then. It never says no to a source key.
class IntKeyFilter {
public:
    void build(const std::vector<std::int64_t>& values) {
        std::size_t capacity = 16;
        while (capacity < values.size() * 2U) {
            capacity *= 2U;
        }
        mask_ = capacity - 1U;
        slots_.assign(capacity, 0);
        used_.assign(capacity, 0U);
        for (const auto v : values) {
            std::size_t at = slot(v);
            while (used_[at] != 0U && slots_[at] != v) {
                at = (at + 1U) & mask_;
            }
            slots_[at] = v;
            used_[at] = 1U;
        }
    }
    bool may_contain(std::int64_t v) const {
        for (std::size_t at = slot(v);; at = (at + 1U) & mask_) {
            if (used_[at] == 0U) {
                return false;
            }
            if (slots_[at] == v) {
                return true;
            }
        }
    }

private:
    std::size_t slot(std::int64_t v) const {
        return static_cast<std::size_t>((static_cast<std::uint64_t>(v) * 0x9E3779B97F4A7C15ULL) >> 20U) & mask_;
    }
    std::vector<std::int64_t> slots_;
    std::vector<std::uint8_t> used_;
    std::size_t mask_ = 0;
};

bool key_of(const ArrowArrayView& batch, const std::vector<int64_t>& columns, int64_t row, std::string& key) {
    key.clear();
    for (const auto c : columns) {
        const ArrowArrayView* v = batch.children[c];
        const int64_t at = row + batch.offset;
        if (ArrowArrayViewIsNull(v, at)) {
            return false;
        }
        append_key_value(v, at, key);
    }
    return true;
}

/// How a key value is written in an error, by the schema's format (a date) or the array's
/// storage type: 'd' / 'D' a date32 / date64 as YYYY-MM-DD, 'B' true or false, 'i' signed integer
/// (timestamps as their integer), 'u' unsigned, 'f' floating point, 's' text (quoted), 'x' binary (hex); any
/// other type as "<value>".
char key_value_kind(const char* format, ArrowType type) {
    if (std::strcmp(format, "tdD") == 0 || std::strcmp(format, "tdm") == 0) {
        return format[2] == 'D' ? 'd' : 'D';
    }
    static const std::map<ArrowType, char> kinds = {
        {NANOARROW_TYPE_INT8, 'i'},       {NANOARROW_TYPE_INT16, 'i'},        {NANOARROW_TYPE_INT32, 'i'},
        {NANOARROW_TYPE_INT64, 'i'},      {NANOARROW_TYPE_DATE32, 'i'},       {NANOARROW_TYPE_DATE64, 'i'},
        {NANOARROW_TYPE_TIMESTAMP, 'i'},  {NANOARROW_TYPE_BOOL, 'B'},         {NANOARROW_TYPE_UINT8, 'u'},
        {NANOARROW_TYPE_UINT16, 'u'},     {NANOARROW_TYPE_UINT32, 'u'},       {NANOARROW_TYPE_UINT64, 'u'},
        {NANOARROW_TYPE_HALF_FLOAT, 'f'}, {NANOARROW_TYPE_FLOAT, 'f'},        {NANOARROW_TYPE_DOUBLE, 'f'},
        {NANOARROW_TYPE_STRING, 's'},     {NANOARROW_TYPE_LARGE_STRING, 's'}, {NANOARROW_TYPE_STRING_VIEW, 's'},
        {NANOARROW_TYPE_BINARY, 'x'},     {NANOARROW_TYPE_LARGE_BINARY, 'x'}, {NANOARROW_TYPE_BINARY_VIEW, 'x'},
        {NANOARROW_TYPE_FIXED_SIZE_BINARY, 'x'},
    };
    const auto it = kinds.find(type);
    return it == kinds.end() ? '?' : it->second;
}

std::string key_value_text(const char* format, const ArrowArrayView* v, int64_t at) {
    const char kind = key_value_kind(format, v->storage_type);
    switch (kind) {
        case 'i':
            return std::to_string(ArrowArrayViewGetIntUnsafe(v, at));
        case 'u':
            return std::to_string(ArrowArrayViewGetUIntUnsafe(v, at));
        case 'B':
            return ArrowArrayViewGetIntUnsafe(v, at) != 0 ? "true" : "false";
        case 'd':
        case 'D': {
            auto days = ArrowArrayViewGetIntUnsafe(v, at);
            if (kind == 'D') {
                days /= 86'400'000;  // milliseconds, cut toward zero to days, as Lance prints them
            }
            const std::chrono::year_month_day date{std::chrono::sys_days{std::chrono::days{days}}};
            char text[32];
            std::snprintf(text, sizeof(text), "%04d-%02u-%02u", static_cast<int>(date.year()),
                          static_cast<unsigned>(date.month()), static_cast<unsigned>(date.day()));
            return text;
        }
        case 'f': {
            std::ostringstream text;
            text << ArrowArrayViewGetDoubleUnsafe(v, at);
            return text.str();
        }
        case 's': {
            const auto bv = ArrowArrayViewGetBytesUnsafe(v, at);
            return '"' + std::string(static_cast<const char*>(bv.data.data), static_cast<std::size_t>(bv.size_bytes)) +
                   '"';
        }
        case 'x': {
            const auto bv = ArrowArrayViewGetBytesUnsafe(v, at);
            static constexpr char kHex[] = "0123456789abcdef";
            std::string hex;
            for (int64_t k = 0; k < bv.size_bytes; ++k) {
                const auto byte = static_cast<unsigned char>(bv.data.as_char[k]);
                hex += kHex[byte >> 4U];
                hex += kHex[byte & 0xFU];
            }
            return hex;
        }
        default:
            return "<value>";
    }
}

/// A row's key as text, for an error: `name = value` per key column, as Lance names a key.
std::string key_text(const ArrowSchema& schema, const ArrowArrayView& batch, const std::vector<int64_t>& columns,
                     int64_t row) {
    std::string out;
    for (const auto c : columns) {
        out += (out.empty() ? "" : ", ") + std::string(schema.children[c]->name) + " = " +
               key_value_text(schema.children[c]->format, batch.children[c], row + batch.offset);
    }
    return out;
}

struct BatchView {
    ArrowArrayView view{};
    bool init = false;
    ~BatchView() {
        if (init) {
            ArrowArrayViewReset(&view);
        }
    }
    bool set(const ArrowSchema& schema, const ArrowArray& array, std::string& error) {
        ArrowError aerr{};
        if (ArrowArrayViewInitFromSchema(&view, &schema, &aerr) != NANOARROW_OK) {
            error = aerr.message;
            return false;
        }
        init = true;
        if (ArrowArrayViewSetArray(&view, &array, &aerr) != NANOARROW_OK) {
            error = aerr.message;
            return false;
        }
        return true;
    }
};

// ── new columns ─────────────────────────────────────────────────────────────────────────────────

std::int32_t max_field_id(const pb::Manifest& manifest) {
    std::int32_t max_id = -1;
    for (const auto& f : manifest.fields) {
        max_id = std::max(max_id, f.id);
    }
    return max_id;
}

/// Add the files `staged` wrote -- one per fragment of `fragments`, in order, new columns with ids from
/// the writer's mapping -- to those fragments, and their fields to the schema.
bool attach_columns(pb::Manifest& manifest, const std::vector<std::uint64_t>& fragments, StagedFiles& staged,
                    std::string& error) {
    auto& files = staged.files();
    if (files.size() != fragments.size()) {
        error = "wrote " + std::to_string(files.size()) + " column files for " + std::to_string(fragments.size()) +
                " fragments";
        return false;
    }
    const auto& mapping = staged.mapping();
    for (std::size_t i = 0; i < fragments.size(); ++i) {
        auto it = std::find_if(manifest.fragments.begin(), manifest.fragments.end(),
                               [&](const pb::DataFragment& f) { return f.id == fragments[i]; });
        if (it == manifest.fragments.end()) {
            error = "fragment " + std::to_string(fragments[i]) + " disappeared";
            return false;
        }
        if (files[i].rows != it->physical_rows) {
            error = "new columns have " + std::to_string(files[i].rows) + " rows for a fragment of " +
                    std::to_string(it->physical_rows);
            return false;
        }
        auto fragment = make_data_fragment(mapping, files[i], it->id);
        it->files.push_back(std::move(fragment.files.front()));
    }
    for (const auto& f : mapping.fields) {
        manifest.fields.push_back(make_manifest_field(f));
    }
    return true;
}

bool check_new_names(const pb::Manifest& manifest, const std::vector<std::string>& names, std::string& error) {
    std::set<std::string> seen;
    for (const auto& f : manifest.fields) {
        if (f.parent_id == -1) {
            seen.insert(f.name);
        }
    }
    for (const auto& n : names) {
        if (!seen.insert(n).second) {
            error = "column '" + n + "' already exists";
            return false;
        }
    }
    return true;
}

std::vector<std::uint64_t> fragment_ids(const pb::Manifest& manifest) {
    std::vector<std::uint64_t> ids;
    for (const auto& f : manifest.fragments) {
        ids.push_back(f.id);
    }
    return ids;
}

/// The manifest field for `path` ("a" or "a.b").
pb::Field* find_field(pb::Manifest& manifest, const std::string& path) {
    std::int32_t parent = -1;
    pb::Field* found = nullptr;
    std::size_t start = 0;
    while (start <= path.size()) {
        const auto dot = path.find('.', start);
        const auto part = path.substr(start, dot == std::string::npos ? std::string::npos : dot - start);
        found = nullptr;
        for (auto& f : manifest.fields) {
            if (f.parent_id == parent && f.name == part) {
                found = &f;
                break;
            }
        }
        if (found == nullptr) {
            // A top-level name with a dot in it.
            if (parent == -1) {
                for (auto& f : manifest.fields) {
                    if (f.parent_id == -1 && f.name == path) {
                        return &f;
                    }
                }
            }
            return nullptr;
        }
        if (dot == std::string::npos) {
            break;
        }
        parent = found->id;
        start = dot + 1;
    }
    return found;
}

}  // namespace

// ── delete ──────────────────────────────────────────────────────────────────────────────────────


// One attempt of each, defined below.
bool delete_once(const std::filesystem::path& dataset_path, const std::string& predicate, std::uint64_t& deleted,
                 std::uint64_t& new_version, std::string& error, ReadVersion read_version);
bool update_once(const std::filesystem::path& dataset_path, const std::string* predicate,
                 const std::vector<std::pair<std::string, std::string>>& assignments, std::uint64_t& updated,
                 std::uint64_t& new_version, std::string& error, const RowAddrMask* row_mask, ReadVersion read_version);
bool merge_insert_once(const std::filesystem::path& dataset_path, const MergeInsertSpec& spec,
                       ArrowArrayStream& source, MergeInsertStats& stats, std::uint64_t& new_version,
                       std::string& error, ReadVersion read_version);

bool dataset_delete(const std::filesystem::path& dataset_path, const std::string& predicate, std::uint64_t& deleted,
                    std::uint64_t& new_version, std::string& error, ReadVersion read_version) {
    return retry_from_read_version(
        read_version,
        [&](ReadVersion from) { return delete_once(dataset_path, predicate, deleted, new_version, error, from); },
        error);
}

bool dataset_update(const std::filesystem::path& dataset_path, const std::string* predicate,
                    const std::vector<std::pair<std::string, std::string>>& assignments, std::uint64_t& updated,
                    std::uint64_t& new_version, std::string& error, const RowAddrMask* row_mask,
                    ReadVersion read_version) {
    if (row_mask != nullptr) {
        // Row addresses name rows of the version they were resolved against: a retry over a newer
        // version could update other rows, so a conflict is reported instead of retried.
        return update_once(dataset_path, predicate, assignments, updated, new_version, error, row_mask, read_version);
    }
    return retry_from_read_version(
        read_version,
        [&](ReadVersion from) {
            return update_once(dataset_path, predicate, assignments, updated, new_version, error, row_mask, from);
        },
        error);
}

namespace {

std::string seconds_text(std::chrono::milliseconds ms) {
    char text[32];
    std::snprintf(text, sizeof text, "%.3f", static_cast<double>(ms.count()) / 1000.0);
    return text;
}

}  // namespace

/// Lance's merge retry: run `attempt` (from `read_version` first, then from the latest) again after a commit
/// conflict, at most spec.conflict_retries times and only while spec.retry_timeout has not passed since it began.
template <typename F>
bool merge_retrying(const MergeInsertSpec& spec, ReadVersion read_version, MergeInsertStats& stats, F&& attempt,
                    std::string& error) {
    const auto start = std::chrono::steady_clock::now();
    ReadVersion from = read_version;
    for (std::uint32_t tries = 1;; ++tries) {
        const bool ok = attempt(std::exchange(from, std::nullopt));
        stats.attempts = tries;
        if (ok || error.rfind("commit conflict", 0) != 0) {
            return ok;
        }
        if (tries > spec.conflict_retries) {
            error = "Too many concurrent writers. Attempted " + std::to_string(spec.conflict_retries) +
                    " retries. (" + error + ")";
            return false;
        }
        if (std::chrono::steady_clock::now() - start >= spec.retry_timeout) {
            error = "Too many concurrent writers. Attempted " + std::to_string(tries) +
                    " times, but failed on retry_timeout of " + seconds_text(spec.retry_timeout) + " seconds. (" +
                    error + ")";
            return false;
        }
        count_commit_retry();
        commit_back_off(static_cast<int>(tries - 1), false);
    }
}

bool dataset_merge_insert(const std::filesystem::path& dataset_path, const MergeInsertSpec& spec,
                          ArrowArrayStream& source, MergeInsertStats& stats, std::uint64_t& new_version,
                          std::string& error, ReadVersion read_version) {
    // The source is read once and replayed to each attempt.
    struct Release {
        ArrowArrayStream* s;
        ~Release() {
            if (s->release != nullptr) {
                s->release(s);
            }
        }
    } release_source{&source};
    OwnedSchema schema;
    if (source.get_schema(&source, &schema.s) != 0) {
        error = "failed to read the source's schema";
        return false;
    }
    if (!spec.rerun_on_conflict) {
        const bool ok = merge_insert_once(dataset_path, spec, source, stats, new_version, error, read_version);
        stats.attempts = 1;
        return ok;
    }
    std::vector<std::shared_ptr<SharedBatch>> batches;
    for (;;) {
        ArrowArray b{};
        if (source.get_next(&source, &b) != 0) {
            const char* why = source.get_last_error != nullptr ? source.get_last_error(&source) : nullptr;
            error = std::string("reading the source failed") + (why != nullptr ? std::string(": ") + why : "");
            return false;
        }
        if (b.release == nullptr) {
            break;
        }
        batches.push_back(std::make_shared<SharedBatch>(std::move(b)));
    }
    return merge_retrying(
        spec, read_version, stats,
        [&](ReadVersion from) {
            ArrowSchema copy{};
            ArrowArrayStream replay{};
            if (ArrowSchemaDeepCopy(&schema.s, &copy) != NANOARROW_OK ||
                ArrowBasicArrayStreamInit(&replay, &copy, static_cast<int64_t>(batches.size())) != NANOARROW_OK) {
                if (copy.release != nullptr) {
                    copy.release(&copy);
                }
                error = "out of memory";
                return false;
            }
            for (std::size_t i = 0; i < batches.size(); ++i) {
                ArrowArray view = slice_batch(batches[i], 0, batches[i]->array.length);
                ArrowBasicArrayStreamSetArray(&replay, static_cast<int64_t>(i), &view);
            }
            return merge_insert_once(dataset_path, spec, replay, stats, new_version, error, from);
        },
        error);
}

bool delete_once(const std::filesystem::path& dataset_path, const std::string& predicate, std::uint64_t& deleted,
                 std::uint64_t& new_version, std::string& error, ReadVersion read_version) {
    error.clear();
    deleted = 0;
    if (predicate.empty()) {
        error = "a delete needs a predicate";
        return false;
    }
    pb::Manifest manifest;
    std::uint64_t version = 0;
    if (!load_read_version(dataset_path, read_version, manifest, version, error)) {
        return false;
    }
    std::map<std::uint64_t, std::vector<std::uint32_t>> rows;
    if (!matching_rows(dataset_path, version, &predicate, rows, deleted, error) ||
        !apply_deletions(dataset_path, manifest, version, rows, error)) {
        return false;
    }
    return commit(dataset_path, std::move(manifest), new_version, error, true, &rows);
}

// ── update ──────────────────────────────────────────────────────────────────────────────────────

bool update_once(const std::filesystem::path& dataset_path, const std::string* predicate,
                 const std::vector<std::pair<std::string, std::string>>& assignments, std::uint64_t& updated,
                 std::uint64_t& new_version, std::string& error, const RowAddrMask* row_mask,
                 ReadVersion read_version) {
    error.clear();
    updated = 0;
    if (assignments.empty()) {
        error = "an update needs at least one column to set";
        return false;
    }
    pb::Manifest manifest;
    std::uint64_t version = 0;
    if (!load_read_version(dataset_path, read_version, manifest, version, error)) {
        return false;
    }
    const bool stable = is_stable(manifest);
    LanceScanRequest request;
    request.has_version = true;
    request.version = version;
    request.with_row_address = true;
    request.with_row_id = stable;  // after the data columns: _rowid, then _rowaddr
    request.filter = predicate != nullptr && !predicate->empty() ? predicate : nullptr;
    request.index_candidates = nano_lance::index_candidates;
    request.row_mask = row_mask;
    OwnedSchema schema;
    OwnedBatches batches;
    if (!scan(dataset_path, request, schema, batches, error)) {
        return false;
    }
    const auto data_columns = schema.s.n_children - (stable ? 2 : 1);  // then _rowid (stable) and _rowaddr
    std::vector<std::uint64_t> moved_ids;
    std::vector<std::uint64_t> moved_addresses;
    std::vector<std::pair<int64_t, expr::Expression>> sets;
    for (const auto& [column, value] : assignments) {
        const auto index = child_index(schema.s, column);
        if (index < 0 || index >= data_columns) {
            error = "column '" + column + "' not found";
            return false;
        }
        expr::Expression e;
        if (!expr::Expression::parse(value, e, error) || !e.bind(schema.s, error)) {
            return false;
        }
        sets.emplace_back(index, std::move(e));
    }
    std::vector<const ArrowSchema*> fields;
    for (int64_t i = 0; i < data_columns; ++i) {
        fields.push_back(schema.s.children[i]);
    }
    OwnedSchema out_schema;
    if (!make_struct_schema(fields, out_schema.s, error)) {
        return false;
    }
    std::map<std::uint64_t, std::vector<std::uint32_t>> rewritten;
    StagedFiles staged;
    bool opened = false;
    for (auto& batch : batches.v) {
        if (batch.length == 0) {
            continue;
        }
        const ArrowArray* addr = batch.children[data_columns + (stable ? 1 : 0)];
        const auto* values = static_cast<const std::uint64_t*>(addr->buffers[1]) + addr->offset;
        for (int64_t i = 0; i < batch.length; ++i) {
            rewritten[values[i] >> 32U].push_back(static_cast<std::uint32_t>(values[i] & 0xFFFFFFFFULL));
            if (stable) {
                moved_addresses.push_back(values[i]);
            }
        }
        if (stable) {
            const ArrowArray* idc = batch.children[data_columns];
            const auto* idv = static_cast<const std::uint64_t*>(idc->buffers[1]) + idc->offset;
            moved_ids.insert(moved_ids.end(), idv, idv + batch.length);
        }
        std::vector<ArrowArray> replaced(static_cast<std::size_t>(data_columns));
        for (auto& [index, e] : sets) {
            ArrowArray value{};
            if (!e.evaluate(batch, *schema.s.children[index], value, error)) {
                for (auto& r : replaced) {
                    if (r.release != nullptr) {
                        r.release(&r);
                    }
                }
                return false;
            }
            if (replaced[static_cast<std::size_t>(index)].release != nullptr) {
                replaced[static_cast<std::size_t>(index)].release(&replaced[static_cast<std::size_t>(index)]);
            }
            replaced[static_cast<std::size_t>(index)] = value;
        }
        for (int64_t i = 0; i < data_columns; ++i) {
            if (replaced[static_cast<std::size_t>(i)].release == nullptr) {
                ArrowArrayMove(batch.children[i], &replaced[static_cast<std::size_t>(i)]);
            }
        }
        ArrowArray rewritten_batch{};
        if (!make_struct(replaced, batch.length, rewritten_batch, error)) {
            return false;
        }
        if (!opened && !staged.open(dataset_path, true, 0, error)) {
            rewritten_batch.release(&rewritten_batch);
            return false;
        }
        opened = true;
        const bool ok = staged.write(rewritten_batch, out_schema.s, error);
        rewritten_batch.release(&rewritten_batch);
        if (!ok) {
            return false;
        }
        updated += static_cast<std::uint64_t>(batch.length);
    }
    if (opened && !staged.finish(error)) {
        return false;
    }
    std::vector<std::uint64_t> moved_created;
    if (stable && !created_versions_of(manifest, moved_addresses, moved_created, error)) {
        return false;
    }
    if (!apply_deletions(dataset_path, manifest, version, rewritten, error)) {
        return false;
    }
    const auto first_new = manifest.fragments.size();
    if (opened) {
        add_fragments(manifest, staged.mapping(), staged.files());
    }
    if (stable && !stamp_new_fragments(manifest, first_new, moved_ids, moved_created, version + 1U, error)) {
        return false;
    }
    manifest.operation = pb::Manifest::Operation::Update;  // its transaction: Lance's Update
    return commit(dataset_path, std::move(manifest), new_version, error, true, &rewritten);
}

// ── merge insert ────────────────────────────────────────────────────────────────────────────────

namespace {

/// A two-child struct batch {source, target} over slices it owns.
struct PairBatch {
    ArrowArray source{};
    ArrowArray target{};
    ArrowArray* children[2] = {&source, &target};
    const void* buffers[1] = {nullptr};
};

void release_pair(ArrowArray* array) {
    auto* self = static_cast<PairBatch*>(array->private_data);
    if (self->source.release != nullptr) {
        self->source.release(&self->source);
    }
    if (self->target.release != nullptr) {
        self->target.release(&self->target);
    }
    delete self;
    array->release = nullptr;
}

/// merge_insert's UPDATE_IF: for each source row matching `targets[row]` (UINT64_MAX: no match),
/// whether `condition` holds for the pair -- source columns as `source.*`, the target row's as
/// `target.*`. Evaluated over runs of consecutive source rows matching consecutive target rows.
bool update_if_passes(const std::filesystem::path& dataset_path, std::uint64_t version, const std::string& condition,
                      const ArrowSchema& dataset_schema, const std::vector<std::shared_ptr<SharedBatch>>& source_batches,
                      const std::vector<int64_t>& order, const std::vector<std::vector<std::uint64_t>>& targets,
                      std::vector<std::vector<std::uint8_t>>& passes, std::string& error) {
    if (condition.empty()) {
        error = "merge insert: when_matched UPDATE_IF needs a condition";
        return false;
    }
    expr::Expression expression;
    if (!expr::Expression::parse(condition, expression, error)) {
        return false;
    }
    std::vector<std::uint64_t> sorted;
    for (const auto& t : targets) {
        for (const auto a : t) {
            if (a != UINT64_MAX) {
                sorted.push_back(a);
            }
        }
    }
    std::sort(sorted.begin(), sorted.end());
    sorted.erase(std::unique(sorted.begin(), sorted.end()), sorted.end());
    passes.assign(targets.size(), {});
    for (std::size_t b = 0; b < targets.size(); ++b) {
        passes[b].assign(targets[b].size(), 0U);
    }
    if (sorted.empty()) {
        return true;
    }
    // The matched target rows, every column.
    LanceScanRequest request;
    request.has_version = true;
    request.version = version;
    OwnedSchema target_schema;
    OwnedBatches taken;
    if (!lance_dataset_take_rows(dataset_path, request, sorted, target_schema.s, taken.v, error)) {
        return false;
    }
    std::vector<std::shared_ptr<SharedBatch>> target_batches;
    std::vector<std::pair<std::size_t, int64_t>> where;  // sorted[k] is row .second of batch .first
    for (auto& t : taken.v) {
        target_batches.push_back(std::make_shared<SharedBatch>(std::move(t)));
        for (int64_t r = 0; r < target_batches.back()->array.length; ++r) {
            where.emplace_back(target_batches.size() - 1U, r);
        }
    }
    taken.v.clear();
    if (where.size() != sorted.size()) {
        error = "merge insert: the matched rows could not be read";
        return false;
    }
    std::vector<int64_t> identity;
    for (int64_t i = 0; i < target_schema.s.n_children; ++i) {
        identity.push_back(i);
    }
    // {source: <the dataset's columns>, target: <the dataset's columns>}
    OwnedSchema pair_schema;
    ArrowSchemaInit(&pair_schema.s);
    if (ArrowSchemaSetTypeStruct(&pair_schema.s, 2) != NANOARROW_OK) {
        error = "out of memory";
        return false;
    }
    for (int i = 0; i < 2; ++i) {
        ArrowSchema* child = pair_schema.s.children[i];
        child->release(child);
        if (ArrowSchemaDeepCopy(i == 0 ? &dataset_schema : &target_schema.s, child) != NANOARROW_OK ||
            ArrowSchemaSetName(child, i == 0 ? "source" : "target") != NANOARROW_OK) {
            error = "out of memory";
            return false;
        }
    }
    if (!expression.bind(pair_schema.s, error)) {
        return false;
    }
    for (std::size_t b = 0; b < targets.size(); ++b) {
        const auto& t = targets[b];
        std::size_t i = 0;
        while (i < t.size()) {
            if (t[i] == UINT64_MAX) {
                ++i;
                continue;
            }
            const auto k = static_cast<std::size_t>(std::lower_bound(sorted.begin(), sorted.end(), t[i]) - sorted.begin());
            std::size_t run = 1;
            while (i + run < t.size() && t[i + run] != UINT64_MAX) {
                const auto next =
                    static_cast<std::size_t>(std::lower_bound(sorted.begin(), sorted.end(), t[i + run]) - sorted.begin());
                if (next != k + run || where[next].first != where[k].first) {
                    break;
                }
                ++run;
            }
            auto pair = std::make_unique<PairBatch>();
            pair->source = slice_batch(source_batches[b], static_cast<int64_t>(i), static_cast<int64_t>(run), order);
            pair->target = slice_batch(target_batches[where[k].first], where[k].second, static_cast<int64_t>(run),
                                       identity);
            ArrowArray batch{};
            batch.length = static_cast<int64_t>(run);
            batch.n_buffers = 1;
            batch.n_children = 2;
            batch.buffers = pair->buffers;
            batch.children = pair->children;
            batch.release = &release_pair;
            batch.private_data = pair.release();
            std::vector<std::uint8_t> keep;
            const bool ok = expression.filter(batch, keep, error);
            batch.release(&batch);
            if (!ok) {
                return false;
            }
            std::copy(keep.begin(), keep.end(), passes[b].begin() + static_cast<std::ptrdiff_t>(i));
            i += run;
        }
    }
    return true;
}

/// One attempt of a merge insert over one read version, as named steps: read the dataset's schema,
/// the source and its keys, the dataset's keys and row addresses, the UPDATE_IF condition, then
/// which source rows are written and which dataset rows go, the rows no source row matched, and
/// the commit (or, uncommitted, the transaction).
class MergeInsertOnce {
public:
    using WM = MergeInsertSpec::WhenMatched;

    MergeInsertOnce(const std::filesystem::path& dataset_path, const MergeInsertSpec& spec, ArrowArrayStream& source,
                    MergeInsertStats& stats, std::string& error)
        : path_(dataset_path), spec_(spec), source_(source), stats_(stats), error_(error) {}
    MergeInsertOnce(const MergeInsertOnce&) = delete;
    MergeInsertOnce& operator=(const MergeInsertOnce&) = delete;
    ~MergeInsertOnce() {
        if (source_.release != nullptr) {
            source_.release(&source_);
        }
    }

    bool run(std::uint64_t& new_version, ReadVersion read_version) {
        error_.clear();
        stats_ = {};
        if (spec_.on.empty()) {
            error_ = "merge insert needs at least one key column";
            return false;
        }
        if (!load_read_version(path_, read_version, manifest_, version_, error_)) {
            return false;
        }
        stable_ = is_stable(manifest_);
        if (timed_out() || !read_target_schema() || !read_source() || timed_out() || !read_target_keys()) {
            return false;
        }
        if (spec_.when_matched == WM::UpdateIf && !update_if_conditions()) {
            return false;
        }
        for (std::size_t sb = 0; sb < source_batches_.size(); ++sb) {
            if (timed_out() || !merge_source_batch(sb)) {
                return false;
            }
        }
        if (spec_.when_not_matched_by_source_delete && !delete_unmatched_by_source()) {
            return false;
        }
        return finish(new_version);
    }

private:
    /// spec_.deadline passed: the merge stops with LanceDB's error, before it has written a deletion or committed.
    bool timed_out() {
        if (spec_.deadline && std::chrono::steady_clock::now() >= *spec_.deadline) {
            error_ = "merge insert timed out";
            return true;
        }
        return false;
    }

    /// The dataset's schema, to put the source's columns in its order.
    bool read_target_schema() {
        LanceScanRequest request;
        request.has_version = true;
        request.version = version_;
        return lance_dataset_schema(path_, request, target_schema_.s, error_);
    }

    /// The source, whole: its schema, its columns in the dataset's order, its batches and its keys.
    bool read_source() {
        if (source_.get_schema(&source_, &source_schema_.s) != 0) {
            error_ = "failed to read the source's schema";
            return false;
        }
        for (int64_t i = 0; i < target_schema_.s.n_children; ++i) {
            const auto k = child_index(source_schema_.s, target_schema_.s.children[i]->name);
            if (k < 0) {
                error_ = std::string("the source has no column '") + target_schema_.s.children[i]->name + "'";
                return false;
            }
            order_.push_back(k);
        }
        const int64_t extra = spec_.address_column.empty() ? 0 : 1;
        if (source_schema_.s.n_children != target_schema_.s.n_children + extra) {
            error_ = "the source's columns are not the dataset's";
            return false;
        }
        if (extra != 0) {
            address_index_ = child_index(source_schema_.s, spec_.address_column);
            if (address_index_ < 0 || std::strcmp(source_schema_.s.children[address_index_]->format, "L") != 0) {
                error_ = "the source has no uint64 row address column '" + spec_.address_column + "'";
                return false;
            }
        }
        return read_source_batches() && find_source_keys();
    }

    bool read_source_batches() {
        for (;;) {
            ArrowArray b{};
            if (source_.get_next(&source_, &b) != 0) {
                const char* why = source_.get_last_error != nullptr ? source_.get_last_error(&source_) : nullptr;
                error_ = std::string("reading the source failed") + (why != nullptr ? std::string(": ") + why : "");
                return false;
            }
            if (b.release == nullptr) {
                return true;
            }
            source_batches_.push_back(std::make_shared<SharedBatch>(std::move(b)));
        }
    }

    bool find_source_keys() {
        for (const auto& k : spec_.on) {
            const auto index = child_index(source_schema_.s, k);
            if (index < 0) {
                error_ = "the source has no key column '" + k + "'";
                return false;
            }
            const auto target = child_index(target_schema_.s, k);
            if (!merge_key_type_supported(*source_schema_.s.children[index]) ||
                (target >= 0 && !merge_key_type_supported(*target_schema_.s.children[target]))) {
                error_ = "merge insert: key column '" + k + "' is of a type nanolance cannot match on (" +
                         source_schema_.s.children[index]->format +
                         "); keys may be integers, floats, booleans, dates, times, timestamps, strings, binaries, "
                         "decimals, and lists, fixed-size lists and structs of these";
                return false;
            }
            source_keys_.push_back(index);
        }
        return collect_source_key_set();
    }

    /// Every source row's key, to keep only the dataset rows a source row can match: a merge of a few rows into
    /// a large dataset then holds a few keys, not one heap string per dataset row.
    bool collect_source_key_set() {
        std::string key;
        std::vector<std::int64_t> integers;
        std::size_t rows = 0;
        for (const auto& batch : source_batches_) {
            rows += static_cast<std::size_t>(batch->array.length);
        }
        source_key_set_.reserve(rows);
        target_.reserve(rows);
        for (const auto& batch : source_batches_) {
            BatchView view;
            if (!view.set(source_schema_.s, batch->array, error_)) {
                return false;
            }
            const bool integer = integer_key(view.view, source_keys_);
            source_integer_keys_ = integer;
            for (int64_t i = 0; i < batch->array.length; ++i) {
                if (key_of(view.view, source_keys_, i, key)) {
                    source_key_set_.insert(key);
                    if (integer) {
                        integers.push_back(ArrowArrayViewGetIntUnsafe(view.view.children[source_keys_[0]],
                                                                      i + view.view.offset));
                    }
                }
            }
        }
        if (source_integer_keys_) {
            source_key_filter_.build(integers);
        }
        return true;
    }

    /// Whether dataset row `i` of `view` may have a source row's key (false: it surely has not). With one integer
    /// key column on both sides, a test of its value; otherwise true, and the key string decides.
    bool may_match(const ArrowArrayView& view, const std::vector<int64_t>& keys, bool integer, int64_t i) const {
        if (!integer) {
            return true;
        }
        const ArrowArrayView* column = view.children[keys[0]];
        const int64_t at = i + view.offset;
        return !ArrowArrayViewIsNull(column, at) &&
               source_key_filter_.may_contain(ArrowArrayViewGetIntUnsafe(column, at));
    }

    /// The row addresses of the dataset rows whose key a source row has (every lookup in target_ is by a source
    /// row's key), and, for a delete by source, of every dataset row.
    bool read_target_keys() {
        LanceScanRequest request;
        request.has_version = true;
        request.version = version_;
        request.columns = &spec_.on;
        request.with_row_address = true;
        OwnedSchema schema;
        OwnedBatches batches;
        if (!scan(path_, request, schema, batches, error_)) {
            return false;
        }
        std::vector<int64_t> keys;
        for (const auto& k : spec_.on) {
            keys.push_back(child_index(schema.s, k));
        }
        std::string key;
        std::uint64_t encoded = 0;
        for (const auto& b : batches.v) {
            BatchView view;
            if (!view.set(schema.s, b, error_)) {
                return false;
            }
            const ArrowArray* addr = b.children[b.n_children - 1];
            const auto* values = static_cast<const std::uint64_t*>(addr->buffers[1]) + addr->offset;
            if (spec_.when_not_matched_by_source_delete) {
                all_targets_.insert(all_targets_.end(), values, values + b.length);
            }
            const bool integer = source_integer_keys_ && integer_key(view.view, keys);
            for (int64_t i = 0; i < b.length; ++i) {
                if (!may_match(view.view, keys, integer, i)) {
                    continue;
                }
                ++encoded;
                if (key_of(view.view, keys, i, key) && source_key_set_.count(key) != 0U) {
                    target_[key].push_back(values[i]);
                    work_stats::add(work_stats::counters().merge_keys_held, 1U);
                }
            }
        }
        work_stats::add(work_stats::counters().merge_keys_encoded, encoded);
        return true;
    }

    /// UPDATE_IF: which (source row, matched dataset row) pairs meet the condition. Round r pairs
    /// each source row with the r-th dataset row of its key; there is always one round, so that a
    /// missing or invalid condition is refused even when nothing matches.
    bool update_if_conditions() {
        std::size_t rounds = 1;
        for (const auto& [key, addresses] : target_) {
            rounds = std::max(rounds, addresses.size());
        }
        passes_.resize(rounds);
        for (std::size_t r = 0; r < rounds; ++r) {
            std::vector<std::vector<std::uint64_t>> targets(source_batches_.size());
            std::string k;
            for (std::size_t b = 0; b < source_batches_.size(); ++b) {
                BatchView view;
                if (!view.set(source_schema_.s, source_batches_[b]->array, error_)) {
                    return false;
                }
                targets[b].assign(static_cast<std::size_t>(source_batches_[b]->array.length), UINT64_MAX);
                for (int64_t i = 0; i < source_batches_[b]->array.length; ++i) {
                    const auto it = key_of(view.view, source_keys_, i, k) ? target_.find(k) : target_.end();
                    if (it != target_.end() && r < it->second.size()) {
                        targets[b][static_cast<std::size_t>(i)] = it->second[r];
                    }
                }
            }
            if (!update_if_passes(path_, version_, spec_.when_matched_condition, target_schema_.s, source_batches_,
                                  order_, targets, passes_[r], error_)) {
                return false;
            }
        }
        return true;
    }

    void delete_target(std::uint64_t address) {
        deletions_[address >> 32U].push_back(static_cast<std::uint32_t>(address & 0xFFFFFFFFULL));
    }

    /// A source row whose key the dataset rows at `addresses` have. Each of them it applies to (an
    /// update, an UPDATE_IF whose condition holds for the pair, a delete) goes; an update writes the
    /// source row once per dataset row it replaces, as Lance does: the first copy with the batch's
    /// kept rows (`keep`), the others into `extra`. A dataset row a second source row applies to
    /// is refused, as Lance refuses an ambiguous merge.
    /// Source row `i` of batch `sb` matched the dataset rows of its key, `addresses`; with an address column, only
    /// the one at `only` among them (the r-th, so an UPDATE_IF pass of round r is its).
    bool merge_matched(const BatchView& view, std::size_t sb, std::size_t i,
                       const std::vector<std::uint64_t>& addresses, std::uint8_t& keep,
                       std::vector<std::pair<int64_t, std::uint64_t>>& extra,
                       std::optional<std::size_t> only = std::nullopt) {
        if (spec_.when_matched == WM::Fail) {
            matched_.insert(addresses.begin(), addresses.end());
            error_ = "Merge insert failed: a source row matches an existing row, and when_matched is fail";
            return false;
        }
        const std::size_t first = only.value_or(0);
        const std::size_t last = only ? *only + 1 : addresses.size();
        for (std::size_t r = first; r < last; ++r) {
            if (spec_.when_not_matched_by_source_delete) {
                matched_.insert(addresses[r]);
            }
            if (!apply_match(view, sb, i, r, addresses[r], keep, extra)) {
                return false;
            }
        }
        return true;
    }

    /// The when_matched clause for source row `i` of batch `sb` and the dataset row at `address`, the r-th of its key.
    bool apply_match(const BatchView& view, std::size_t sb, std::size_t i, std::size_t r, std::uint64_t address,
                     std::uint8_t& keep, std::vector<std::pair<int64_t, std::uint64_t>>& extra) {
        const bool writes = spec_.when_matched == WM::UpdateAll || spec_.when_matched == WM::UpdateIf;
        const bool applies = spec_.when_matched == WM::UpdateIf ? passes_[r][sb][i] != 0U
                                                                : writes || spec_.when_matched == WM::Delete;
        if (!applies) {
            return true;
        }
        if (!applied_.insert(address).second) {
            error_ = "Invalid user input: Ambiguous merge inserts are prohibited: multiple source rows match the "
                     "same target row on (" +
                     key_text(source_schema_.s, view.view, source_keys_, static_cast<int64_t>(i)) +
                     "). Please ensure each target row is matched by at most one source row.";
            return false;
        }
        delete_target(address);
        ++(writes ? stats_.updated : stats_.deleted);
        if (!writes) {
            return true;
        }
        if (keep == 0U) {
            keep = 1U;
            if (stable_) {
                kept_targets_.push_back(address);
            }
        } else {
            extra.emplace_back(static_cast<int64_t>(i), address);
        }
        return true;
    }

    /// With an address column: which of `addresses` (the dataset rows of source row `i`'s key) the row names,
    /// nullopt when it names none (null: an unmatched row); false with an error when it names another row.
    bool addressed_match(const BatchView& view, int64_t i, const std::vector<std::uint64_t>* addresses,
                         std::optional<std::size_t>& at) {
        at.reset();
        const ArrowArrayView* column = view.view.children[address_index_];
        const int64_t row = i + view.view.offset;
        if (ArrowArrayViewIsNull(column, row)) {
            return true;
        }
        const std::uint64_t address = ArrowArrayViewGetUIntUnsafe(column, row);
        if (addresses != nullptr) {
            const auto it = std::find(addresses->begin(), addresses->end(), address);
            if (it != addresses->end()) {
                at = static_cast<std::size_t>(it - addresses->begin());
                return true;
            }
        }
        error_ = "merge insert: source row " + std::to_string(i) + " names dataset row address " +
                 std::to_string(address) + ", which is not a row of its key at the version read";
        return false;
    }

    /// Which rows of source batch `sb` are written (matched or new), then those rows written.
    bool merge_source_batch(std::size_t sb) {
        const auto& shared = source_batches_[sb];
        BatchView view;
        if (!view.set(source_schema_.s, shared->array, error_)) {
            return false;
        }
        std::vector<std::uint8_t> keep(static_cast<std::size_t>(shared->array.length), 0U);
        std::vector<std::pair<int64_t, std::uint64_t>> extra;  // more copies of a row: (row, dataset row replaced)
        std::string key;
        for (int64_t i = 0; i < shared->array.length; ++i) {
            const auto row = static_cast<std::size_t>(i);
            const bool has_key = key_of(view.view, source_keys_, i, key);
            const auto it = has_key ? target_.find(key) : target_.end();
            std::optional<std::size_t> only;
            if (address_index_ >= 0 &&
                !addressed_match(view, i, it != target_.end() ? &it->second : nullptr, only)) {
                return false;
            }
            const bool matched = address_index_ >= 0 ? only.has_value() : it != target_.end();
            if (matched) {
                if (!merge_matched(view, sb, row, it->second, keep[row], extra, only)) {
                    return false;
                }
            } else if (spec_.when_not_matched_insert_all) {
                keep[row] = 1U;
                ++stats_.inserted;
                if (stable_) {
                    kept_targets_.push_back(kNewRow);
                }
            }
        }
        if (!write_kept(shared, keep)) {
            return false;
        }
        for (const auto& [row, address] : extra) {
            if (!write_rows(shared, row, 1)) {
                return false;
            }
            if (stable_) {
                kept_targets_.push_back(address);
            }
        }
        return true;
    }

    /// Runs of kept rows, as slices in the dataset's column order.
    bool write_kept(const std::shared_ptr<SharedBatch>& shared, const std::vector<std::uint8_t>& keep) {
        int64_t i = 0;
        while (i < shared->array.length) {
            if (keep[static_cast<std::size_t>(i)] == 0U) {
                ++i;
                continue;
            }
            int64_t j = i;
            while (j < shared->array.length && keep[static_cast<std::size_t>(j)] != 0U) {
                ++j;
            }
            if (!write_rows(shared, i, j - i)) {
                return false;
            }
            i = j;
        }
        return true;
    }

    /// Rows [first, first + count) of a source batch, in the dataset's column order, into the new files.
    bool write_rows(const std::shared_ptr<SharedBatch>& shared, int64_t first, int64_t count) {
        ArrowArray piece = slice_batch(shared, first, count, order_);
        if (!opened_ && (!staged_.open(path_, true, 0, error_) ||
                         (!spec_.target_dirs.empty() &&
                          !staged_.set_fragment_targets(spec_.target_dirs, spec_.target_base_ids, error_)))) {
            piece.release(&piece);
            return false;
        }
        opened_ = true;
        const bool ok = staged_.write(piece, target_schema_.s, error_);
        piece.release(&piece);
        return ok;
    }

    /// WHEN NOT MATCHED BY SOURCE DELETE: the dataset rows no source row matched (and, with a
    /// condition, that meet it) go.
    bool delete_unmatched_by_source() {
        std::unordered_set<std::uint64_t> eligible;
        const auto& condition = spec_.when_not_matched_by_source_condition;
        if (!condition.empty()) {
            std::map<std::uint64_t, std::vector<std::uint32_t>> rows;
            std::uint64_t count = 0;
            if (!matching_rows(path_, version_, &condition, rows, count, error_)) {
                return false;
            }
            for (const auto& [fragment, offsets] : rows) {
                for (const auto o : offsets) {
                    eligible.insert((fragment << 32U) | o);
                }
            }
        }
        for (const auto address : all_targets_) {
            if (matched_.count(address) == 0U && (condition.empty() || eligible.count(address) != 0U)) {
                delete_target(address);
                ++stats_.deleted;
            }
        }
        return true;
    }

    /// The written files and the deletions into the manifest, then the commit or, uncommitted, the transaction.
    bool finish(std::uint64_t& new_version) {
        if (opened_ && !staged_.finish(error_)) {
            return false;
        }
        std::vector<std::uint64_t> moved_ids;
        std::vector<std::uint64_t> moved_created;
        if (stable_ && !moved_row_meta(manifest_, kept_targets_, moved_ids, moved_created, error_)) {
            return false;
        }
        if (timed_out() || !apply_deletions(path_, manifest_, version_, deletions_, error_)) {
            return false;
        }
        const auto first_new = manifest_.fragments.size();
        if (opened_) {
            add_fragments(manifest_, staged_.mapping(), staged_.files());
        }
        if (stable_ &&
            !stamp_new_fragments(manifest_, first_new, moved_ids, moved_created, version_ + 1U, error_)) {
            return false;
        }
        manifest_.operation = pb::Manifest::Operation::Update;  // its transaction: Lance's Update
        if (spec_.uncommitted != nullptr) {
            return describe_uncommitted(new_version);
        }
        return commit(path_, std::move(manifest_), new_version, error_, true, &deletions_);
    }

    bool describe_uncommitted(std::uint64_t& new_version) {
        pb::Manifest parent;
        if (!load_manifest_version(path_, version_, parent, error_)) {
            return false;
        }
        retain_relevant_indices(manifest_.indices, manifest_.fields, manifest_.fragments);
        auto [field, op] = derive_transaction_operation(parent, manifest_);
        spec_.uncommitted->read_version = version_;
        spec_.uncommitted->operation_field = field;
        spec_.uncommitted->operation = std::move(op);
        new_version = version_;
        return true;
    }

    const std::filesystem::path& path_;
    const MergeInsertSpec& spec_;
    ArrowArrayStream& source_;
    MergeInsertStats& stats_;
    std::string& error_;

    pb::Manifest manifest_;
    std::uint64_t version_ = 0;
    bool stable_ = false;
    OwnedSchema target_schema_;
    OwnedSchema source_schema_;
    std::vector<int64_t> order_;  // source column for each dataset column
    int64_t address_index_ = -1;  // the source's row address column (MergeInsertSpec::address_column), or -1
    std::vector<std::shared_ptr<SharedBatch>> source_batches_;
    std::vector<int64_t> source_keys_;
    std::unordered_set<std::string> source_key_set_;                       // every source row's key
    bool source_integer_keys_ = false;  // one integer-valued key column: source_key_filter_ holds its values
    IntKeyFilter source_key_filter_;
    std::unordered_map<std::string, std::vector<std::uint64_t>> target_;  // source key -> its dataset rows' addresses
    std::vector<std::uint64_t> all_targets_;
    // UPDATE_IF: per round (the r-th dataset row of a key), per source row, whether the pair meets the condition
    std::vector<std::vector<std::vector<std::uint8_t>>> passes_;
    std::unordered_set<std::uint64_t> matched_;  // dataset rows a source row matched (kept for a delete by source)
    std::unordered_set<std::uint64_t> applied_;  // dataset rows a source row updated or deleted
    std::map<std::uint64_t, std::vector<std::uint32_t>> deletions_;
    StagedFiles staged_;
    bool opened_ = false;
    std::vector<std::uint64_t> kept_targets_;  // stable ids: each written row's target address, or kNewRow
};

}  // namespace

bool merge_insert_once(const std::filesystem::path& dataset_path, const MergeInsertSpec& spec,
                       ArrowArrayStream& source, MergeInsertStats& stats, std::uint64_t& new_version,
                       std::string& error, ReadVersion read_version) {
    return MergeInsertOnce(dataset_path, spec, source, stats, error).run(new_version, read_version);
}

// ── columns ─────────────────────────────────────────────────────────────────────────────────────

namespace {

/// New columns from SQL expressions over version `version`, one data file per fragment of `ids` (in
/// order, every physical row) written through `staged`.
bool write_sql_columns(const std::filesystem::path& dataset_path, const pb::Manifest& manifest, std::uint64_t version,
                       const std::vector<std::uint64_t>& ids,
                       const std::vector<std::pair<std::string, std::string>>& columns, StagedFiles& staged,
                       std::string& error) {
    if (columns.empty()) {
        error = "no columns to add";
        return false;
    }
    std::vector<std::string> names;
    std::vector<expr::Expression> exprs(columns.size());
    std::vector<std::string> needed;
    for (std::size_t i = 0; i < columns.size(); ++i) {
        names.push_back(columns[i].first);
        if (!expr::Expression::parse(columns[i].second, exprs[i], error)) {
            return false;
        }
        for (const auto& c : exprs[i].columns()) {
            const auto top = c.substr(0, c.find('.'));
            const bool whole = std::any_of(manifest.fields.begin(), manifest.fields.end(),
                                           [&](const pb::Field& f) { return f.parent_id == -1 && f.name == c; });
            const auto& name = whole ? c : top;
            if (std::find(needed.begin(), needed.end(), name) == needed.end()) {
                needed.push_back(name);
            }
        }
    }
    if (!check_new_names(manifest, names, error)) {
        return false;
    }
    OwnedSchema new_schema;
    bool typed = false;
    for (const auto id : ids) {
        LanceScanRequest request;
        request.has_version = true;
        request.version = version;
        const std::vector<std::uint64_t> one = {id};
        request.fragment_ids = &one;
        request.columns = &needed;
        request.include_deleted_rows = true;
        request.with_row_address = needed.empty();  // rows to count when no column is read
        OwnedSchema schema;
        OwnedBatches batches;
        if (!scan(dataset_path, request, schema, batches, error)) {
            return false;
        }
        for (auto& e : exprs) {
            if (!e.bind(schema.s, error)) {
                return false;
            }
        }
        if (!typed) {
            std::vector<OwnedSchema> types(exprs.size());
            std::vector<const ArrowSchema*> fields;
            for (std::size_t i = 0; i < exprs.size(); ++i) {
                if (!exprs[i].result_type(names[i], types[i].s, error)) {
                    return false;
                }
                fields.push_back(&types[i].s);
            }
            if (!make_struct_schema(fields, new_schema.s, error)) {
                return false;
            }
            typed = true;
        }
        for (auto& batch : batches.v) {
            std::vector<ArrowArray> values(exprs.size());
            for (std::size_t i = 0; i < exprs.size(); ++i) {
                if (!exprs[i].evaluate(batch, *new_schema.s.children[i], values[i], error)) {
                    for (auto& v : values) {
                        if (v.release != nullptr) {
                            v.release(&v);
                        }
                    }
                    return false;
                }
            }
            ArrowArray out{};
            if (!make_struct(values, batch.length, out, error)) {
                return false;
            }
            const bool ok = staged.write(out, new_schema.s, error);
            out.release(&out);
            if (!ok) {
                return false;
            }
        }
        if (!staged.cut(error, true)) {
            return false;
        }
    }
    return true;
}

}  // namespace

namespace {

bool dataset_add_columns_sql_once(const std::filesystem::path& dataset_path,
                                  const std::vector<std::pair<std::string, std::string>>& columns,
                                  std::uint64_t& new_version, std::string& error, ReadVersion read_version) {
    error.clear();
    pb::Manifest manifest;
    std::uint64_t version = 0;
    if (!load_read_version(dataset_path, read_version, manifest, version, error)) {
        return false;
    }
    StagedFiles staged;
    if (!staged.open(dataset_path, false, max_field_id(manifest) + 1, error)) {
        return false;
    }
    const auto ids = fragment_ids(manifest);
    if (!write_sql_columns(dataset_path, manifest, version, ids, columns, staged, error) ||
        !attach_columns(manifest, ids, staged, error)) {
        return false;
    }
    return commit(dataset_path, std::move(manifest), new_version, error);
}

}  // namespace

bool dataset_add_columns_sql(const std::filesystem::path& dataset_path,
                             const std::vector<std::pair<std::string, std::string>>& columns,
                             std::uint64_t& new_version, std::string& error, ReadVersion read_version) {
    return retry_from_read_version(
        read_version,
        [&](ReadVersion from) { return dataset_add_columns_sql_once(dataset_path, columns, new_version, error, from); },
        error);
}

namespace {

bool dataset_add_columns_nulls_once(const std::filesystem::path& dataset_path, const ArrowSchema& schema,
                                    std::uint64_t& new_version, std::string& error, ReadVersion read_version) {
    error.clear();
    if (schema.n_children <= 0) {
        error = "no columns to add";
        return false;
    }
    pb::Manifest manifest;
    std::uint64_t version = 0;
    if (!load_read_version(dataset_path, read_version, manifest, version, error)) {
        return false;
    }
    std::vector<std::string> names;
    for (int64_t i = 0; i < schema.n_children; ++i) {
        names.emplace_back(schema.children[i]->name != nullptr ? schema.children[i]->name : "");
    }
    if (!check_new_names(manifest, names, error)) {
        return false;
    }
    // Schema only, as Lance does it: no data file is written, and every fragment reads the new
    // columns as nulls because none of its files holds them.
    LanceSchemaMapping added;
    if (!map_arrow_schema(schema, added, error) || !refuse_unwritten_under_fixed_size_list(added, error)) {
        return false;
    }
    const auto base = max_field_id(manifest) + 1;
    for (auto& f : added.fields) {
        f.id += base;
        if (f.parent_id >= 0) {
            f.parent_id += base;
        }
        f.nullable = true;
        manifest.fields.push_back(make_manifest_field(f));
    }
    return commit(dataset_path, std::move(manifest), new_version, error);
}

}  // namespace

bool dataset_add_columns_nulls(const std::filesystem::path& dataset_path, const ArrowSchema& schema,
                               std::uint64_t& new_version, std::string& error, ReadVersion read_version) {
    return retry_from_read_version(
        read_version,
        [&](ReadVersion from) { return dataset_add_columns_nulls_once(dataset_path, schema, new_version, error, from); },
        error);
}

bool dataset_add_columns_stream(const std::filesystem::path& dataset_path, ArrowArrayStream& stream,
                                std::uint64_t& new_version, std::string& error, ReadVersion read_version) {
    struct Release {
        ArrowArrayStream* s;
        ~Release() {
            if (s->release != nullptr) {
                s->release(s);
            }
        }
    } release{&stream};
    error.clear();
    pb::Manifest manifest;
    std::uint64_t version = 0;
    if (!load_read_version(dataset_path, read_version, manifest, version, error)) {
        return false;
    }
    for (const auto& f : manifest.fragments) {
        if (f.deletion_file.present) {
            error = "adding columns from a stream needs a dataset without deleted rows (compact it first)";
            return false;
        }
    }
    OwnedSchema schema;
    if (stream.get_schema(&stream, &schema.s) != 0) {
        error = "failed to read the stream's schema";
        return false;
    }
    std::vector<std::string> names;
    for (int64_t i = 0; i < schema.s.n_children; ++i) {
        names.emplace_back(schema.s.children[i]->name != nullptr ? schema.s.children[i]->name : "");
    }
    if (!check_new_names(manifest, names, error)) {
        return false;
    }
    StagedFiles staged;
    if (!staged.open(dataset_path, false, max_field_id(manifest) + 1, error)) {
        return false;
    }
    const auto ids = fragment_ids(manifest);
    std::size_t fragment = 0;
    std::uint64_t in_fragment = 0;  // rows written into the current fragment's file
    for (;;) {
        ArrowArray b{};
        if (stream.get_next(&stream, &b) != 0) {
            error = "reading the stream failed";
            return false;
        }
        if (b.release == nullptr) {
            break;
        }
        auto shared = std::make_shared<SharedBatch>(std::move(b));
        int64_t at = 0;
        while (at < shared->array.length) {
            if (fragment >= manifest.fragments.size()) {
                error = "Stream produced more values than expected for dataset";
                return false;
            }
            const auto want = manifest.fragments[fragment].physical_rows - in_fragment;
            const auto take = std::min<std::uint64_t>(want, static_cast<std::uint64_t>(shared->array.length - at));
            ArrowArray piece = slice_batch(shared, at, static_cast<int64_t>(take));
            const bool ok = staged.write(piece, schema.s, error);
            piece.release(&piece);
            if (!ok) {
                return false;
            }
            at += static_cast<int64_t>(take);
            in_fragment += take;
            if (in_fragment == manifest.fragments[fragment].physical_rows) {
                if (!staged.cut(error, true)) {
                    return false;
                }
                ++fragment;
                in_fragment = 0;
            }
        }
    }
    if (fragment != manifest.fragments.size()) {
        error = "Stream ended before producing values for all rows in dataset";
        return false;
    }
    if (!attach_columns(manifest, ids, staged, error)) {
        return false;
    }
    return commit(dataset_path, std::move(manifest), new_version, error);
}

namespace {

bool dataset_drop_columns_once(const std::filesystem::path& dataset_path, const std::vector<std::string>& columns,
                               std::uint64_t& new_version, std::string& error, ReadVersion read_version) {
    error.clear();
    if (columns.empty()) {
        error = "no columns to drop";
        return false;
    }
    pb::Manifest manifest;
    std::uint64_t version = 0;
    if (!load_read_version(dataset_path, read_version, manifest, version, error)) {
        return false;
    }
    std::unordered_set<std::int32_t> gone;
    for (const auto& name : columns) {
        const auto* f = find_field(manifest, name);
        if (f == nullptr) {
            error = "column '" + name + "' not found";
            return false;
        }
        std::vector<std::int32_t> queue = {f->id};
        while (!queue.empty()) {
            const auto id = queue.back();
            queue.pop_back();
            gone.insert(id);
            for (const auto& c : manifest.fields) {
                if (c.parent_id == id) {
                    queue.push_back(c.id);
                }
            }
        }
    }
    std::vector<pb::Field> kept;
    for (auto& f : manifest.fields) {
        if (gone.count(f.id) == 0U) {
            kept.push_back(std::move(f));
        }
    }
    if (std::none_of(kept.begin(), kept.end(), [](const pb::Field& f) { return f.parent_id == -1; })) {
        error = "cannot drop every column of a dataset";
        return false;
    }
    manifest.fields = std::move(kept);
    // A data file left holding none of the schema's fields leaves its fragment, as Lance's Project
    // drops it (the file itself stays on disk for cleanup to find).
    std::unordered_set<std::int32_t> remaining;
    for (const auto& f : manifest.fields) {
        remaining.insert(f.id);
    }
    for (auto& fragment : manifest.fragments) {
        fragment.files.erase(std::remove_if(fragment.files.begin(), fragment.files.end(),
                                            [&](const pb::DataFile& file) {
                                                return std::none_of(file.fields.begin(), file.fields.end(),
                                                                    [&](std::int32_t id) { return remaining.count(id); });
                                            }),
                             fragment.files.end());
    }
    return commit(dataset_path, std::move(manifest), new_version, error);
}

}  // namespace

bool dataset_drop_columns(const std::filesystem::path& dataset_path, const std::vector<std::string>& columns,
                          std::uint64_t& new_version, std::string& error, ReadVersion read_version) {
    return retry_from_read_version(
        read_version,
        [&](ReadVersion from) { return dataset_drop_columns_once(dataset_path, columns, new_version, error, from); },
        error);
}

namespace {

bool dataset_alter_columns_once(const std::filesystem::path& dataset_path, const std::vector<ColumnAlteration>& alterations,
                                std::uint64_t& new_version, std::string& error, ReadVersion read_version) {
    error.clear();
    if (alterations.empty()) {
        error = "no alterations";
        return false;
    }
    pb::Manifest manifest;
    std::uint64_t version = 0;
    if (!load_read_version(dataset_path, read_version, manifest, version, error)) {
        return false;
    }
    for (const auto& a : alterations) {
        auto* field = find_field(manifest, a.path);
        if (field == nullptr) {
            error = "column '" + a.path + "' not found";
            return false;
        }
        if (a.nullable.has_value()) {
            if (!*a.nullable && field->nullable) {
                // Only when no row holds a null.
                const std::string predicate = "`" + a.path + "` IS NULL";
                std::map<std::uint64_t, std::vector<std::uint32_t>> rows;
                std::uint64_t count = 0;
                std::string ignored;
                if (!matching_rows(dataset_path, version, &predicate, rows, count, error)) {
                    return false;
                }
                if (count != 0U) {
                    error = "column '" + a.path + "' holds nulls; it cannot be made non-nullable";
                    return false;
                }
            }
            field->nullable = *a.nullable;
        }
        if (a.data_type != nullptr) {
            if (field->parent_id != -1) {
                error = "changing the type of a nested field is not supported";
                return false;
            }
            const std::string name = field->name;
            const std::int32_t old_id = field->id;
            // Rewrite the column as the new type: CAST, fragment by fragment, into new files.
            OwnedSchema target;
            if (ArrowSchemaDeepCopy(a.data_type, &target.s) != NANOARROW_OK ||
                ArrowSchemaSetName(&target.s, name.c_str()) != NANOARROW_OK) {
                error = "failed to copy the new type";
                return false;
            }
            target.s.flags = field->nullable ? ARROW_FLAG_NULLABLE : 0;
            std::vector<const ArrowSchema*> one_field = {&target.s};
            OwnedSchema out_schema;
            if (!make_struct_schema(one_field, out_schema.s, error)) {
                return false;
            }
            expr::Expression cast;
            if (!expr::Expression::parse("`" + name + "`", cast, error)) {
                return false;
            }
            StagedFiles staged;
            if (!staged.open(dataset_path, false, max_field_id(manifest) + 1, error)) {
                return false;
            }
            const std::vector<std::string> column = {name};
            const auto ids = fragment_ids(manifest);
            for (const auto id : ids) {
                LanceScanRequest request;
                request.has_version = true;
                request.version = version;
                const std::vector<std::uint64_t> just = {id};
                request.fragment_ids = &just;
                request.columns = &column;
                request.include_deleted_rows = true;
                OwnedSchema schema;
                OwnedBatches batches;
                if (!scan(dataset_path, request, schema, batches, error) || !cast.bind(schema.s, error)) {
                    return false;
                }
                for (auto& batch : batches.v) {
                    std::vector<ArrowArray> values(1);
                    if (!cast.evaluate(batch, target.s, values[0], error)) {
                        return false;
                    }
                    ArrowArray out{};
                    if (!make_struct(values, batch.length, out, error)) {
                        return false;
                    }
                    const bool ok = staged.write(out, out_schema.s, error);
                    out.release(&out);
                    if (!ok) {
                        return false;
                    }
                }
                if (!staged.cut(error, true)) {
                    return false;
                }
            }
            // The new field takes the old one's place in the schema.
            const auto position = std::find_if(manifest.fields.begin(), manifest.fields.end(),
                                               [&](const pb::Field& f) { return f.id == old_id; }) -
                                  manifest.fields.begin();
            manifest.fields.erase(manifest.fields.begin() + position);
            const auto before = manifest.fields.size();
            if (!attach_columns(manifest, ids, staged, error)) {
                return false;
            }
            std::rotate(manifest.fields.begin() + position, manifest.fields.begin() + static_cast<std::ptrdiff_t>(before),
                        manifest.fields.end());
            field = nullptr;
        }
        if (a.rename.has_value()) {
            if (field == nullptr) {
                field = find_field(manifest, a.path);
            }
            if (field == nullptr) {
                error = "column '" + a.path + "' not found";
                return false;
            }
            for (const auto& f : manifest.fields) {
                if (f.parent_id == field->parent_id && f.name == *a.rename && f.id != field->id) {
                    error = "column '" + *a.rename + "' already exists";
                    return false;
                }
            }
            field->name = *a.rename;
        }
    }
    return commit(dataset_path, std::move(manifest), new_version, error);
}

}  // namespace

bool dataset_alter_columns(const std::filesystem::path& dataset_path, const std::vector<ColumnAlteration>& alterations,
                           std::uint64_t& new_version, std::string& error, ReadVersion read_version) {
    return retry_from_read_version(
        read_version,
        [&](ReadVersion from) { return dataset_alter_columns_once(dataset_path, alterations, new_version, error, from); },
        error);
}

// ── compaction ──────────────────────────────────────────────────────────────────────────────────

bool compact_once(const std::filesystem::path& dataset_path, const CompactionOptions& options,
                  CompactionMetrics& metrics, std::uint64_t& new_version, std::string& error, ReadVersion from);

bool dataset_compact_files(const std::filesystem::path& dataset_path, const CompactionOptions& options,
                           CompactionMetrics& metrics, std::uint64_t& new_version, std::string& error,
                           ReadVersion read_version) {
    // Planned again from the latest version when a delete or update rewrote a fragment meanwhile.
    return retry_from_read_version(
        read_version,
        [&](ReadVersion from) { return compact_once(dataset_path, options, metrics, new_version, error, from); },
        error);
}

namespace {

constexpr const char* kFragReuseIndexName = "__lance_frag_reuse";

// The planner over the fragments of `manifest`: Lance's candidacy, runs, bins and source budgets. Each bin
// is a list of positions in manifest.fragments, in order.
bool plan_bins(const pb::Manifest& manifest, const CompactionOptions& options,
               std::vector<std::vector<std::size_t>>& bins, std::string& error) {
    bins.clear();
    for (const auto& [name, value] :
         {std::pair<const char*, std::optional<std::uint64_t>>{"max_source_fragments", options.max_source_fragments},
          {"max_source_rows", options.max_source_rows},
          {"max_source_bytes", options.max_source_bytes}}) {
        if (value && *value == 0U) {
            error = std::string("Invalid user input: CompactionOptions::") + name +
                    " must be greater than 0 (use None for no limit)";
            return false;
        }
    }
    // A threshold of 100% is no materializing at all (Lance's CompactionOptions::validate).
    const bool materialize = options.materialize_deletions && options.materialize_deletions_threshold < 1.0;
    const std::set<std::uint64_t> excluded(options.excluded_fragment_ids.begin(), options.excluded_fragment_ids.end());
    const auto target = std::max<std::uint64_t>(options.target_rows_per_fragment, 1U);
    auto rows_of = [](const pb::DataFragment& f) {
        return f.physical_rows - (f.deletion_file.present ? f.deletion_file.num_deleted_rows : 0U);
    };
    // Lance's candidacy: a fragment with more of its rows deleted than the threshold is rewritten even
    // alone; one with fewer physical rows than the target, only together with neighbours.
    auto itself = [&](const pb::DataFragment& f) {
        return materialize && f.deletion_file.present && f.physical_rows != 0U &&
               static_cast<float>(f.deletion_file.num_deleted_rows) / static_cast<float>(f.physical_rows) >
                   static_cast<float>(options.materialize_deletions_threshold);
    };
    auto candidate = [&](const pb::DataFragment& f) { return itself(f) || f.physical_rows < target; };
    // The indexes covering a fragment: Lance never puts fragments covered by different ones in one bin
    // (an indexed fragment with an unindexed one).
    auto covering = [&](const pb::DataFragment& f) {
        std::vector<std::size_t> out;
        for (std::size_t k = 0; k < manifest.indices.size(); ++k) {
            const auto& ids = manifest.indices[k].fragment_ids;
            if (std::binary_search(ids.begin(), ids.end(), static_cast<std::uint32_t>(f.id))) {
                out.push_back(k);
            }
        }
        return out;
    };
    // Lance's planner: runs of adjacent candidates with the same index coverage (an excluded fragment, or one
    // that is no candidate, ends a run); a run of one fragment that only wants neighbours is dropped; the rest
    // are split where a piece has reached the target and what is left can reach it too (split_for_size), so a
    // task may hold more than the target, never less when it can be avoided.
    std::vector<std::vector<std::size_t>> runs;
    std::vector<std::size_t> run;
    std::vector<std::size_t> run_indices;
    auto close_run = [&] {
        if (run.size() > 1U || (run.size() == 1U && itself(manifest.fragments[run.front()]))) {
            runs.push_back(run);
        }
        run.clear();
    };
    for (std::size_t i = 0; i < manifest.fragments.size(); ++i) {
        const auto& f = manifest.fragments[i];
        if (excluded.count(f.id) != 0U || !candidate(f)) {
            close_run();
            continue;
        }
        auto indices = covering(f);
        if (!run.empty() && indices != run_indices) {
            close_run();
        }
        run_indices = std::move(indices);
        run.push_back(i);
    }
    close_run();
    for (const auto& r : runs) {
        std::uint64_t remaining = 0;
        for (const auto m : r) {
            remaining += rows_of(manifest.fragments[m]);
        }
        std::vector<std::size_t> piece;
        std::uint64_t piece_rows = 0;
        for (const auto m : r) {
            const auto rows = rows_of(manifest.fragments[m]);
            piece.push_back(m);
            piece_rows += rows;
            remaining -= rows;
            if (piece_rows >= target && remaining > 0U && remaining >= target) {
                bins.push_back(std::move(piece));
                piece.clear();
                piece_rows = 0;
            }
        }
        if (!piece.empty()) {
            bins.push_back(std::move(piece));
        }
    }
    // Lance's source budgets: whole tasks, in order, until the next one would exceed any of them.
    if (options.max_source_fragments || options.max_source_rows || options.max_source_bytes) {
        std::set<std::int32_t> schema_ids;
        for (const auto& field : manifest.fields) {
            schema_ids.insert(field.id);
        }
        std::uint64_t fragments = 0;
        std::uint64_t rows = 0;
        std::uint64_t bytes = 0;
        std::size_t keep = 0;
        for (; keep < bins.size(); ++keep) {
            for (const auto m : bins[keep]) {
                const auto& f = manifest.fragments[m];
                ++fragments;
                rows += rows_of(f);
                for (const auto& file : f.files) {
                    // A file of dropped columns only is not read, so not counted.
                    if (std::any_of(file.fields.begin(), file.fields.end(),
                                    [&](std::int32_t id) { return schema_ids.count(id) != 0U; })) {
                        bytes += file.file_size_bytes;
                    }
                }
            }
            if ((options.max_source_fragments && fragments > *options.max_source_fragments) ||
                (options.max_source_rows && rows > *options.max_source_rows) ||
                (options.max_source_bytes && bytes > *options.max_source_bytes)) {
                break;
            }
        }
        bins.resize(keep);
    }
    return true;
}

// One compaction task's body: the live rows of the fragments at `members` (positions in manifest.fragments
// of version `version`) written into new data files. Uncommitted; the new fragments come back with no id.
bool rewrite_members(const std::filesystem::path& dataset_path, const pb::Manifest& manifest, std::uint64_t version,
                     const std::vector<std::size_t>& members, const CompactionOptions& options,
                     std::vector<pb::DataFragment>& created, std::string& error) {
    const bool stable = is_stable(manifest);
    const auto& old = manifest.fragments;
    std::vector<std::uint64_t> ids;
    std::vector<std::uint64_t> bin_ids;
    std::vector<std::uint64_t> bin_created;
    std::vector<std::uint64_t> bin_updated;
    for (const auto m : members) {
        ids.push_back(old[m].id);
        if (stable && !live_row_meta(dataset_path, manifest, old[m], bin_ids, bin_created, bin_updated, error)) {
            return false;
        }
    }
    const std::int64_t batch_rows = static_cast<std::int64_t>(options.batch_size != 0U ? options.batch_size : 8192U);
    LanceScanRequest request;
    request.has_version = true;
    request.version = version;
    request.fragment_ids = &ids;
    OwnedSchema schema;
    OwnedBatches batches;
    if (!scan(dataset_path, request, schema, batches, error)) {
        return false;
    }
    StagedFiles staged;
    if (!staged.open(dataset_path, true, 0, error)) {
        return false;
    }
    staged.set_max_bytes(options.max_bytes_per_file);
    for (auto& b : batches.v) {
        if (b.length == 0) {
            continue;
        }
        if (options.max_bytes_per_file == 0U || b.length <= batch_rows) {
            if (!staged.write(b, schema.s, error)) {
                return false;
            }
            continue;
        }
        // `batch_size` rows at a time, so the byte limit can cut between them.
        auto shared = std::make_shared<SharedBatch>(std::move(b));
        for (std::int64_t at = 0; at < shared->array.length; at += batch_rows) {
            ArrowArray piece = slice_batch(shared, at, std::min(batch_rows, shared->array.length - at));
            const bool ok = staged.write(piece, schema.s, error);
            if (piece.release != nullptr) {
                piece.release(&piece);
            }
            if (!ok) {
                return false;
            }
        }
    }
    if (!staged.finish(error)) {
        return false;
    }
    const auto first_created = created.size();
    for (const auto& f : staged.files()) {
        if (f.rows != 0U) {
            created.push_back(make_data_fragment(staged.mapping(), f, 0));
        }
    }
    if (stable) {
        std::uint64_t unused_next_row_id = 0;  // every row of a compaction keeps its id
        if (!stamp_fragments(created, first_created, bin_ids, bin_created, bin_updated, unused_next_row_id,
                             version + 1U, error)) {
            return false;
        }
    }
    return true;
}

// Lance's remap of an index's coverage by a deferred compaction's groups: a group the coverage held whole
// swaps its old fragments for its new ones; one it held only in part loses them.
void remap_coverage(std::vector<std::uint32_t>& ids,
                    const std::vector<std::pair<std::vector<std::uint32_t>, std::vector<std::uint32_t>>>& groups) {
    std::set<std::uint32_t> covered(ids.begin(), ids.end());
    for (const auto& [old_ids, new_ids] : groups) {
        std::size_t removed = 0;
        for (const auto id : old_ids) {
            removed += covered.erase(id);
        }
        if (removed == old_ids.size() && removed != 0U) {
            covered.insert(new_ids.begin(), new_ids.end());
        }
    }
    ids.assign(covered.begin(), covered.end());
}

}  // namespace

namespace {

/// The planner's tasks of `read_version` (the latest when none is given).
bool compact_plan_from(const std::filesystem::path& dataset_path, const CompactionOptions& options,
                       ReadVersion from, std::uint64_t& read_version, std::vector<std::vector<std::uint64_t>>& tasks,
                       std::string& error) {
    error.clear();
    tasks.clear();
    pb::Manifest manifest;
    if (!load_read_version(dataset_path, from, manifest, read_version, error)) {
        return false;
    }
    std::vector<std::vector<std::size_t>> bins;
    if (!plan_bins(manifest, options, bins, error)) {
        return false;
    }
    for (const auto& bin : bins) {
        std::vector<std::uint64_t> ids;
        for (const auto m : bin) {
            ids.push_back(manifest.fragments[m].id);
        }
        tasks.push_back(std::move(ids));
    }
    return true;
}

}  // namespace

bool dataset_compact_plan(const std::filesystem::path& dataset_path, const CompactionOptions& options,
                          std::uint64_t& read_version, std::vector<std::vector<std::uint64_t>>& tasks,
                          std::string& error) {
    return compact_plan_from(dataset_path, options, std::nullopt, read_version, tasks, error);
}

bool dataset_compact_execute(const std::filesystem::path& dataset_path, const CompactionOptions& options,
                             std::uint64_t read_version, const std::vector<std::uint64_t>& fragment_ids,
                             CompactionRewrite& out, std::string& error) {
    error.clear();
    out = {};
    pb::Manifest manifest;
    if (!load_manifest_version(dataset_path, read_version, manifest, error)) {
        return false;
    }
    std::vector<std::size_t> members;
    for (const auto id : fragment_ids) {
        const auto it = std::find_if(manifest.fragments.begin(), manifest.fragments.end(),
                                     [&](const pb::DataFragment& f) { return f.id == id; });
        if (it == manifest.fragments.end()) {
            error = "fragment " + std::to_string(id) + " is not in version " + std::to_string(read_version);
            return false;
        }
        members.push_back(static_cast<std::size_t>(it - manifest.fragments.begin()));
    }
    std::sort(members.begin(), members.end());
    members.erase(std::unique(members.begin(), members.end()), members.end());
    std::vector<pb::DataFragment> created;
    if (!rewrite_members(dataset_path, manifest, read_version, members, options, created, error)) {
        return false;
    }
    for (const auto m : members) {
        out.old_fragment_ids.push_back(manifest.fragments[m].id);
    }
    for (const auto& f : created) {
        out.new_fragments.push_back(pb::encode_data_fragment(f));
    }
    return true;
}

namespace {

/// Committing a compaction's rewrites, as Lance does, in named steps: check and gather the
/// rewrites (the fragments they replace, the new ones, the metrics), a conflict check against the
/// latest version, a version reserving the new fragments' ids, the rewrite on top of it (the new
/// fragments numbered and in place, the deletion flags), the indexes (Lance's deferred remap
/// through the fragment reuse index, or the rewritten fragments leaving their coverage), the
/// commit, then the indexes taking the compacted fragments back in.
class CompactCommit {
public:
    CompactCommit(const std::filesystem::path& dataset_path, const CompactionOptions& options,
                  std::uint64_t read_version, const std::vector<CompactionRewrite>& rewrites,
                  CompactionMetrics& metrics, std::string& error)
        : path_(dataset_path), options_(options), read_version_(read_version), rewrites_(rewrites),
          metrics_(metrics), error_(error) {}

    bool run(std::uint64_t& new_version) {
        error_.clear();
        metrics_ = {};
        new_version = read_version_;
        if (std::all_of(rewrites_.begin(), rewrites_.end(),
                        [](const CompactionRewrite& r) { return r.old_fragment_ids.empty(); })) {
            return true;
        }
        if (!load_manifest_version(path_, read_version_, original_, error_)) {
            return false;
        }
        if (options_.defer_index_remap && is_stable(original_)) {
            error_ = "defer_index_remap is not supported on a dataset with stable row ids";
            return false;
        }
        if (!gather_rewrites() || !check_latest() || !reserve(new_version) || !place_new_fragments()) {
            return false;
        }
        if (options_.defer_index_remap ? !remap_deferred() : !leave_index_coverage()) {
            return false;
        }
        manifest_.operation = pb::Manifest::Operation::Rewrite;
        if (!commit(path_, std::move(manifest_), new_version, error_, false)) {
            return false;
        }
        if (options_.defer_index_remap || !options_.reindex || affected_.empty()) {
            return true;
        }
        reindex(new_version);
        return true;
    }

private:
    const pb::DataFragment* original_fragment(std::uint64_t id) const {
        const auto it = std::find_if(original_.fragments.begin(), original_.fragments.end(),
                                     [&](const pb::DataFragment& f) { return f.id == id; });
        return it == original_.fragments.end() ? nullptr : &*it;
    }

    bool rewritten(std::uint64_t id) const {
        return std::find(rewritten_ids_.begin(), rewritten_ids_.end(), id) != rewritten_ids_.end();
    }

    /// The `k`-th new fragment, once in place at the end of the manifest.
    const pb::DataFragment& new_fragment(std::size_t k) const {
        return manifest_.fragments[manifest_.fragments.size() - created_count_ + k];
    }

    /// The rewritten fragments, and the new ones (their messages decoded, ids assigned later).
    bool gather_rewrites() {
        for (const auto& rewrite : rewrites_) {
            for (const auto id : rewrite.old_fragment_ids) {
                const auto* f = original_fragment(id);
                if (f == nullptr) {
                    error_ = "fragment " + std::to_string(id) + " is not in version " + std::to_string(read_version_);
                    return false;
                }
                rewritten_ids_.push_back(id);
                // Lance counts a fragment's deletion file among the files a compaction removes.
                metrics_.files_removed += f->files.size() + (f->deletion_file.present ? 1U : 0U);
            }
            for (const auto& message : rewrite.new_fragments) {
                pb::DataFragment f;
                if (!pb::decode_data_fragment(message, f)) {
                    error_ = "a rewritten fragment is malformed";
                    return false;
                }
                created_.push_back(std::move(f));
            }
            created_per_rewrite_.push_back(rewrite.new_fragments.size());
        }
        created_count_ = created_.size();
        metrics_.fragments_removed = rewritten_ids_.size();
        metrics_.fragments_added = created_.size();
        metrics_.files_added = created_.size();
        return true;
    }

    /// The first rewritten fragment that `current` no longer holds as the read version does: a
    /// writer changed it since.
    std::optional<std::uint64_t> changed_rewrite(const pb::Manifest& current) const {
        for (const auto id : rewritten_ids_) {
            const auto now = std::find_if(current.fragments.begin(), current.fragments.end(),
                                          [&](const pb::DataFragment& f) { return f.id == id; });
            if (now == current.fragments.end() ||
                pb::encode_data_fragment(*now) != pb::encode_data_fragment(*original_fragment(id))) {
                return id;
            }
        }
        return std::nullopt;
    }

    bool conflict_in(const pb::Manifest& current) {
        if (const auto changed = changed_rewrite(current)) {
            error_ = "commit conflict: fragment " + std::to_string(*changed) + " changed during the compaction";
            return true;
        }
        return false;
    }

    /// As Lance commits a compaction: first a version reserving the new fragments' ids, then the
    /// rewrite on top of it. A fragment it rewrote that a writer changed in between makes it a
    /// conflict, to be planned again. That is checked first, so a conflict known before the
    /// reservation leaves no reserved version behind.
    bool check_latest() {
        pb::Manifest latest;
        std::uint64_t latest_version = 0;
        return load_latest_manifest(path_, latest, latest_version, error_) && !conflict_in(latest);
    }

    bool reserve(std::uint64_t& new_version) {
        pb::Manifest reserve = original_;
        reserve.operation = pb::Manifest::Operation::Reserve;
        reserve.reserved_fragments = static_cast<std::uint32_t>(created_.size());
        if (!created_.empty()) {
            note_fragment_id(reserve, next_fragment_id(original_) + created_.size() - 1U);
        }
        if (!commit_next_version(path_, std::move(reserve), reserved_version_, error_)) {
            return false;
        }
        new_version = reserved_version_;
        return load_manifest_version(path_, reserved_version_, manifest_, error_) && !conflict_in(manifest_);
    }

    /// The new fragments numbered from the reserved ids and put in place of the rewritten ones; the
    /// deletion-file flags dropped when no fragment has deletions left.
    bool place_new_fragments() {
        const std::uint64_t first_new_id = manifest_.max_fragment_id + 1U - created_.size();
        for (std::size_t k = 0; k < created_.size(); ++k) {
            created_[k].id = first_new_id + k;
        }
        std::erase_if(manifest_.fragments, [&](const pb::DataFragment& f) { return rewritten(f.id); });
        for (auto& f : created_) {
            manifest_.fragments.push_back(std::move(f));
        }
        const bool deletions = std::any_of(manifest_.fragments.begin(), manifest_.fragments.end(),
                                           [](const pb::DataFragment& f) { return f.deletion_file.present; });
        if (!deletions) {
            manifest_.reader_feature_flags &= ~pb::kFlagDeletionFiles;
            manifest_.writer_feature_flags &= ~pb::kFlagDeletionFiles;
        }
        return true;
    }

    using CoverageGroup = std::pair<std::vector<std::uint32_t>, std::vector<std::uint32_t>>;

    /// One rewritten fragment into its reuse group: its surviving row addresses, its row counts.
    bool add_old_fragment(std::uint64_t id, FragReuseWriteGroup& group, CoverageGroup& coverage) {
        const auto& f = *original_fragment(id);
        std::vector<std::uint32_t> deleted;
        if (f.deletion_file.present &&
            !read_manifest_deletion_vector(path_, original_, f.id, f.deletion_file, deleted, error_)) {
            return false;
        }
        for (std::uint64_t offset = 0; offset < f.physical_rows; ++offset) {
            if (!std::binary_search(deleted.begin(), deleted.end(), static_cast<std::uint32_t>(offset))) {
                group.changed_row_addrs.push_back((f.id << 32U) | offset);
            }
        }
        group.old_fragments.push_back({f.id, f.physical_rows,
                                       f.deletion_file.present ? f.deletion_file.num_deleted_rows : 0U});
        coverage.first.push_back(static_cast<std::uint32_t>(f.id));
        return true;
    }

    /// Lance's deferred remap, in the rewrite's own version: the groups (surviving row addresses
    /// and digests) go into the fragment reuse index, and each index's coverage moves to the new
    /// fragments as the reader will remap it. The rewritten rows keep their old addresses in the
    /// indexes.
    bool remap_deferred() {
        std::vector<FragReuseWriteGroup> groups;
        std::vector<CoverageGroup> coverage_groups;
        std::vector<std::uint32_t> new_ids;
        std::size_t at = 0;
        for (std::size_t r = 0; r < rewrites_.size(); ++r) {
            FragReuseWriteGroup group;
            CoverageGroup coverage_group;
            for (const auto id : rewrites_[r].old_fragment_ids) {
                if (!add_old_fragment(id, group, coverage_group)) {
                    return false;
                }
            }
            for (std::size_t k = 0; k < created_per_rewrite_[r]; ++k, ++at) {
                const auto& f = new_fragment(at);
                group.new_fragments.push_back({f.id, f.physical_rows, 0U});
                coverage_group.second.push_back(static_cast<std::uint32_t>(f.id));
                new_ids.push_back(static_cast<std::uint32_t>(f.id));
            }
            groups.push_back(std::move(group));
            coverage_groups.push_back(std::move(coverage_group));
        }
        for (auto& index : manifest_.indices) {
            if (is_system_index(index) || !index.has_fragment_bitmap) {
                continue;
            }
            const auto before = index.fragment_ids;
            remap_coverage(index.fragment_ids, coverage_groups);
            index.fragment_bitmap_changed = index.fragment_bitmap_changed || index.fragment_ids != before;
        }
        return write_reuse_index(groups, std::move(new_ids));
    }

    /// The fragment reuse index: its previous versions, this one, and the coverage of the new
    /// fragments (the earlier ones it covered, less those this compaction rewrote).
    bool write_reuse_index(const std::vector<FragReuseWriteGroup>& groups, std::vector<std::uint32_t> coverage) {
        const pb::IndexMetadata* prior = nullptr;
        for (const auto& index : original_.indices) {
            if (index.name == kFragReuseIndexName) {
                prior = &index;
            }
        }
        if (prior != nullptr) {
            for (const auto id : prior->fragment_ids) {
                if (!rewritten(id)) {
                    coverage.push_back(id);
                }
            }
        }
        pb::IndexMetadata entry;
        if (!fragment_reuse_index_entry(prior, reserved_version_ + 1U, groups, coverage, entry, error_)) {
            return false;
        }
        std::erase_if(manifest_.indices, [](const pb::IndexMetadata& index) {
            return index.name == kFragReuseIndexName;
        });
        manifest_.indices.push_back(std::move(entry));
        return true;
    }

    /// Lance 15 does not remap an index that declares covering fields (no builder writes the carried values):
    /// it is left as it was, its coverage naming the old fragments, and the rewritten rows are scanned
    /// (remap.rs `RemapResult::Drop`).
    static bool withdrawn_from_remap(const pb::IndexMetadata& index) {
        return !index.covering_fields.empty() && lance_compat() == LanceCompat::Lance15;
    }

    /// An index keeps covering the fragments the compaction left alone. Those it rewrote leave its
    /// coverage -- it points at their rows' old addresses -- and Lance scans them instead.
    bool leave_index_coverage() {
        std::vector<pb::IndexMetadata> withdrawn;
        for (const auto& index : manifest_.indices) {
            const bool touched = std::any_of(index.fragment_ids.begin(), index.fragment_ids.end(),
                                             [&](std::uint32_t id) { return rewritten(id); });
            if (withdrawn_from_remap(index)) {
                withdrawn.push_back(index);
            }
            if (!touched || is_system_index(index) || withdrawn_from_remap(index)) {
                continue;
            }
            // Lance does not remap a zone map: the rewritten fragments leave it until optimize_indices.
            const bool zone_map = index.details_type_url.find("ZoneMap") != std::string::npos;
            if (!zone_map && std::find(affected_.begin(), affected_.end(), index.name) == affected_.end()) {
                affected_.push_back(index.name);
            }
            note_take_back(index);
        }
        drop_fragments_from_indices(manifest_.indices, rewritten_ids_);
        for (auto& index : manifest_.indices) {
            for (const auto& kept : withdrawn) {
                if (index.uuid == kept.uuid) {
                    index = kept;
                }
            }
        }
        return true;
    }

    /// The new fragments of each rewrite whose old fragments `index` covered all of (Lance remaps
    /// just those into it; the planner does not mix covered and uncovered fragments in one rewrite).
    void note_take_back(const pb::IndexMetadata& index) {
        auto& take_back = take_back_by_index_[index.name];
        const std::set<std::uint32_t> had(index.fragment_ids.begin(), index.fragment_ids.end());
        std::size_t at = 0;
        for (std::size_t r = 0; r < rewrites_.size(); ++r) {
            const auto& old_ids = rewrites_[r].old_fragment_ids;
            const bool all = std::all_of(old_ids.begin(), old_ids.end(), [&](std::uint64_t id) {
                return had.count(static_cast<std::uint32_t>(id)) != 0U;
            });
            for (std::size_t k = 0; k < created_per_rewrite_[r]; ++k, ++at) {
                if (all) {
                    take_back.insert(new_fragment(at).id);
                }
            }
        }
    }

    /// The indexes take the compacted fragments back in: all together, or one by one when one of
    /// them cannot be rebuilt (its coverage then stays narrower; the rows are scanned, never lost).
    void reindex(std::uint64_t& new_version) {
        OptimizeIndicesOptions reindex;
        reindex.index_names = affected_;
        reindex.only_fragments = take_back_by_index_;
        OptimizeIndicesResult done;
        std::string why;
        if (dataset_optimize_indices(path_, reindex, done, why)) {
            metrics_.indexes_reindexed = done.optimized;
            new_version = done.version;
            return;
        }
        for (const auto& name : affected_) {
            reindex.index_names = {name};
            if (dataset_optimize_indices(path_, reindex, done, why)) {
                metrics_.indexes_reindexed.insert(metrics_.indexes_reindexed.end(), done.optimized.begin(),
                                                  done.optimized.end());
                new_version = done.version;
            } else {
                metrics_.indexes_not_reindexed.push_back(name);
            }
        }
    }

    const std::filesystem::path& path_;
    const CompactionOptions& options_;
    const std::uint64_t read_version_;
    const std::vector<CompactionRewrite>& rewrites_;
    CompactionMetrics& metrics_;
    std::string& error_;

    pb::Manifest original_;
    std::vector<std::uint64_t> rewritten_ids_;
    std::vector<pb::DataFragment> created_;
    std::size_t created_count_ = 0;
    std::vector<std::size_t> created_per_rewrite_;
    std::uint64_t reserved_version_ = 0;
    pb::Manifest manifest_;
    std::vector<std::string> affected_;
    std::map<std::string, std::set<std::uint64_t>> take_back_by_index_;
};

}  // namespace

bool dataset_compact_commit(const std::filesystem::path& dataset_path, const CompactionOptions& options,
                            std::uint64_t read_version, const std::vector<CompactionRewrite>& rewrites,
                            CompactionMetrics& metrics, std::uint64_t& new_version, std::string& error) {
    return CompactCommit(dataset_path, options, read_version, rewrites, metrics, error).run(new_version);
}

bool compact_once(const std::filesystem::path& dataset_path, const CompactionOptions& options,
                  CompactionMetrics& metrics, std::uint64_t& new_version, std::string& error, ReadVersion from) {
    // Eager compaction: the planner's tasks, each rewritten, then all committed as one version.
    std::uint64_t read_version = 0;
    std::vector<std::vector<std::uint64_t>> tasks;
    if (!compact_plan_from(dataset_path, options, from, read_version, tasks, error)) {
        return false;
    }
    new_version = read_version;
    std::vector<CompactionRewrite> rewrites;
    for (const auto& task : tasks) {
        CompactionRewrite rewrite;
        if (!dataset_compact_execute(dataset_path, options, read_version, task, rewrite, error)) {
            return false;
        }
        rewrites.push_back(std::move(rewrite));
    }
    return dataset_compact_commit(dataset_path, options, read_version, rewrites, metrics, new_version, error);
}


// ── one fragment, uncommitted ────────────────────────────────────────────────────────────────────

namespace {

bool fragment_of(const std::filesystem::path& path, std::uint64_t version, std::uint64_t fragment_id,
                 pb::Manifest& manifest, pb::DataFragment*& fragment, std::string& error) {
    if (!load_manifest_version(path, version, manifest, error)) {
        return false;
    }
    fragment = nullptr;
    for (auto& f : manifest.fragments) {
        if (f.id == fragment_id) {
            fragment = &f;
        }
    }
    if (fragment == nullptr) {
        error = "Fragment " + std::to_string(fragment_id) + " not found";
        return false;
    }
    return true;
}

}  // namespace

bool fragment_delete_rows(const std::filesystem::path& dataset_path, std::uint64_t version, std::uint64_t fragment_id,
                          const std::string* predicate, const std::vector<std::uint32_t>& offsets,
                          std::vector<std::uint8_t>& fragment_out, bool& emptied, std::string& error) {
    error.clear();
    emptied = false;
    pb::Manifest manifest;
    pb::DataFragment* fragment = nullptr;
    if (!fragment_of(dataset_path, version, fragment_id, manifest, fragment, error)) {
        return false;
    }
    std::vector<std::uint32_t> rows;
    if (!read_manifest_deletion_vector(dataset_path, manifest, fragment->id, fragment->deletion_file, rows, error)) {
        return false;
    }
    const auto before = rows.size();
    if (predicate != nullptr) {
        LanceScanRequest request;
        request.has_version = true;
        request.version = version;
        const std::vector<std::string> none;
        request.columns = &none;
        request.with_row_address = true;
        request.filter = predicate;
        request.index_candidates = nano_lance::index_candidates;
        const std::vector<std::uint64_t> only{fragment_id};
        request.fragment_ids = &only;
        OwnedSchema schema;
        OwnedBatches batches;
        if (!scan(dataset_path, request, schema, batches, error)) {
            return false;
        }
        for (const auto& b : batches.v) {
            const ArrowArray* addr = b.children[b.n_children - 1];
            const auto* values = static_cast<const std::uint64_t*>(addr->buffers[1]) + addr->offset;
            for (int64_t i = 0; i < b.length; ++i) {
                rows.push_back(static_cast<std::uint32_t>(values[i] & 0xFFFFFFFFULL));
            }
        }
    } else {
        for (const auto o : offsets) {
            if (o >= fragment->physical_rows) {
                error = "Invalid user input: row offset " + std::to_string(o) + " is out of range for fragment " +
                        std::to_string(fragment_id) + " with " + std::to_string(fragment->physical_rows) +
                        " physical rows";
                return false;
            }
            rows.push_back(o);
        }
    }
    std::sort(rows.begin(), rows.end());
    rows.erase(std::unique(rows.begin(), rows.end()), rows.end());
    if (rows.size() >= fragment->physical_rows) {
        emptied = true;
        return true;
    }
    if (rows.size() != before &&
        !write_deletion_file(dataset_path, fragment->id, version, rows, fragment->deletion_file, error)) {
        return false;
    }
    fragment_out = pb::encode_data_fragment(*fragment);
    return true;
}

bool fragment_add_columns_sql(const std::filesystem::path& dataset_path, std::uint64_t version,
                              std::uint64_t fragment_id,
                              const std::vector<std::pair<std::string, std::string>>& columns,
                              std::int32_t max_field_id, std::vector<std::uint8_t>& fragment_out,
                              std::vector<std::vector<std::uint8_t>>& new_fields, std::string& error) {
    error.clear();
    new_fields.clear();
    pb::Manifest manifest;
    pb::DataFragment* fragment = nullptr;
    if (!fragment_of(dataset_path, version, fragment_id, manifest, fragment, error)) {
        return false;
    }
    StagedFiles staged;
    if (!staged.open(dataset_path, false, std::max(max_field_id, nano_lance::max_field_id(manifest)) + 1, error) ||
        !write_sql_columns(dataset_path, manifest, version, {fragment_id}, columns, staged, error)) {
        return false;
    }
    if (staged.files().size() != 1U || staged.files().front().rows != fragment->physical_rows) {
        error = "the new columns do not cover fragment " + std::to_string(fragment_id);
        return false;
    }
    fragment->files.push_back(make_data_fragment(staged.mapping(), staged.files().front(), fragment->id).files.front());
    for (const auto& f : staged.mapping().fields) {
        new_fields.push_back(pb::encode_field(make_manifest_field(f)));
    }
    fragment_out = pb::encode_data_fragment(*fragment);
    return true;
}

bool fragment_write_columns(const std::filesystem::path& dataset_path, std::uint64_t version,
                            std::uint64_t fragment_id, ArrowArrayStream& stream, bool replace,
                            std::int32_t max_field_id, std::vector<std::uint8_t>& fragment_out,
                            std::vector<std::vector<std::uint8_t>>& new_fields,
                            std::vector<std::int32_t>& fields_written, std::string& error) {
    struct Release {
        ArrowArrayStream* s;
        ~Release() {
            if (s->release != nullptr) {
                s->release(s);
            }
        }
    } release{&stream};
    error.clear();
    new_fields.clear();
    fields_written.clear();
    pb::Manifest manifest;
    pb::DataFragment* fragment = nullptr;
    if (!fragment_of(dataset_path, version, fragment_id, manifest, fragment, error)) {
        return false;
    }
    OwnedSchema schema;
    if (stream.get_schema(&stream, &schema.s) != 0) {
        error = "failed to read the stream's schema";
        return false;
    }
    std::vector<std::string> names;
    for (int64_t i = 0; i < schema.s.n_children; ++i) {
        names.emplace_back(schema.s.children[i]->name != nullptr ? schema.s.children[i]->name : "");
    }
    if (!replace && !check_new_names(manifest, names, error)) {
        return false;
    }
    StagedFiles staged;
    if (!staged.open(dataset_path, replace, std::max(max_field_id, nano_lance::max_field_id(manifest)) + 1, error)) {
        return false;
    }
    if (replace && !staged.project(names, error)) {
        return false;
    }
    std::uint64_t rows = 0;
    for (;;) {
        ArrowArray b{};
        if (stream.get_next(&stream, &b) != 0) {
            error = "reading the stream failed";
            return false;
        }
        if (b.release == nullptr) {
            break;
        }
        rows += static_cast<std::uint64_t>(b.length);
        const bool ok = staged.write(b, schema.s, error);
        if (b.release != nullptr) {
            b.release(&b);
        }
        if (!ok) {
            return false;
        }
    }
    if (rows != fragment->physical_rows) {
        error = "the new columns have " + std::to_string(rows) + " rows for fragment " + std::to_string(fragment_id) +
                " of " + std::to_string(fragment->physical_rows);
        return false;
    }
    if (!staged.cut(error, true)) {
        return false;
    }
    if (staged.files().size() != 1U) {
        error = "wrote " + std::to_string(staged.files().size()) + " files for one fragment";
        return false;
    }
    auto file = make_data_fragment(staged.mapping(), staged.files().front(), fragment->id).files.front();
    for (const auto& f : staged.mapping().fields) {
        fields_written.push_back(f.id);
        if (!replace) {
            new_fields.push_back(pb::encode_field(make_manifest_field(f)));
        }
    }
    if (replace) {
        const std::set<std::int32_t> rewritten(fields_written.begin(), fields_written.end());
        for (auto& old : fragment->files) {
            for (auto& id : old.fields) {
                if (rewritten.count(id) != 0U) {
                    id = -2;  // tombstoned: the new file answers for it
                }
            }
        }
    }
    fragment->files.push_back(std::move(file));
    fragment_out = pb::encode_data_fragment(*fragment);
    return true;
}

}  // namespace nano_lance
