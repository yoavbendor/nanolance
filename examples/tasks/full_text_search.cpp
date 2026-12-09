// SPDX-License-Identifier: Apache-2.0
// Full-text search: support tickets, an INVERTED index on their text, and a search ranked by BM25.
// The analyzer lowercases and stems ("crashes" matches "crash"), and results come back as row
// addresses, turned into ticket ids with take_rows.
//
// Run: ctest --test-dir build -R nano_lance_example_task_full_text_search --output-on-failure

#include "example.hpp"
#include "nanolance/fts_search.hpp"
#include "nanolance/lance_table_reader.hpp"
#include "nanolance/typed_writer.hpp"

#include <algorithm>
#include <span>
#include <string_view>

namespace tw = nano_lance::typed;
using Tickets = tw::schema<tw::column<std::int64_t, "ticket">, tw::column<std::string_view, "text">>;

int main() {
    example::ScratchDir dir("nanolance_example_full_text_search");
    const auto path = dir.path / "tickets.lance";
    const std::vector<std::string_view> texts = {
        "The app crashes when I open settings",  // 100
        "Billing page shows the wrong currency",  // 101
        "Crash on startup after the update",      // 102
        "How do I export my data?",               // 103
        "Settings are not saved after a crash",   // 104
        "Dark mode request",                      // 105
    };
    std::vector<std::int64_t> ids;
    for (std::size_t i = 0; i < texts.size(); ++i) ids.push_back(100 + std::int64_t(i));
    {
        tw::writer<Tickets> w(path.c_str());
        if (!w.write_batch(std::span(ids), std::span(texts)) || !w.commit()) return example::fail("write", w.last_error());
    }

    std::uint64_t version = 0;
    std::string error;
    if (!nano_lance::dataset_create_inverted_index(path, "text", {}, version, error))
        return example::fail("create index", error);

    nano_lance::FtsSearchRequest request;  // Lance's JSON query form; match, phrase, boolean, fuzzy...
    if (!nano_lance::parse_fts_query(R"({"match": {"column": "text", "terms": "crashes"}})", request.query, error))
        return example::fail("query", error);
    nano_lance::FtsSearchResult result;
    if (!nano_lance::dataset_full_text_search(path, request, result, error)) return example::fail("search", error);

    std::vector<std::uint64_t> sorted = result.row_ids;  // addresses, best first; take_rows wants them ascending
    std::sort(sorted.begin(), sorted.end());
    const std::vector<std::string> columns = {"ticket"};
    nano_lance::LanceScanRequest take;
    take.columns = &columns;
    nano_lance::ReadResult rows;
    if (!nano_lance::lance_dataset_take_rows(path, take, sorted, rows.schema, rows.batches, error))
        return example::fail("take_rows", error);
    std::vector<std::int64_t> found = example::ints(rows, "ticket");
    std::sort(found.begin(), found.end());
    if (found != std::vector<std::int64_t>{100, 102, 104}) return example::fail("expected tickets 100, 102 and 104");
    std::printf("\"crashes\" matched tickets 100, 102, 104; best score %.3f\n", result.scores[0]);
    return 0;
}
