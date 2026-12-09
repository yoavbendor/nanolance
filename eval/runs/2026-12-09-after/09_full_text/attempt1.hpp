#pragma once
#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

#include <nanoarrow/nanoarrow.h>

#include "nanolance/fts_search.hpp"
#include "nanolance/lance_table_reader.hpp"

inline std::vector<std::int64_t> ids_matching(const std::string& path, const std::string& word) {
    std::vector<std::int64_t> out;
    try {
        std::uint64_t version = 0;
        std::string error;
        nano_lance::InvertedIndexOptions options;
        if (!nano_lance::dataset_create_inverted_index(path, "text", options, version, error)) return {};

        nano_lance::FtsSearchRequest request;
        request.query.kind = nano_lance::FtsQuery::Kind::Match;
        request.query.text = word;
        request.query.columns = {"text"};
        nano_lance::FtsSearchResult result;
        if (!nano_lance::dataset_full_text_search(path, request, result, error)) return {};
        if (result.row_ids.empty()) return {};

        std::vector<std::uint64_t> addresses = result.row_ids;
        std::sort(addresses.begin(), addresses.end());
        addresses.erase(std::unique(addresses.begin(), addresses.end()), addresses.end());

        const std::vector<std::string> columns = {"id"};
        nano_lance::LanceScanRequest scan;
        scan.columns = &columns;
        ArrowSchema schema{};
        std::vector<ArrowArray> batches;
        if (!nano_lance::lance_dataset_take_rows(path, scan, addresses, schema, batches, error)) return {};

        bool ok = true;
        for (auto& b : batches) {
            int idx = -1;
            for (std::int64_t i = 0; i < schema.n_children; ++i) {
                if (std::string(schema.children[i]->name) == "id") idx = static_cast<int>(i);
            }
            if (idx < 0 || b.n_children <= idx) { ok = false; continue; }
            const ArrowArray* col = b.children[idx];
            const auto* data = static_cast<const std::int64_t*>(col->buffers[1]);
            for (std::int64_t r = 0; r < b.length; ++r) out.push_back(data[col->offset + r]);
        }
        for (auto& b : batches) b.release(&b);
        if (schema.release) schema.release(&schema);
        if (!ok) return {};
        std::sort(out.begin(), out.end());
        return out;
    } catch (...) {
        return {};
    }
}
