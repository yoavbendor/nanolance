// SPDX-License-Identifier: Apache-2.0
// Pins the public C++ API (docs/HEADERS.md, "public"): every documented function as a pointer of its
// exact type, and the option fields the docs show. A rename or a signature change stops this file
// from compiling, which is the point: change the API on purpose, then update this file and the docs
// (docs/USING.md, docs/RECIPES.md, CHANGELOG.md) in the same commit. Adding names is fine.

#include "nanolance/nanolance.hpp"  // the umbrella header must compile on its own
#include "nanolance/index_segments.hpp"  // IndexSegmentInfo: not in the umbrella

#include <cstdio>
#include <optional>
#include <string_view>

namespace nl = nano_lance;
using Path = std::filesystem::path;
using Version = std::optional<std::uint64_t>;
using Columns = std::vector<std::pair<std::string, std::string>>;

// Reading.
[[maybe_unused]] bool (*scan)(const Path&, const nl::LanceScanRequest&, ArrowSchema&, std::vector<ArrowArray>&,
                              std::string&, bool) = &nl::lance_dataset_scan;
[[maybe_unused]] bool (*take)(const Path&, const nl::LanceScanRequest&, const std::vector<std::uint64_t>&,
                              ArrowSchema&, std::vector<ArrowArray>&, std::string&, bool) = &nl::lance_dataset_take;
[[maybe_unused]] bool (*take_rows)(const Path&, const nl::LanceScanRequest&, const std::vector<std::uint64_t>&,
                                   ArrowSchema&, std::vector<ArrowArray>&, std::string&,
                                   bool) = &nl::lance_dataset_take_rows;
[[maybe_unused]] bool (*read_dataset)(const Path&, ArrowSchema&, std::vector<ArrowArray>&, std::string&,
                                      bool) = &nl::lance_table_read_dataset;
[[maybe_unused]] bool (*count_rows)(const Path&, std::uint64_t&, std::string&) = &nl::lance_table_count_rows;
[[maybe_unused]] bool (*read_schema)(const Path&, ArrowSchema&, std::string&) = &nl::lance_table_read_schema;

// Versions.
[[maybe_unused]] bool (*info)(const Path&, bool, std::uint64_t, nl::DatasetInfo&, std::string&) = &nl::dataset_info;
[[maybe_unused]] bool (*latest)(const Path&, std::uint64_t&, std::string&) = &nl::dataset_latest_version;
[[maybe_unused]] bool (*versions)(const Path&, std::vector<nl::DatasetVersionInfo>&, std::string&) =
    &nl::dataset_versions;
[[maybe_unused]] bool (*restore)(const Path&, std::uint64_t, std::uint64_t&, std::string&, Version) =
    &nl::dataset_restore;

// Changes.
[[maybe_unused]] bool (*del)(const Path&, const std::string&, std::uint64_t&, std::uint64_t&, std::string&,
                             Version) = &nl::dataset_delete;
[[maybe_unused]] bool (*update)(const Path&, const std::string*, const Columns&, std::uint64_t&, std::uint64_t&,
                                std::string&, const nl::RowAddrMask*, Version) = &nl::dataset_update;
[[maybe_unused]] bool (*merge_insert)(const Path&, const nl::MergeInsertSpec&, ArrowArrayStream&,
                                      nl::MergeInsertStats&, std::uint64_t&, std::string&,
                                      Version) = &nl::dataset_merge_insert;
[[maybe_unused]] bool (*add_columns)(const Path&, const Columns&, std::uint64_t&, std::string&, Version) =
    &nl::dataset_add_columns_sql;
[[maybe_unused]] bool (*drop_columns)(const Path&, const std::vector<std::string>&, std::uint64_t&, std::string&,
                                      Version) = &nl::dataset_drop_columns;
[[maybe_unused]] bool (*compact)(const Path&, const nl::CompactionOptions&, nl::CompactionMetrics&, std::uint64_t&,
                                 std::string&, Version) = &nl::dataset_compact_files;

