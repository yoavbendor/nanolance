#pragma once
#include <nanoarrow/nanoarrow.h>

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

#include "nanolance/fts_search.hpp"
#include "nanolance/lance_table_reader.hpp"

inline std::vector<std::int64_t> ids_matching(const std::string& path, const std::string& word) {
    std::vector<std::int64_t> ids;
    std::uint64_t version = 0;
    std::string error;
    if (!nano_lance::dataset_create_inverted_index(path, "text", {}, version, error)) return ids;
    nano_lance::FtsSearchRequest request;
    if (!nano_lance::parse_fts_query(R"({"match": {"column": "text", "terms": ")" + word + R"("}})",
                                     request.query, error))
        return ids;
    nano_lance::FtsSearchResult result;
    if (!nano_lance::dataset_full_text_search(path, request, result, error)) return ids;
    std::vector<std::uint64_t> rows = result.row_ids;  // row addresses
    std::sort(rows.begin(), rows.end());
    const std::vector<std::string> columns = {"id"};
    nano_lance::LanceScanRequest take;
    take.columns = &columns;
    ArrowSchema schema{};
    std::vector<ArrowArray> batches;
    if (!nano_lance::lance_dataset_take_rows(path, take, rows, schema, batches, error)) return ids;
    for (auto& b : batches) {
        ArrowArrayView view;
        ArrowArrayViewInitFromSchema(&view, schema.children[0], nullptr);
        if (ArrowArrayViewSetArray(&view, b.children[0], nullptr) == NANOARROW_OK)
            for (int64_t i = 0; i < b.length; ++i) ids.push_back(ArrowArrayViewGetIntUnsafe(&view, i));
        ArrowArrayViewReset(&view);
        b.release(&b);
    }
    schema.release(&schema);
    std::sort(ids.begin(), ids.end());
    return ids;
}
