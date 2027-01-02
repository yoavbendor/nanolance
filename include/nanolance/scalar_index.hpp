// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Yoav Bendor

#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

/// Lance's scalar indices, built the way Lance builds them and in its file layout, so that Lance
/// (pylance, LanceDB, lance-c) uses an index nanolance built exactly as one it built itself:
///
///   BTREE       sorted values with their row addresses (_indices/<uuid>/page_data.lance), in pages
///               of 4096 rows, and each page's min, max and null count (page_lookup.lance).
///   BITMAP      one row bitmap per distinct value, the null value first
///               (bitmap_page_lookup.lance). For columns with few distinct values.
///   LABEL_LIST  a bitmap index over the elements of a list column, plus the rows whose list is null
///               (global buffer 1): array_has_any / array_has_all / array_contains.
///   ZONEMAP     zonemap.lance: per zone of up to `rows_per_zone` rows of one fragment, its min, max,
///               null count and NaN count, with the zone's fragment and row span; the null rows as a
///               row-address bitmap (global buffer 1). Answers inexactly: the zones that may match.
///   BLOOMFILTER bloomfilter.lance: per zone of `number_of_items` rows of one fragment, its span, whether
///               it holds a null, and a split-block bloom filter of its values (nulls not hashed), of
///               one size for the index. Answers inexactly, for =, IN and IS NULL.
///   NGRAM       ngram_postings.lance: per distinct trigram of the lower-cased, ASCII-folded values, the rows
///               holding it (a RoaringTreemap of row ids); token 0 holds the null rows. For contains(col, 'x').
namespace nano_lance {

enum class ScalarIndexType { BTree, Bitmap, LabelList, ZoneMap, BloomFilter, NGram };

/// "BTREE", "BITMAP", "LABEL_LIST", "ZONEMAP", "BLOOMFILTER", "NGRAM" (any case) as a type; false for anything else.
bool parse_scalar_index_type(const std::string& name, ScalarIndexType& type);

struct ScalarIndexOptions {
    /// The version the index is built from (the handle's, as a commit's read version): latest when unset.
    std::optional<std::uint64_t> read_version;
    /// Empty: "<column>_idx", Lance's default.
    std::string name;
    /// An index of the same name is replaced; without `replace`, that is an error.
    bool replace = true;
    /// ZONEMAP: rows per zone (Lance's default, 8192, when 0).
    std::uint64_t rows_per_zone = 0;
    /// BLOOMFILTER: the values per zone the filter is sized for (Lance's default, 8192, when 0), and its
    /// false-positive probability (Lance's default, 0.00057, when 0).
    std::uint64_t number_of_items = 0;
    double probability = 0.0;
    /// A JSON index (Lance's JsonIndexDetails over a BTree): the path of the values to index, as the
    /// caller wrote it ("", "$", "a.b" or "$.a.b"). Set only with ScalarIndexType::BTree, on a JSON column.
    std::optional<std::string> json_path;
    /// A JSON index's recorded target type (Lance 15's JsonTargetDataType: 1 boolean, 2 int64, 3 float64,
    /// 4 utf8, 5 large binary; 0 none): its values are decoded to that type, not inferred from the rows, and
    /// the type is recorded again. 0: inferred, and recorded only under the Lance 15 profile (compat.hpp).
    std::uint32_t json_target_data_type = 0;
    /// A JSON index's recorded target_index_version, recorded again when set (Lance 15 records 0).
    std::optional<std::uint32_t> json_target_index_version;
    /// With no recorded type: whether the type the values were decoded to is recorded (under the Lance 15
    /// profile, with target_index_version 0). False rebuilds an index whose details record none as they were:
    /// the type is then inferred from the rows, and a guess is never recorded as fact (Lance's rule).
    bool json_record_type = true;
    /// ZONEMAP: the file version written. 0 is seven columns, a zone's NaNs marked by a NaN maximum (Lance 12 and
    /// earlier read only this); 1 adds negative_nan_count and keeps NaNs out of the bounds (Lance 15 writes it,
    /// Lance 12 refuses it). Unset: 1 under the Lance 15 profile (compat.hpp), else 0.
    std::optional<std::uint32_t> zonemap_index_version;
};

/// Index `column` (a top-level column or a `struct.child` path) of the latest version, committed as
/// the next version. The index covers every fragment of the version it was built on; rows appended
/// later are scanned until the index is rebuilt.
bool dataset_create_scalar_index(const std::filesystem::path& dataset_path, const std::string& column,
                                 ScalarIndexType type, const ScalarIndexOptions& options,
                                 std::uint64_t& new_version, std::string& error);

/// Remove the index `name` (every segment of it) from the latest version, committed as the next
/// version, as Lance's drop_index does: its files stay, unreferenced. "not found" when there is none.
bool dataset_drop_index(const std::filesystem::path& dataset_path, const std::string& name,
                        std::uint64_t& new_version, std::string& error);

/// An index of a version, as its manifest describes it.
struct IndexInfo {
    std::string name;
    std::string uuid;
    std::optional<std::uint32_t> base_id;  // the base path its files are in; nullopt: the dataset's own
    std::string type;  // "BTree", "Bitmap", "LabelList", "Inverted", "Vector", ...: from its details
    std::vector<std::string> fields;  // column paths
    std::vector<std::uint32_t> fragment_ids;
    std::uint64_t dataset_version = 0;
    std::uint32_t index_version = 0;
    std::string type_url;              // the index details' type, e.g. "/lance.table.BTreeIndexDetails"
    std::vector<std::uint8_t> details_value;  // the details' encoded message (type_url's type)
    std::vector<std::int32_t> field_ids;
    std::vector<std::int32_t> covering_field_ids;  // Lance's covering fields: carried, not keyed on; empty: none
    std::uint64_t created_at = 0;      // milliseconds since the epoch
    std::uint64_t size_bytes = 0;      // its files
    std::uint64_t rows_indexed = 0;    // the rows of the fragments it covers, deleted ones aside
};

/// A filter's count taken from the scalar indices alone (count pushdown).
struct IndexCount {
    bool exact = false;                    // the indices answer the filter exactly; false: scan every fragment
    std::uint64_t count = 0;               // rows of the covered fragments that pass, deleted rows left out
    std::vector<std::uint64_t> uncovered;  // the fragments to scan for the rest of the count
    std::vector<std::string> lines;        // the ScalarIndexQuery lines (as explain names them)
};

/// The count of `filter` in `version` (the latest when `has_version` is false) answered by the indices.
bool dataset_count_from_index(const std::filesystem::path& dataset_path, bool has_version, std::uint64_t version,
                              const std::string& filter, IndexCount& out, std::string& error);

/// The index lines (index_search.hpp's IndexCandidates::used) a filtered read of `version` would use.
bool dataset_explain_filter(const std::filesystem::path& dataset_path, bool has_version, std::uint64_t version,
                            const std::string& filter, std::vector<std::string>& lines, std::string& error);

/// The indices of `version` (the latest when `has_version` is false), system indices left out.
bool dataset_list_indices(const std::filesystem::path& dataset_path, bool has_version, std::uint64_t version,
                          std::vector<IndexInfo>& out, std::string& error);

}  // namespace nano_lance