// Indexes and search.
[[maybe_unused]] bool (*scalar_index)(const Path&, const std::string&, nl::ScalarIndexType,
                                      const nl::ScalarIndexOptions&, std::uint64_t&,
                                      std::string&) = &nl::dataset_create_scalar_index;
[[maybe_unused]] bool (*list_indices)(const Path&, bool, std::uint64_t, std::vector<nl::IndexInfo>&, std::string&) =
    &nl::dataset_list_indices;
[[maybe_unused]] bool (*drop_index)(const Path&, const std::string&, std::uint64_t&, std::string&) =
    &nl::dataset_drop_index;
[[maybe_unused]] bool (*vector_index)(const Path&, const std::string&, const nl::VectorIndexOptions&,
                                      std::uint64_t&, std::string&) = &nl::dataset_create_vector_index;
[[maybe_unused]] bool (*nearest)(const Path&, const nl::NearestQuery&, nl::NearestResult&, std::string&) =
    &nl::dataset_nearest;
[[maybe_unused]] bool (*inverted_index)(const Path&, const std::string&, const nl::InvertedIndexOptions&,
                                        std::uint64_t&, std::string&) = &nl::dataset_create_inverted_index;
[[maybe_unused]] bool (*full_text)(const Path&, const nl::FtsSearchRequest&, nl::FtsSearchResult&, std::string&) =
    &nl::dataset_full_text_search;
[[maybe_unused]] bool (*fts_query)(std::string_view, nl::FtsQuery&, std::string&) = &nl::parse_fts_query;

// Tags and housekeeping.
[[maybe_unused]] bool (*create_tag)(const Path&, const std::string&, const std::string&, std::uint64_t,
                                    std::string&) = &nl::create_tag;
[[maybe_unused]] bool (*list_tags)(const Path&, std::vector<nl::TagInfo>&, std::string&) = &nl::list_tags;
[[maybe_unused]] bool (*cleanup)(const Path&, std::uint64_t, const nl::CleanupPolicy&, bool, std::size_t,
                                 nl::CleanupResult&, std::string&) = &nl::cleanup_old_versions;
[[maybe_unused]] void (*set_threads)(std::size_t) = &nl::parallel::set_threads;
[[maybe_unused]] std::size_t (*thread_count)() = &nl::parallel::threads;
[[maybe_unused]] void (*set_compat)(nl::LanceCompat) = &nl::set_lance_compat;
[[maybe_unused]] nl::LanceCompat (*compat)() = &nl::lance_compat;
[[maybe_unused]] bool (*parse_compat)(std::string_view, nl::LanceCompat&) = &nl::parse_lance_compat;
[[maybe_unused]] const char* (*compat_name)(nl::LanceCompat) = &nl::lance_compat_name;
[[maybe_unused]] const char* (*version_string)() = &nanolance::library_version;

// The C API.
[[maybe_unused]] int (*c_write_batch)(NanoLanceWriter*, ArrowArray*, ArrowSchema*) = &nano_lance_write_batch;
[[maybe_unused]] int (*c_fetch_blob)(const char*, std::uint64_t, std::uint64_t, std::uint8_t*, std::size_t, std::size_t*, char*,
                                     std::size_t) = &nano_lance_fetch_external_blob;

// nano_lance::Writer.
[[maybe_unused]] bool (nl::Writer::*writer_open)(const Path&, const nl::WriteOptions&) = &nl::Writer::open;
[[maybe_unused]] bool (nl::Writer::*writer_write)(ArrowArray*, ArrowSchema*) = &nl::Writer::write_batch;
[[maybe_unused]] bool (nl::Writer::*writer_commit)() = &nl::Writer::commit;
[[maybe_unused]] bool (nl::Writer::*writer_commit_as)(bool) = &nl::Writer::commit;
[[maybe_unused]] const char* (nl::Writer::*writer_error)() const = &nl::Writer::error;

