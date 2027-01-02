// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Yoav Bendor

#pragma once

#include "lance_minimal.pb.hpp"

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace nano_lance {

/// Highest numeric `N` for existing `_versions/N.manifest` (0 if none).
/// Parse a `_versions` filename into the dataset version it denotes.
///
/// Lance has two naming schemes that sort in OPPOSITE directions: V1 `{version}.manifest` (what
/// nanolance writes) and V2 `{u64::MAX - version}.manifest`, 20-digit zero-padded (what pylance
/// writes, so the newest sorts first on an object store). Returns false for anything that is not a
/// manifest, including Lance's detached `d{version}.manifest` files.
///
/// Both the reader and the writer go through this -- the writer used to carry its own copy of the
/// naive "parse the digits" scan, so appending to a pylance dataset numbered the new manifest
/// `u64::MAX`, which reads back as version 0.
bool parse_manifest_version(const std::string& filename, std::uint64_t& version_out);

std::uint64_t highest_manifest_version(const std::filesystem::path& dataset_path, std::string& error);

/// Read raw protobuf body from a single `.manifest` file (writer wrapper: reserved + len + proto + trailer).
bool read_manifest_file(const std::filesystem::path& manifest_path, std::vector<std::uint8_t>& protobuf_body,
                          std::string& error);

/// Decode latest manifest under `dataset_path/_versions/`.
/// Every version under `_versions`, ascending.
std::vector<std::uint64_t> list_manifest_versions(const std::filesystem::path& dataset_path, std::string& error);

/// Load the manifest of version `version`; an error names it when it does not exist.
bool load_manifest_version(const std::filesystem::path& dataset_path, std::uint64_t version, pb::Manifest& out,
                           std::string& error);

/// Load the manifest in one `_versions` file (any naming scheme, detached ones included).
bool load_manifest_file(const std::filesystem::path& manifest_path, pb::Manifest& out, std::string& error);

/// The same manifest read with no feature-flag check. Only dataset-root detection in drop uses it:
/// Lance's drop accepts a manifest it would refuse to read (measured on pylance 12.0.0).
bool load_manifest_file_unchecked(const std::filesystem::path& manifest_path, pb::Manifest& out,
                                  std::string& error);

/// Lance's feature-flag checks (lance-table feature_flags.rs). The paired bit 8 must be set in both
/// words or neither, and bit 13 needs bits 7 and 13 in both words (else the manifest is corrupt); a read
/// refuses a reader word with a bit outside kSupportedReaderFeatureFlags; a write refuses a writer word
/// with a bit outside kSupportedWriterFeatureFlags. `error` is pylance's message.
enum class WriteKind {
    Insert,  // an append or overwrite through the writer (pylance's insert path wording)
    Commit,  // any other commit: delete, update, merge_insert, compaction, index builds, ...
};
bool check_manifest_readable(const pb::Manifest& manifest, std::string& error);
bool check_manifest_writable(const pb::Manifest& manifest, WriteKind kind, std::string& error);

/// The inline transaction of version `version` (field 21 of its manifest): the protobuf body of the
/// `Transaction` message, read from the manifest file. False with `error` when the manifest has no such
/// section or it cannot be read.
bool read_inline_transaction(const std::filesystem::path& dataset_path, std::uint64_t version,
                             const pb::Manifest& manifest, std::vector<std::uint8_t>& body, std::string& error);

/// Rename every V1 manifest name (`{version}.manifest`) in `_versions` to its V2 name, as Lance's
/// migrate_manifest_paths_v2 does. Versions are unchanged; V2 and detached names are left alone.
bool migrate_manifest_names_v2(const std::filesystem::path& dataset_path, std::string& error);

bool load_latest_manifest(const std::filesystem::path& dataset_path, pb::Manifest& out, std::uint64_t& version_out,
                          std::string& error);

}  // namespace nano_lance
