// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Yoav Bendor

// optimize_indices: one new segment per index, over the fragments its replaced segments still cover
// and those no segment covers, with the replaced segments' parameters (index_optimize.hpp). The
// selection follows lance/src/index/append.rs; the new segment is built the way Lance rebuilds a
// scalar segment (rebuild_scalar_segment) and, for a vector index, with the existing model, as its
// default (non-retraining) merge assigns new rows to the existing partitions.

#include "base/utf8_path.hpp"
#include "nanolance/frag_reuse.hpp"
#include "nanolance/index_optimize.hpp"

#include "index/fts/inverted_segment.hpp"
#include "index/scalar/scalar_segment.hpp"
#include "index/segment.hpp"
#include "index/vector/vector_segment.hpp"
#include "index/index_files.hpp"
#include "table/index_location.hpp"
#include "nanolance/byte_source.hpp"
#include "nanolance/dataset_commit.hpp"
#include "nanolance/index_maintenance.hpp"
#include "nanolance/manifest_reader.hpp"

#include "lance_minimal.pb.hpp"

#include <algorithm>
#include <iterator>
#include <map>
#include <set>
#include <system_error>

namespace nano_lance {
namespace {

bool ends_with(const std::string& s, const std::string& suffix) {
    return s.size() >= suffix.size() && s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

/// A field's dotted path, from the root down.
bool field_path(const pb::Manifest& manifest, std::int32_t id, std::string& out) {
    std::map<std::int32_t, const pb::Field*> by_id;
    for (const auto& f : manifest.fields) {
        by_id[f.id] = &f;
    }
    out.clear();
    for (std::size_t depth = 0; depth < by_id.size() + 1U; ++depth) {
        const auto it = by_id.find(id);
        if (it == by_id.end()) {
            return false;
        }
        out = out.empty() ? it->second->name : it->second->name + "." + out;
        id = it->second->parent_id;
        if (id < 0) {
            return true;
        }
    }
    return false;
}

std::filesystem::path segment_dir(const std::filesystem::path& dataset_path, const pb::IndexMetadata& index) {
    return dataset_path / "_indices" / pb::uuid_string(index.uuid);
}

enum class Kind { BTree, Bitmap, LabelList, ZoneMap, BloomFilter, NGram, Inverted, Vector, Other };

Kind kind_of(const std::filesystem::path& dataset_path, const pb::IndexMetadata& index) {
    const auto& url = index.details_type_url;
    if (ends_with(url, "BTreeIndexDetails") || ends_with(url, "JsonIndexDetails")) {
        return Kind::BTree;  // a JSON index is a BTree over the values at its path
    }
    if (ends_with(url, "BitmapIndexDetails")) {
        return Kind::Bitmap;
    }
    if (ends_with(url, "LabelListIndexDetails")) {
        return Kind::LabelList;
    }
    if (ends_with(url, "ZoneMapIndexDetails")) {
        return Kind::ZoneMap;
    }
    if (ends_with(url, "BloomFilterIndexDetails")) {
        return Kind::BloomFilter;
    }
    if (ends_with(url, "NGramIndexDetails")) {
        return Kind::NGram;
    }
    if (ends_with(url, "InvertedIndexDetails")) {
        return Kind::Inverted;
    }
    if (ends_with(url, "VectorIndexDetails") ||
        (url.empty() && io::exists(utf8::string_of(segment_dir(dataset_path, index) / "index.idx")))) {
        return Kind::Vector;
    }
    return Kind::Other;
}

/// A VectorIndexDetails' target_partition_size (field 2), or Lance's default for the index type
/// (lance-index-core IndexType::target_partition_size).
std::size_t target_partition_size(const pb::IndexMetadata& index, const std::string& type) {
    const auto& b = index.details_value;
    std::size_t i = 0;
    const auto varint = [&](std::uint64_t& v) {
        v = 0;
        for (unsigned shift = 0; i < b.size() && shift < 64U; shift += 7U) {
            const std::uint8_t byte = b[i++];
            v |= static_cast<std::uint64_t>(byte & 0x7FU) << shift;
            if ((byte & 0x80U) == 0U) {
                return true;
            }
        }
        return false;
    };
    while (i < b.size()) {
        std::uint64_t key = 0;
        std::uint64_t v = 0;
        if (!varint(key)) {
            break;
        }
        const auto wire = key & 7U;
        if (wire == 0U) {
            if (!varint(v)) {
                break;
            }
            if ((key >> 3U) == 2U && v > 0U) {
                return static_cast<std::size_t>(v);
            }
        } else if (wire == 2U) {
            if (!varint(v) || v > b.size() - i) {
                break;
            }
            i += static_cast<std::size_t>(v);
        } else if (wire == 5U) {
            i += 4;
        } else if (wire == 1U) {
            i += 8;
        } else {
            break;
        }
    }
    return type == "IVF_FLAT" ? 4096U : (type.rfind("IVF_HNSW", 0) == 0 ? std::size_t{1} << 20U : 8192U);
}

/// Whether Lance's optimize would rebalance these partitions with nothing new to fold in: one over
/// the split threshold, or (several partitions) one under the join threshold.
bool needs_rebalance(const std::vector<std::uint64_t>& lengths, std::size_t target) {
    const std::size_t split = 4U * target;
    const std::size_t join = 25U * target / 100U;
    bool small = false;
    for (const auto n : lengths) {
        if (n > split) {
            return true;
        }
        small = small || n < join;
    }
    return lengths.size() > 1U && small;
}

/// One index's new segment, built on `manifest` (version `version`); `replaced` the segments it
/// supersedes. The steps: check the segments, find what is unindexed, choose what is replaced, build
/// the segment of the index's kind, keep the replaced segments' index version. A step that returns false
/// with an empty `error` means there is nothing to do.
struct OptimizeOne {
    const std::filesystem::path& dataset_path;
    const pb::Manifest& manifest;
    std::uint64_t version;
    const std::vector<const pb::IndexMetadata*>& segments;
    const OptimizeIndicesOptions& options;
    pb::IndexMetadata& out;
    std::vector<const pb::IndexMetadata*>& replaced;
    std::string& error;

    const pb::IndexMetadata& last;
    Kind kind = Kind::Other;
    std::string column;
    std::set<std::uint64_t> live;
    std::shared_ptr<const FragReuse> frag_reuse;
    std::vector<std::uint64_t> unindexed;
    bool retrain = false;
    index_build::VectorModel model;
    std::size_t target_size = 0;
    std::vector<std::uint64_t> fragments;  // what the new segment covers
    const pb::IndexMetadata* reference = nullptr;
    index_build::SegmentTarget where;

    OptimizeOne(const std::filesystem::path& path, const pb::Manifest& m, std::uint64_t v,
                const std::vector<const pb::IndexMetadata*>& segs, const OptimizeIndicesOptions& opts,
                pb::IndexMetadata& o, std::vector<const pb::IndexMetadata*>& r, std::string& err)
        : dataset_path(path), manifest(m), version(v), segments(segs), options(opts), out(o), replaced(r),
          error(err), last(*segs.back()) {}

    std::filesystem::path dir(const pb::IndexMetadata& index) const { return segment_dir(dataset_path, index); }

    /// "index 'name': " before the error a step below left.
    bool fail_named() {
        error = "index '" + last.name + "': " + error;
        return false;
    }

    // Coverage as Lance reads it: a deferred compaction moved the fragments an index covered.
    auto coverage(const pb::IndexMetadata& index) const {
        auto ids = index.fragment_ids;
        if (frag_reuse != nullptr) {
            frag_reuse->remap_coverage(ids);
        }
        return ids;
    }

    /// One kind nanolance builds, one field still in the schema, every segment alike with its coverage.
    bool check_segments() {
        kind = kind_of(dataset_path, last);
        if (kind == Kind::Other) {
            error = "index '" + last.name + "' (" + last.details_type_url +
                    ") is of a kind nanolance cannot build, so it cannot be optimized";
            return false;
        }
        for (const auto* s : segments) {
            if (kind_of(dataset_path, *s) != kind || s->fields != last.fields) {
                error = "index '" + last.name + "' has segments of different kinds";
                return false;
            }
            if (!s->has_fragment_bitmap) {
                error = "index '" + last.name + "' has a segment without fragment coverage";
                return false;
            }
        }
        if (last.fields.size() != 1U) {
            error = "index '" + last.name + "' covers " + std::to_string(last.fields.size()) +
                    " fields; nanolance optimizes single-field indexes";
            return false;
        }
        if (!field_path(manifest, last.fields.front(), column)) {
            error = "index '" + last.name + "': its field is no longer in the schema";
            return false;
        }
        return true;
    }

    /// The live fragments no segment covers (of those asked for, if any were).
    bool find_unindexed() {
        for (const auto& f : manifest.fragments) {
            live.insert(f.id);
        }
        if (!FragReuse::load(dataset_path, manifest, frag_reuse, error)) {
            return false;
        }
        std::set<std::uint64_t> covered;
        for (const auto* s : segments) {
            const auto ids = coverage(*s);
            covered.insert(ids.begin(), ids.end());
        }
        const auto only = options.only_fragments.find(last.name);
        for (const auto id : live) {
            if (covered.count(id) == 0U && (only == options.only_fragments.end() || only->second.count(id) != 0U)) {
                unindexed.push_back(id);
            }
        }
        return !(only != options.only_fragments.end() && unindexed.empty());  // nothing of what was asked
    }

    /// With nothing to fold in, a vector index is still rebalanced when Lance's default would be.
    bool steady_vector_rebalance() {
        if (kind != Kind::Vector || options.num_indices_to_merge.has_value()) {
            return false;
        }
        std::vector<std::uint64_t> sizes(model.partitions, 0);
        for (const auto* s : segments) {
            index_build::VectorModel m;
            if (!index_build::load_vector_model(dir(*s), m, error)) {
                return fail_named();
            }
            for (std::size_t p = 0; p < std::min(sizes.size(), m.lengths.size()); ++p) {
                sizes[p] += m.lengths[p];
            }
        }
        if (!needs_rebalance(sizes, target_size)) {
            return false;
        }
        replaced = segments;
        return true;
    }

    /// The segments the new one replaces, the fragments it covers, and the segment whose parameters it keeps.
    bool choose_replaced() {
        retrain = options.retrain && kind == Kind::Vector;
        std::size_t merge = std::min<std::size_t>(options.num_indices_to_merge.value_or(1U), segments.size());
        if (retrain) {
            merge = segments.size();
        }
        replaced.assign(segments.end() - static_cast<std::ptrdiff_t>(merge), segments.end());
        if (kind == Kind::Vector) {
            if (!index_build::load_vector_model(dir(last), model, error)) {
                return fail_named();
            }
            target_size = target_partition_size(last, model.type);
        }
        if (!retrain && unindexed.empty() && replaced.size() <= 1U && !steady_vector_rebalance()) {
            return false;
        }
        std::set<std::uint64_t> target(unindexed.begin(), unindexed.end());
        for (const auto* s : replaced) {
            for (const auto id : coverage(*s)) {
                if (live.count(id) != 0U) {
                    target.insert(id);
                }
            }
        }
        if (retrain) {
            target = live;
        }
        fragments.assign(target.begin(), target.end());
        reference = replaced.empty() ? &last : replaced.back();
        where.manifest = &manifest;
        where.version = version;
        where.fragments = &fragments;
        where.out = &out;
        return true;
    }

    bool build_ngram() {
        // As Lance merges new rows into a segment (ngram.rs open_and_merge_segments): the replaced
        // segments' postings of the live fragments stay, deleted rows included (they are masked when
        // read and leave with a rebuild), and only the uncovered fragments are scanned. Under stable row
        // ids a row id is not an address, so the segment is rebuilt over the live fragments instead.
        ScalarIndexOptions o;
        o.name = last.name;
        index_build::NGramPostings base;
        index_build::ScalarSegmentInputs scalar_in;
        if ((manifest.reader_feature_flags & pb::kFlagStableRowIds) == 0U) {
            for (const auto* s : replaced) {
                index_build::NGramPostings part;
                if (!index_build::load_ngram_postings(dir(*s), part, error)) {
                    return fail_named();
                }
                for (const auto& [token, ids] : part) {
                    for (const auto r : ids) {
                        if (live.count(r >> 32U) != 0U) {
                            base[token].push_back(r);
                        }
                    }
                }
            }
            for (auto it = base.begin(); it != base.end();) {
                it = it->second.empty() ? base.erase(it) : std::next(it);
            }
            scalar_in.postings = &base;
            where.fragments = &unindexed;
            where.coverage = &fragments;
        }
        return index_build::build_scalar_segment(dataset_path, column, ScalarIndexType::NGram, o, where, scalar_in,
                                                 error);
    }

    /// BTree (and JSON), Bitmap, LabelList, ZoneMap, BloomFilter: rebuilt over the fragments, with the
    /// parameters of the segment it follows.
    bool build_scalar() {
        ScalarIndexOptions o;
        o.name = last.name;
        if (ends_with(last.details_type_url, "JsonIndexDetails")) {
            // The new segment's values are extracted at the path, from the rows of every fragment it covers.
            std::string path;
            // A recorded target type (Lance 15) is the new segment's too: its values are decoded to it, not
            // inferred from the rows it covers, and the type and target_index_version are recorded again.
            if (!index_location::json_index_path(last.details_value, path) ||
                !index_location::json_index_target(last.details_value, o.json_target_data_type,
                                                   o.json_target_index_version)) {
                error = "index '" + last.name + "': malformed JsonIndexDetails";
                return false;
            }
            o.json_path = path;
            o.json_record_type = false;  // details that record no type are rebuilt as they were
        }
        const ScalarIndexType type = kind == Kind::BTree    ? ScalarIndexType::BTree
                                     : kind == Kind::Bitmap ? ScalarIndexType::Bitmap
                                     : kind == Kind::ZoneMap ? ScalarIndexType::ZoneMap
                                     : kind == Kind::BloomFilter ? ScalarIndexType::BloomFilter
                                                            : ScalarIndexType::LabelList;
        // The new zones are cut, and the filters sized, as the segment it follows (Lance keeps the parameters).
        if (kind == Kind::ZoneMap && !index_files::zonemap_rows_per_zone(dir(*reference), o.rows_per_zone, error)) {
            return fail_named();
        }
        if (kind == Kind::ZoneMap && reference->index_version == 1U) {
            o.zonemap_index_version = 1;  // a version 1 index stays version 1; a version 0 one takes the profile's
        }
        if (kind == Kind::BloomFilter &&
            !index_files::bloomfilter_params(dir(*reference), o.number_of_items, o.probability, error)) {
            return fail_named();
        }
        return index_build::build_scalar_segment(dataset_path, column, type, o, where, {}, error);
    }

    bool build_inverted() {
        InvertedIndexOptions o;
        o.name = last.name;
        o.granularity = inverted_details_granularity(last.details_value);  // a rebuild keeps the granularity
        index_build::InvertedSegmentInputs inverted_in;
        std::vector<std::uint64_t> old_rows;
        // As Lance merges new rows into a segment: its documents stay (deleted rows too -- they count
        // in its statistics until a rebuild), the uncovered fragments' live rows are added. Under stable
        // row ids a row id is not an address (its high bits do not name a fragment), so the segment is
        // rebuilt over the fragments it covers instead, as an NGram one is.
        if (!retrain && (manifest.reader_feature_flags & pb::kFlagStableRowIds) == 0U) {
            for (const auto* s : replaced) {
                std::vector<std::uint64_t> rows;
                if (!index_build::load_inverted_rows(dir(*s), rows, error)) {
                    return fail_named();
                }
                for (const auto r : rows) {
                    if (live.count(r >> 32U) != 0U) {
                        old_rows.push_back(r);
                    }
                }
            }
            std::sort(old_rows.begin(), old_rows.end());
            old_rows.erase(std::unique(old_rows.begin(), old_rows.end()), old_rows.end());
            inverted_in.rows = &old_rows;
            where.fragments = &unindexed;
            where.coverage = &fragments;
        }
        if (!index_build::load_inverted_params(dir(*reference), o.params, error) ||
            !index_build::build_inverted_segment(dataset_path, column, o, where, inverted_in, error)) {
            return fail_named();
        }
        return true;
    }

    /// Every segment's stored partition sizes, deleted rows included, summed into `stored`: what Lance plans
    /// its splits and joins on (builder.rs check_partition_adjustment). Emptied when a segment's partitions
    /// do not line up.
    bool add_stored(const std::vector<const pb::IndexMetadata*>& from, std::vector<std::uint64_t>& stored) {
        for (const auto* s : from) {
            index_build::VectorModel m;
            if (!index_build::load_vector_model(dir(*s), m, error)) {
                return fail_named();
            }
            if (m.lengths.size() != stored.size()) {
                stored.clear();
                return true;
            }
            for (std::size_t p = 0; p < stored.size(); ++p) {
                stored[p] += m.lengths[p];
            }
        }
        return true;
    }

    bool build_vector_on(const VectorIndexOptions& o, const index_build::SegmentTarget& target,
                         const index_build::VectorSegmentInputs& in) {
        return index_build::build_vector_segment(dataset_path, column, o, target, in, error) || fail_named();
    }

    /// Lance's default optimize with new rows, planned on the old segments' sizes plus the new rows: with no
    /// split or join, a delta over the new rows beside the old segments; with one, every segment merges.
    bool build_vector_default(const VectorIndexOptions& o, index_build::VectorSegmentInputs& vector_in,
                              const std::vector<std::uint64_t>& stored) {
        std::vector<std::uint64_t> sums;
        index_build::SegmentTarget delta = where;
        delta.fragments = &unindexed;
        delta.coverage = &unindexed;
        vector_in.model = &model;
        vector_in.rebalance_target = target_size;
        vector_in.delta_base = &stored;
        vector_in.adjust_sizes = &sums;
        if (!build_vector_on(o, delta, vector_in)) {
            return false;
        }
        if (sums.empty()) {
            replaced.clear();  // a delta: the old segments stay as they are
            return true;
        }
        // A split or a join: every segment merges, planned on the sums.
        replaced = segments;
        std::set<std::uint64_t> all(unindexed.begin(), unindexed.end());
        for (const auto* s : segments) {
            for (const auto id : coverage(*s)) {
                if (live.count(id) != 0U) {
                    all.insert(id);
                }
            }
        }
        const std::vector<std::uint64_t> merged(all.begin(), all.end());
        index_build::SegmentTarget whole = where;
        whole.fragments = &merged;
        whole.coverage = nullptr;
        vector_in.delta_base = nullptr;
        vector_in.adjust_sizes = nullptr;
        vector_in.plan_sizes = &sums;
        return build_vector_on(o, whole, vector_in);
    }

    /// A vector index keeps the model of the segment it follows (its partitions, PQ codebook, HNSW
    /// parameters); a retrain trains a new one over every live fragment.
    bool build_vector() {
        if (reference != &last && !index_build::load_vector_model(dir(*reference), model, error)) {
            return fail_named();
        }
        VectorIndexOptions o;
        o.name = last.name;
        o.type = model.type;
        o.metric = model.metric;
        o.num_partitions = static_cast<std::uint32_t>(model.partitions);
        o.num_sub_vectors = static_cast<std::uint32_t>(model.m);
        o.num_bits = model.nbits;
        o.hnsw_m = model.hnsw_m;
        o.hnsw_ef_construction = model.hnsw_ef_construction;
        o.hnsw_max_level = model.hnsw_max_level;
        std::vector<std::uint64_t> stored(model.partitions, 0U);
        index_build::VectorSegmentInputs vector_in;
        vector_in.details = &reference->details_value;
        // Explicit num_indices_to_merge never adjusts partitions (builder.rs: no_partition_adjustment).
        const bool lance_default = !retrain && !options.num_indices_to_merge.has_value() && !unindexed.empty() &&
                                   model.binary_centroids.empty();
        if (lance_default && !add_stored(segments, stored)) {
            return false;
        }
        if (lance_default && !stored.empty()) {
            return build_vector_default(o, vector_in, stored);
        }
        if (!retrain) {
            vector_in.model = &model;
            if (!options.num_indices_to_merge.has_value()) {
                // A steady-state rebalance (nothing new): planned on the stored sizes of what it replaces.
                vector_in.rebalance_target = target_size;
                stored.assign(model.partitions, 0U);
                if (!add_stored(replaced, stored)) {
                    return false;
                }
                if (!stored.empty()) {
                    vector_in.plan_sizes = &stored;
                }
            }
        }
        return build_vector_on(o, where, vector_in);
    }

    bool build() {
        switch (kind) {
        case Kind::NGram:
            return build_ngram();
        case Kind::BTree:
        case Kind::Bitmap:
        case Kind::LabelList:
        case Kind::ZoneMap:
        case Kind::BloomFilter:
            return build_scalar();
        case Kind::Inverted:
            return build_inverted();
        case Kind::Vector:
            return build_vector();
        case Kind::Other:
            break;
        }
        return true;
    }

    // The replaced segments' index version, so the new segment reads as theirs did -- where the file nanolance
    // built has that version's layout and domain. A ZoneMap's version says its file layout (version 1 adds
    // negative_nan_count), so it keeps the version its file was written with. Under stable row ids nanolance's
    // segment holds row ids, so it does not take a version that says row addresses.
    void keep_index_version() {
        const bool stable = (manifest.reader_feature_flags & pb::kFlagStableRowIds) != 0U;
        const bool same_layout = kind != Kind::ZoneMap &&
                                 !(stable && index_holds_row_addresses(*reference));
        if (out.index_version != reference->index_version && kind != Kind::Vector && same_layout) {
            out.index_version = reference->index_version;
            out = pb::make_index_metadata(out.uuid, out.fields, out.name, out.dataset_version, out.fragment_ids,
                                          out.details_type_url, out.index_version, out.created_at, out.files,
                                          out.details_value);
        }
    }

    bool run() {
        if (!check_segments() || !find_unindexed() || !choose_replaced() || !build()) {
            return false;
        }
        keep_index_version();
        return true;
    }
};

bool optimize_one(const std::filesystem::path& dataset_path, const pb::Manifest& manifest, std::uint64_t version,
                  const std::vector<const pb::IndexMetadata*>& segments, const OptimizeIndicesOptions& options,
                  pb::IndexMetadata& out, std::vector<const pb::IndexMetadata*>& replaced, std::string& error) {
    OptimizeOne step(dataset_path, manifest, version, segments, options, out, replaced, error);
    return step.run();
}

}  // namespace

bool optimize_indices_once(const std::filesystem::path& dataset_path, const OptimizeIndicesOptions& options,
                           OptimizeIndicesResult& result, std::string& error);

bool dataset_optimize_indices(const std::filesystem::path& dataset_path, const OptimizeIndicesOptions& options,
                              OptimizeIndicesResult& result, std::string& error) {
    return retry_from_read_version(
        options.read_version,
        [&](ReadVersion from) {
            OptimizeIndicesOptions o = options;
            o.read_version = from;
            return optimize_indices_once(dataset_path, o, result, error);
        },
        error);
}

bool optimize_indices_once(const std::filesystem::path& dataset_path, const OptimizeIndicesOptions& options,
                           OptimizeIndicesResult& result, std::string& error) {
    error.clear();
    result = OptimizeIndicesResult{};
    pb::Manifest manifest;
    std::uint64_t version = 0;
    if (!load_read_version(dataset_path, options.read_version, manifest, version, error)) {
        return false;
    }
    result.version = version;
    // The indexes, by name, in the manifest's order; each one's segments in order.
    std::vector<std::string> names;
    std::map<std::string, std::vector<const pb::IndexMetadata*>> by_name;
    for (const auto& index : manifest.indices) {
        if (is_system_index(index)) {
            continue;
        }
        if (by_name.count(index.name) == 0U) {
            names.push_back(index.name);
        }
        by_name[index.name].push_back(&index);
    }
    if (!options.index_names.empty()) {
        for (const auto& n : options.index_names) {
            if (by_name.count(n) == 0U) {
                error = "Index not found: " + n;
                return false;
            }
        }
        names = options.index_names;
    }

    std::vector<pb::IndexMetadata> built;
    std::set<const pb::IndexMetadata*> replaced_all;
    const auto cleanup = [&] {
        for (const auto& b : built) {
            index_location::remove_index_dir(segment_dir(dataset_path, b));
        }
    };
    for (const auto& name : names) {
        pb::IndexMetadata segment;
        std::vector<const pb::IndexMetadata*> replaced;
        if (!optimize_one(dataset_path, manifest, version, by_name[name], options, segment, replaced, error)) {
            if (!error.empty()) {
                cleanup();
                return false;
            }
            continue;
        }
        replaced_all.insert(replaced.begin(), replaced.end());
        built.push_back(std::move(segment));
        result.optimized.push_back(name);
    }
    if (built.empty()) {
        return true;
    }
    pb::Manifest next = manifest;
    next.indices.clear();
    for (const auto& index : manifest.indices) {
        if (replaced_all.count(&index) == 0U) {
            next.indices.push_back(index);
        }
    }
    for (auto& b : built) {
        next.indices.push_back(b);
    }
    if (!commit_next_version(dataset_path, std::move(next), result.version, error)) {
        cleanup();
        return false;
    }
    result.committed = true;
    return true;
}

}  // namespace nano_lance