// nano_lance::ReadResult.
[[maybe_unused]] std::size_t (nl::ReadResult::*result_rows)() const = &nl::ReadResult::num_rows;
[[maybe_unused]] int (nl::ReadResult::*result_index)(std::string_view) const = &nl::ReadResult::column_index;
[[maybe_unused]] bool (nl::ReadResult::*result_ints)(std::string_view, std::vector<std::int64_t>&, std::string&,
                                                     std::vector<bool>*) const = &nl::ReadResult::int64_column;
[[maybe_unused]] bool (nl::ReadResult::*result_doubles)(std::string_view, std::vector<double>&, std::string&,
                                                        std::vector<bool>*) const = &nl::ReadResult::double_column;
[[maybe_unused]] bool (nl::ReadResult::*result_strings)(std::string_view, std::vector<std::string>&, std::string&,
                                                        std::vector<bool>*) const = &nl::ReadResult::string_column;
static_assert(std::is_same_v<decltype(nl::ReadResult::schema), ArrowSchema>);
static_assert(std::is_same_v<decltype(nl::ReadResult::batches), std::vector<ArrowArray>>);
static_assert(!std::is_copy_constructible_v<nl::ReadResult> && std::is_nothrow_move_constructible_v<nl::ReadResult>);

// The option and result fields the docs use, by name and type.
[[maybe_unused]] constexpr auto write_options = [] {
    nl::WriteOptions o{.compression_level = 3, .append = true, .compression = true};
    o.max_pending_bytes = std::uint64_t{0};
    o.borrow_buffers = false;
    return o.append;
};

static_assert(std::is_same_v<decltype(nl::LanceScanRequest::columns), const std::vector<std::string>*>);
static_assert(std::is_same_v<decltype(nl::LanceScanRequest::filter), const std::string*>);
static_assert(std::is_same_v<decltype(nl::LanceScanRequest::has_version), bool>);
static_assert(std::is_same_v<decltype(nl::LanceScanRequest::version), std::uint64_t>);
static_assert(std::is_same_v<decltype(nl::LanceScanRequest::with_row_address), bool>);
static_assert(std::is_same_v<decltype(nl::LanceScanRequest::range), nl::LanceRowRange>);
static_assert(std::is_same_v<decltype(nl::NearestResult::row_ids), std::vector<std::uint64_t>>);
static_assert(std::is_same_v<decltype(nl::NearestResult::distances), std::vector<float>>);
static_assert(std::is_same_v<decltype(nl::FtsSearchResult::row_ids), std::vector<std::uint64_t>>);
static_assert(std::is_same_v<decltype(nl::NearestQuery::key), std::vector<float>>);
static_assert(std::is_same_v<decltype(nl::NearestQuery::use_index), bool>);
static_assert(std::is_same_v<decltype(nl::VectorIndexOptions::num_sub_vectors), std::uint32_t>);
static_assert(std::is_same_v<decltype(nl::VectorIndexOptions::train), bool>);
static_assert(std::is_same_v<decltype(nl::MergeInsertSpec::on), std::vector<std::string>>);
static_assert(std::is_same_v<decltype(nl::MergeInsertStats::inserted), std::uint64_t>);
static_assert(std::is_same_v<decltype(nl::MergeInsertStats::updated), std::uint64_t>);
static_assert(std::is_same_v<decltype(nl::CompactionOptions::materialize_deletions), bool>);
static_assert(std::is_same_v<decltype(nl::DatasetInfo::fragments), std::vector<nl::DatasetFragmentInfo>>);
static_assert(std::is_same_v<decltype(nl::DatasetFragmentInfo::deleted_rows), std::uint64_t>);
static_assert(std::is_same_v<decltype(nl::IndexInfo::name), std::string>);
static_assert(std::is_same_v<decltype(nl::IndexInfo::covering_field_ids), std::vector<std::int32_t>>);
static_assert(std::is_same_v<decltype(nl::IndexSegmentInfo::covering_fields), std::vector<std::int32_t>>);

int main() {
    std::printf("api surface: nanolance %s\n", nanolance::library_version());
    return 0;
}
