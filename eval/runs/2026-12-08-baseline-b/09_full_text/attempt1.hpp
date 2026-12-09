#pragma once
#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <string>
#include <unordered_map>
#include <vector>

#include <nanoarrow/nanoarrow.h>

#include "nanolance/fts_search.hpp"
#include "nanolance/lance_table_reader.hpp"

inline std::vector<std::int64_t> ids_matching(const std::string& path, const std::string& word) {
    try {
        namespace nl = nano_lance;
        std::filesystem::path p(path);
        std::string error;

        nl::InvertedIndexOptions opts;
        opts.replace = true;
        std::uint64_t new_version = 0;
        if (!nl::dataset_create_inverted_index(p, "text", opts, new_version, error)) return {};

        nl::FtsSearchRequest req;
        req.query.kind = nl::FtsQuery::Kind::Match;
        req.query.text = word;
        req.query.columns = {"text"};
        nl::FtsSearchResult res;
        if (!nl::dataset_full_text_search(p, req, res, error)) return {};
        if (res.row_ids.empty()) return {};

        // Map row addresses to ids by scanning the id column with row addresses.
        std::vector<std::string> cols = {"id"};
        nl::LanceScanRequest sr;
        sr.columns = &cols;
        sr.with_row_address = true;
        ArrowSchema schema{};
        std::vector<ArrowArray> batches;
        if (!nl::lance_dataset_scan(p, sr, schema, batches, error)) return {};

        std::unordered_map<std::uint64_t, std::int64_t> addr_to_id;
        bool ok = true;
        for (auto& b : batches) {
            if (b.n_children < 2) { ok = false; continue; }
            const ArrowArray* idc = b.children[0];
            const ArrowArray* adc = b.children[1];
            const auto* ids = static_cast<const std::int64_t*>(idc->buffers[1]);
            const auto* ads = static_cast<const std::uint64_t*>(adc->buffers[1]);
            for (std::int64_t i = 0; i < b.length; ++i) {
                addr_to_id[ads[adc->offset + b.offset + i]] = ids[idc->offset + b.offset + i];
            }
        }
        for (auto& b : batches) if (b.release) ArrowArrayRelease(&b);
        if (schema.release) ArrowSchemaRelease(&schema);
        if (!ok) return {};

        std::vector<std::int64_t> out;
        for (auto a : res.row_ids) {
            auto it = addr_to_id.find(a);
            if (it != addr_to_id.end()) out.push_back(it->second);
        }
        std::sort(out.begin(), out.end());
        return out;
    } catch (...) {
        return {};
    }
}
