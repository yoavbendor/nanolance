#pragma once
#include <nanoarrow/nanoarrow.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "nanolance/fts_search.hpp"
#include "nanolance/lance_table_reader.hpp"

inline std::vector<std::int64_t> ids_matching(const std::string& path, const std::string& word) {
    std::vector<std::int64_t> out;
    try {
        const std::filesystem::path p(path);
        nano_lance::InvertedIndexOptions io;
        io.name = "text_idx";
        io.replace = true;
        std::uint64_t ver = 0;
        std::string err;
        if (!nano_lance::dataset_create_inverted_index(p, "text", io, ver, err)) return {};

        nano_lance::FtsSearchRequest req;
        req.query.kind = nano_lance::FtsQuery::Kind::Match;
        req.query.text = word;
        req.query.columns = {"text"};
        nano_lance::FtsSearchResult res;
        if (!nano_lance::dataset_full_text_search(p, req, res, err)) return {};
        if (res.row_ids.empty()) return {};
        std::unordered_set<std::uint64_t> want(res.row_ids.begin(), res.row_ids.end());

        const std::vector<std::string> cols = {"id"};
        nano_lance::LanceScanRequest sr;
        sr.columns = &cols;
        sr.with_row_address = true;
        ArrowSchema schema{};
        std::vector<ArrowArray> batches;
        if (!nano_lance::lance_dataset_scan(p, sr, schema, batches, err)) return {};
        bool ok = true;
        for (auto& b : batches) {
            if (!ok) { if (b.release) b.release(&b); continue; }
            ArrowArrayView v;
            ArrowArrayViewInitFromSchema(&v, &schema, nullptr);
            if (ArrowArrayViewSetArray(&v, &b, nullptr) != NANOARROW_OK || v.n_children < 2) {
                ok = false;
            } else {
                for (std::int64_t i = 0; i < v.length; ++i) {
                    const auto addr = static_cast<std::uint64_t>(
                        ArrowArrayViewGetIntUnsafe(v.children[1], i));
                    if (want.count(addr)) out.push_back(ArrowArrayViewGetIntUnsafe(v.children[0], i));
                }
            }
            ArrowArrayViewReset(&v);
            if (b.release) b.release(&b);
        }
        if (schema.release) schema.release(&schema);
        if (!ok) return {};
        std::sort(out.begin(), out.end());
        return out;
    } catch (...) {
        return {};
    }
}
