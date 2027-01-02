// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Yoav Bendor
//
// The transaction file of a commit, as Lance writes one (`_transactions/{read_version}-{uuid}.txn`,
// a lance.table.Transaction message). Lance reads the transactions of the versions committed since
// a writer's read version to decide whether its change still applies (and fails outright when one
// has none), so every version nanolance commits carries one. The operation is read off the change
// from the version before -- fragments added, deletion files changed, fragments replaced, schema,
// indices, config -- except where the change alone cannot say (an overwrite, a restore, a
// compaction: the commit says so in Manifest::operation).

#include "base/utf8_path.hpp"
#include "base/uuid.hpp"
#include "nanolance/work_stats.hpp"
#include "table/transaction_file.hpp"

#include "nanolance/byte_sink.hpp"

#include "nanolance/manifest_reader.hpp"

#include <algorithm>
#include <functional>
#include <cstdio>
#include <fstream>
#include <map>
#include <optional>
#include <random>
#include <set>

namespace nano_lance {
namespace {

using Bytes = std::vector<std::uint8_t>;

// ── protobuf, by hand: Transaction is written, never read, here ──────────────────────────────────

void varint(Bytes& out, std::uint64_t v) {
    while (v >= 0x80U) {
        out.push_back(static_cast<std::uint8_t>(v | 0x80U));
        v >>= 7U;
    }
    out.push_back(static_cast<std::uint8_t>(v));
}

void tag(Bytes& out, std::uint32_t field, std::uint32_t wire_type) { varint(out, (field << 3U) | wire_type); }

void put_uint(Bytes& out, std::uint32_t field, std::uint64_t v) {
    if (v != 0U) {  // proto3: zero is left out
        tag(out, field, 0);
        varint(out, v);
    }
}

void put_bytes(Bytes& out, std::uint32_t field, const std::uint8_t* data, std::size_t size) {
    tag(out, field, 2);
    varint(out, size);
    out.insert(out.end(), data, data + size);
}
void put_bytes(Bytes& out, std::uint32_t field, const Bytes& b) { put_bytes(out, field, b.data(), b.size()); }
void put_string(Bytes& out, std::uint32_t field, const std::string& s) {
    if (!s.empty()) {
        put_bytes(out, field, reinterpret_cast<const std::uint8_t*>(s.data()), s.size());
    }
}
/// A map entry (key 1, value 2), always written (an empty value is still an entry).
void put_entry(Bytes& out, std::uint32_t field, const std::string& key, const std::uint8_t* value, std::size_t size) {
    Bytes entry;
    put_string(entry, 1, key);
    put_bytes(entry, 2, value, size);
    put_bytes(out, field, entry);
}

Bytes fragment_bytes(const pb::DataFragment& f) { return pb::encode_data_fragment(f); }

void put_schema(Bytes& out, std::uint32_t field, const pb::Manifest& m) {
    for (const auto& f : m.fields) {
        put_bytes(out, field, pb::encode_field(f));
    }
}
void put_schema_metadata(Bytes& out, std::uint32_t field, const pb::Manifest& m) {
    for (const auto& [k, v] : m.schema_metadata) {
        put_entry(out, field, k, v.data(), v.size());
    }
}

/// UpdateMap: entries (key, value; no value = removed), merged into the existing map.
Bytes update_map(const std::map<std::string, std::string>& before, const std::map<std::string, std::string>& after) {
    Bytes out;
    for (const auto& [k, v] : after) {
        const auto it = before.find(k);
        if (it == before.end() || it->second != v) {
            Bytes entry;
            put_string(entry, 1, k);
            put_bytes(entry, 2, reinterpret_cast<const std::uint8_t*>(v.data()), v.size());
            put_bytes(out, 1, entry);
        }
    }
    for (const auto& [k, v] : before) {
        if (after.count(k) == 0U) {
            Bytes entry;
            put_string(entry, 1, k);  // no value: delete
            put_bytes(out, 1, entry);
        }
    }
    return out;
}

/// Lance's Project.preserves_nullability is false when a field became non-nullable.
bool project_tightens_nullability(const pb::Manifest& before, const pb::Manifest& after) {
    std::map<std::int32_t, bool> nullable;
    for (const auto& f : before.fields) {
        nullable[f.id] = f.nullable;
    }
    for (const auto& f : after.fields) {
        const auto it = nullable.find(f.id);
        if (it != nullable.end() && it->second && !f.nullable) {
            return true;
        }
    }
    return false;
}

/// Lance's merge_introduces_required_field (Merge.preserves_nullability is its negation): a new
/// field that is not nullable at the first new node of its path, or any new node under a
/// non-nullable top-level column.
bool merge_introduces_required_field(const pb::Manifest& before, const pb::Manifest& after) {
    const auto children = [](const pb::Manifest& m, std::int32_t parent) {
        std::vector<const pb::Field*> out;
        for (const auto& f : m.fields) {
            if (f.parent_id == parent) {
                out.push_back(&f);
            }
        }
        return out;
    };
    // (any new node, any first-new node non-nullable) below old_parent / new_parent.
    std::function<std::pair<bool, bool>(std::int32_t, std::int32_t)> subtree = [&](std::int32_t old_parent,
                                                                                    std::int32_t new_parent) {
        bool any_new = false;
        bool any_required = false;
        const auto old_children = children(before, old_parent);
        for (const auto* field : children(after, new_parent)) {
            const auto it = std::find_if(old_children.begin(), old_children.end(),
                                         [&](const pb::Field* o) { return o->name == field->name; });
            if (it != old_children.end()) {
                const auto [n, r] = subtree((*it)->id, field->id);
                any_new = any_new || n;
                any_required = any_required || r;
            } else {
                any_new = true;
                any_required = any_required || !field->nullable;
            }
        }
        return std::make_pair(any_new, any_required);
    };
    const auto old_top = children(before, -1);
    for (const auto* field : children(after, -1)) {
        const auto it = std::find_if(old_top.begin(), old_top.end(),
                                     [&](const pb::Field* o) { return o->name == field->name; });
        if (it == old_top.end()) {
            if (!field->nullable) {
                return true;
            }
            continue;
        }
        const auto [any_new, any_required] = subtree((*it)->id, field->id);
        if (any_required || (any_new && !field->nullable)) {
            return true;
        }
    }
    return false;
}

std::map<std::string, std::string> as_strings(const std::map<std::string, std::vector<std::uint8_t>>& m) {
    std::map<std::string, std::string> out;
    for (const auto& [k, v] : m) {
        out[k] = std::string(v.begin(), v.end());
    }
    return out;
}

/// A transaction's uuid, which names its file and is how a commit recognises its own manifest after a lost
/// response. Drawn afresh from the entropy source each call (new_uuid): a per-thread generator is copied into
/// every process a writer forks, and forked writers then named their transactions alike -- a loser read the
/// winner's manifest as its own and reported success with its rows lost.
std::string random_uuid() {
    const auto b = new_uuid();
    char s[37];
    std::snprintf(s, sizeof(s), "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x", b[0], b[1], b[2],
                  b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
    return s;
}

// ── the operation, from the change ─────────────────────────────────────────────────────────────────

constexpr std::uint32_t kAppend = 100, kDelete = 101, kOverwrite = 102, kCreateIndex = 103, kRewrite = 104,
                        kMerge = 105, kRestore = 106, kReserveFragments = 107, kUpdate = 108, kProject = 109,
                        kUpdateConfig = 110;

Bytes overwrite(const pb::Manifest& next, const std::map<std::string, std::string>& prior_config) {
    Bytes op;
    for (const auto& f : next.fragments) {
        put_bytes(op, 1, fragment_bytes(f));
    }
    put_schema(op, 2, next);
    put_schema_metadata(op, 3, next);
    for (const auto& [k, v] : next.config) {
        const auto it = prior_config.find(k);
        if (it == prior_config.end() || it->second != v) {
            put_entry(op, 4, k, reinterpret_cast<const std::uint8_t*>(v.data()), v.size());
        }
    }
    return op;
}

/// The operation's field number and message.
using Op = std::pair<std::uint32_t, Bytes>;

/// The operations a commit states (Manifest::operation) rather than leaves to be read off the change.
std::optional<Op> stated_operation(const pb::Manifest* parent, const pb::Manifest& next) {
    if (next.operation == pb::Manifest::Operation::Reserve) {
        Bytes op;
        put_uint(op, 1, next.reserved_fragments);
        return Op{kReserveFragments, op};
    }
    if (next.operation == pb::Manifest::Operation::Append) {
        Bytes op;
        for (std::size_t i = next.first_new_fragment; i < next.fragments.size(); ++i) {
            put_bytes(op, 1, fragment_bytes(next.fragments[i]));
        }
        return Op{kAppend, op};
    }
    if (next.operation == pb::Manifest::Operation::Restore) {
        Bytes op;
        put_uint(op, 1, next.restored_version);
        return Op{kRestore, op};
    }
    if (parent == nullptr || next.operation == pb::Manifest::Operation::Overwrite) {
        // (Without the version before, every config value is an upsert: the same table config.)
        return Op{kOverwrite,
                  overwrite(next, parent != nullptr ? parent->config : std::map<std::string, std::string>{})};
    }
    return std::nullopt;
}

/// How the fragments changed from one version to the next.
struct FragmentChanges {
    std::map<std::uint64_t, Bytes> before;  // the parent's fragments, encoded, by id
    std::vector<const pb::DataFragment*> added;
    std::vector<const pb::DataFragment*> changed;  // kept, with other bytes
    std::set<std::uint64_t> kept;
    std::vector<std::uint64_t> removed;
    bool files_changed = false;  // a kept fragment's data files differ (not only its deletions)
    std::set<std::uint32_t> fields_modified;
};

/// A kept fragment's data files that are new, and the fields they hold. (Files only removed -- those a
/// dropped column left empty -- change no data: a Project.)
void note_new_files(const pb::DataFragment& old, const pb::DataFragment& now, FragmentChanges& c) {
    std::set<std::string> old_files;
    for (const auto& file : old.files) {
        old_files.insert(file.path);
    }
    for (const auto& file : now.files) {
        if (old_files.count(file.path) != 0U) {
            continue;
        }
        c.files_changed = true;
        for (const auto id : file.fields) {
            if (id >= 0) {
                c.fields_modified.insert(static_cast<std::uint32_t>(id));
            }
        }
    }
}

FragmentChanges fragment_changes(const pb::Manifest& parent, const pb::Manifest& next) {
    FragmentChanges c;
    for (const auto& f : parent.fragments) {
        c.before[f.id] = fragment_bytes(f);
    }
    for (const auto& f : next.fragments) {
        const auto it = c.before.find(f.id);
        if (it == c.before.end()) {
            c.added.push_back(&f);
            continue;
        }
        c.kept.insert(f.id);
        if (fragment_bytes(f) != it->second) {
            c.changed.push_back(&f);
            const auto old = std::find_if(parent.fragments.begin(), parent.fragments.end(),
                                          [&](const pb::DataFragment& p) { return p.id == f.id; });
            note_new_files(*old, f, c);
        }
    }
    for (const auto& f : parent.fragments) {
        if (c.kept.count(f.id) == 0U) {
            c.removed.push_back(f.id);
        }
    }
    return c;
}

/// Whether only field metadata changed (Lance's update_field_metadata); if so, its UpdateConfig entries
/// (UpdateConfig field 9) go to `entries`.
bool only_field_metadata(const pb::Manifest& parent, const pb::Manifest& next, Bytes& entries) {
    bool only_metadata = parent.schema_metadata == next.schema_metadata;
    for (std::size_t i = 0; only_metadata && i < next.fields.size(); ++i) {
        pb::Field a = parent.fields[i];
        pb::Field b = next.fields[i];
        const auto changes = update_map(as_strings(a.metadata), as_strings(b.metadata));
        a.metadata.clear();
        b.metadata.clear();
        only_metadata = pb::encode_field(a) == pb::encode_field(b);
        if (only_metadata && !changes.empty()) {
            Bytes entry;
            put_uint(entry, 1, static_cast<std::uint32_t>(next.fields[i].id));
            put_bytes(entry, 2, changes);
            put_bytes(entries, 9, entry);
        }
    }
    for (std::size_t i = 0; only_metadata && i < next.fragments.size(); ++i) {
        only_metadata = fragment_bytes(parent.fragments[i]) == fragment_bytes(next.fragments[i]);
    }
    return only_metadata;
}

/// Whether the schema changed in more than field metadata. A change of field metadata alone leaves its
/// UpdateConfig entries in `field_metadata`.
bool schema_changed(const pb::Manifest& parent, const pb::Manifest& next, Bytes& field_metadata) {
    Bytes before_schema;
    Bytes after_schema;
    put_schema(before_schema, 1, parent);
    put_schema(after_schema, 1, next);
    if (before_schema == after_schema) {
        return false;
    }
    if (parent.fields.size() != next.fields.size() || parent.fragments.size() != next.fragments.size()) {
        return true;
    }
    if (only_field_metadata(parent, next, field_metadata)) {
        return false;
    }
    field_metadata.clear();
    return true;
}

/// A packed repeated uint64 field.
template <typename Ids>
void put_packed(Bytes& out, std::uint32_t field, const Ids& ids) {
    Bytes packed;
    for (const auto id : ids) {
        varint(packed, id);
    }
    put_bytes(out, field, packed);
}

/// One group: the fragments replaced and those replacing them (Lance conflicts a concurrent change to
/// any of them, as it would with finer groups that overlap it).
Bytes rewrite_op(const pb::Manifest& parent, const FragmentChanges& c) {
    Bytes group;
    for (const auto& f : parent.fragments) {
        if (c.kept.count(f.id) == 0U) {
            put_bytes(group, 1, fragment_bytes(f));
        }
    }
    for (const auto* f : c.changed) {  // fragments rewritten in place keep their id
        put_bytes(group, 1, c.before.at(f->id));
        put_bytes(group, 2, fragment_bytes(*f));
    }
    for (const auto* f : c.added) {
        put_bytes(group, 2, fragment_bytes(*f));
    }
    Bytes op;
    put_bytes(op, 3, group);
    return op;
}

/// A schema change: a Project when no data changed (a drop, a rename, a nullability change), else a Merge.
Op schema_op(const pb::Manifest& parent, const pb::Manifest& next, const FragmentChanges& c) {
    Bytes op;
    if (c.added.empty() && c.removed.empty() && !c.files_changed) {
        put_schema(op, 1, next);
        put_uint(op, 2, project_tightens_nullability(parent, next) ? 0U : 1U);
        return {kProject, op};
    }
    for (const auto& f : next.fragments) {
        put_bytes(op, 1, fragment_bytes(f));
    }
    put_schema(op, 2, next);
    put_schema_metadata(op, 3, next);
    put_uint(op, 4, merge_introduces_required_field(parent, next) ? 0U : 1U);
    return {kMerge, op};
}

Bytes append_op(const FragmentChanges& c) {
    Bytes op;
    for (const auto* f : c.added) {
        put_bytes(op, 1, fragment_bytes(*f));
    }
    return op;
}

Bytes delete_op(const FragmentChanges& c) {
    Bytes op;
    for (const auto* f : c.changed) {
        put_bytes(op, 1, fragment_bytes(*f));
    }
    if (!c.removed.empty()) {
        put_packed(op, 2, c.removed);
    }
    return op;
}

Bytes update_op(const FragmentChanges& c) {
    Bytes op;
    if (!c.removed.empty()) {
        put_packed(op, 1, c.removed);
    }
    for (const auto* f : c.changed) {
        put_bytes(op, 2, fragment_bytes(*f));
    }
    for (const auto* f : c.added) {
        put_bytes(op, 3, fragment_bytes(*f));
    }
    if (!c.fields_modified.empty()) {
        put_packed(op, 4, c.fields_modified);
    }
    return op;
}

/// The fragments changed, added or removed, as an Append, a Delete or an Update; none if they are
/// as they were (and the commit is no update).
std::optional<Op> data_op(const pb::Manifest& next, const FragmentChanges& c) {
    const bool update = next.operation == pb::Manifest::Operation::Update;  // update, merge_insert
    const bool kept_changed = !c.changed.empty() || !c.removed.empty();
    if (!update && !c.added.empty() && c.removed.empty() && c.changed.empty()) {
        return Op{kAppend, append_op(c)};
    }
    if (!update && c.added.empty() && !c.files_changed && kept_changed) {
        return Op{kDelete, delete_op(c)};
    }
    if (!update && c.added.empty() && !kept_changed) {
        return std::nullopt;
    }
    return Op{kUpdate, update_op(c)};
}

/// The indices created (new or changed) and dropped (gone or replaced), as a CreateIndex; none if the
/// indices are as they were.
std::optional<Bytes> index_op(const pb::Manifest& parent, const pb::Manifest& next) {
    std::map<std::string, Bytes> old_indices;
    for (const auto& index : parent.indices) {
        old_indices[pb::uuid_string(index.uuid)] = pb::encode_index_message_in_suffix_layout(index);
    }
    Bytes created;
    std::map<std::string, Bytes> now;
    for (const auto& index : next.indices) {
        const auto uuid = pb::uuid_string(index.uuid);
        auto bytes = pb::encode_index_message_in_suffix_layout(index);
        const auto it = old_indices.find(uuid);
        if (it == old_indices.end() || it->second != bytes) {
            put_bytes(created, 1, bytes);
        }
        now.emplace(uuid, std::move(bytes));  // the first index of a uuid, as find_if finds it
    }
    Bytes dropped;
    for (const auto& index : parent.indices) {
        const auto it = now.find(pb::uuid_string(index.uuid));
        const auto bytes = pb::encode_index_message_in_suffix_layout(index);
        if (it == now.end() || it->second != bytes) {
            put_bytes(dropped, 2, bytes);  // gone, or replaced
        }
    }
    if (created.empty() && dropped.empty()) {
        return std::nullopt;
    }
    created.insert(created.end(), dropped.begin(), dropped.end());
    return created;
}

/// What is left to change: config, table metadata, schema metadata and field metadata.
Bytes config_op(const pb::Manifest& parent, const pb::Manifest& next, const Bytes& field_metadata) {
    Bytes op;
    const auto config = update_map(parent.config, next.config);
    const auto table = update_map(parent.table_metadata, next.table_metadata);
    const auto schema = update_map(as_strings(parent.schema_metadata), as_strings(next.schema_metadata));
    if (!config.empty()) {
        put_bytes(op, 6, config);
    }
    if (!table.empty()) {
        put_bytes(op, 7, table);
    }
    if (!schema.empty()) {
        put_bytes(op, 8, schema);
    }
    op.insert(op.end(), field_metadata.begin(), field_metadata.end());
    return op;
}

Op operation(const pb::Manifest* parent, const pb::Manifest& next) {
    if (auto stated = stated_operation(parent, next)) {
        return *stated;
    }
    const auto changes = fragment_changes(*parent, next);
    Bytes field_metadata;
    const bool schema = schema_changed(*parent, next, field_metadata);
    if (next.operation == pb::Manifest::Operation::Rewrite) {
        return {kRewrite, rewrite_op(*parent, changes)};
    }
    if (schema) {
        return schema_op(*parent, next, changes);
    }
    if (auto data = data_op(next, changes)) {
        return *data;
    }
    // The fragments and schema as they were: indices, or config and metadata.
    if (auto indices = index_op(*parent, next)) {
        return {kCreateIndex, *indices};
    }
    return {kUpdateConfig, config_op(*parent, next, field_metadata)};
}

}  // namespace

bool write_transaction_file(const std::filesystem::path& dataset_path, const pb::Manifest& next,
                            std::string& file_name, std::string& error) {
    const bool explicit_op = next.explicit_operation_field != 0U;
    const std::uint64_t read_version =
        explicit_op ? next.explicit_read_version : (next.version > 0U ? next.version - 1U : 0U);
    pb::Manifest parent;
    bool has_parent = false;
    // An append, an overwrite and a restore say what they do; the rest is read off the change.
    using Op = pb::Manifest::Operation;
    const bool needs_parent = !explicit_op && next.operation != Op::Append && next.operation != Op::Overwrite &&
                              next.operation != Op::Restore && next.operation != Op::Reserve;
    if (read_version > 0U && needs_parent) {
        std::string load_error;
        has_parent = load_manifest_version(dataset_path, read_version, parent, load_error);
        if (!has_parent && next.operation == pb::Manifest::Operation::Derive) {
            error = "cannot write the transaction of version " + std::to_string(next.version) + ": " + load_error;
            return false;
        }
    }
    const auto uuid = random_uuid();
    Bytes tx;
    put_uint(tx, 1, read_version);
    put_string(tx, 2, uuid);
    for (const auto& [key, value] : next.transaction_properties) {
        Bytes entry;
        put_string(entry, 1, key);
        put_string(entry, 2, value);
        put_bytes(tx, 4, entry);
    }
    if (explicit_op) {
        put_bytes(tx, next.explicit_operation_field, next.explicit_operation);
    } else {
        const auto [field, op] = operation(has_parent ? &parent : nullptr, next);
        put_bytes(tx, field, op);
    }

    file_name = std::to_string(read_version) + "-" + uuid + ".txn";
    const auto path = utf8::string_of(dataset_path / "_transactions" / file_name);
    auto out = io::open_output(path, error);
    if (!out) {
        return false;
    }
    out->write(reinterpret_cast<const char*>(tx.data()), static_cast<std::streamsize>(tx.size()));
    if (!out->commit(error)) {
        std::string ignored;
        io::remove_output(path, ignored);
        return false;
    }
    work_stats::count_written_file(path);
    return true;
}

std::pair<std::uint32_t, std::vector<std::uint8_t>> derive_transaction_operation(const pb::Manifest& parent,
                                                                                  const pb::Manifest& next) {
    return operation(&parent, next);
}

void remove_transaction_file(const std::filesystem::path& dataset_path, const std::string& file_name) {
    std::string ignored;  // best effort: an unreferenced transaction file is harmless (cleanup removes it)
    if (!file_name.empty()) {
        io::remove_output(utf8::string_of(dataset_path / "_transactions" / file_name), ignored);
    }
}

}  // namespace nano_lance
