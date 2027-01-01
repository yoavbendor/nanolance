// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Yoav Bendor
//
// Building an INVERTED (full-text) index in Lance 12's format (docs/FTS_INDEX.md): the column's
// documents are tokenized as the index's analyzer does, token ids given in order of first
// appearance, and the four files and manifest entry written as Lance's InvertedIndexBuilder writes
// them, one partition holding every document.

#include "index/fts/inverted_segment.hpp"
#include "index/segment.hpp"
#include "nanolance/fts_search.hpp"

#include "index/fts/fts_document_text.hpp"
#include "index/fts/fts_fst.hpp"
#include "base/fts_json.hpp"
#include "index/fts/fts_posting.hpp"
#include "arrow/arrow_owned.hpp"
#include "base/bytes.hpp"
#include "base/uuid.hpp"
#include "index/index_files.hpp"
#include "table/index_location.hpp"
#include "nanolance/dataset_commit.hpp"
#include "nanolance/lance_table_reader.hpp"
#include "nanolance/manifest_reader.hpp"
#include "nanolance/parallel.hpp"
#include "nanolance/row_ids.hpp"

#include "lance_minimal.pb.hpp"

#include <bit>
#include <nanoarrow/nanoarrow.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <functional>
#include <limits>
#include <optional>
#include <system_error>
#include <unordered_map>

namespace nano_lance {
namespace {

using arrow_owned::OwnedArray;
using arrow_owned::OwnedSchema;
using index_files::WrittenFile;

constexpr float kK1 = 1.2F;
constexpr float kB = 0.75F;
constexpr std::size_t kLevel1Blocks = 32;  // Lance's IMPACT_LEVEL1_BLOCKS

float idf(std::uint64_t token_docs, std::uint64_t num_docs) {
    const auto n = static_cast<float>(num_docs);
    const auto t = static_cast<float>(token_docs);
    return std::log((n - t + 0.5F) / (t + 0.5F) + 1.0F);
}

// ── protobuf ────────────────────────────────────────────────────────────────────────────────────

void put_key(std::vector<std::uint8_t>& out, std::uint32_t field, std::uint32_t wire) {
    fts::put_varint(out, (static_cast<std::uint64_t>(field) << 3U) | wire);
}

void put_uint(std::vector<std::uint8_t>& out, std::uint32_t field, std::uint64_t v) {
    put_key(out, field, 0);
    fts::put_varint(out, v);
}

void put_string(std::vector<std::uint8_t>& out, std::uint32_t field, const std::string& s) {
    put_key(out, field, 2);
    fts::put_varint(out, s.size());
    out.insert(out.end(), s.begin(), s.end());
}

/// InvertedIndexDetails, as Lance 12 fills it in (the language is kept as a JSON string).
/// The posting tail codec of format `format_version` (metadata.lance's posting_tail_codec).
std::string posting_tail_codec(std::uint32_t format_version) {
    return format_version == 1U ? "fixed32_v1" : "varint_delta_v1";
}

std::vector<std::uint8_t> index_details(const fts::AnalyzerParams& p, DocGranularity granularity) {
    std::vector<std::uint8_t> out;
    // An index with nanolance's own settings names its tokenizer as params_json does, so Lance refuses it.
    put_string(out, 1, p.extended() ? std::string(fts::kNanolanceBase) + p.base_tokenizer : p.base_tokenizer);
    put_string(out, 2, fts::json::quote(p.language));
    if (p.with_position) {
        put_uint(out, 3, 1);
    }
    if (p.max_token_length) {
        put_uint(out, 4, *p.max_token_length);
    }
    const auto flag = [&](std::uint32_t field, bool v) {
        if (v) {
            put_uint(out, field, 1);
        }
    };
    flag(5, p.lower_case);
    flag(6, p.stem);
    flag(7, p.remove_stop_words);
    flag(8, p.ascii_folding);
    if (p.min_ngram_length != 0U) {
        put_uint(out, 9, p.min_ngram_length);
    }
    if (p.max_ngram_length != 0U) {
        put_uint(out, 10, p.max_ngram_length);
    }
    flag(11, p.prefix_only);
    put_uint(out, 12, p.block_size);
    if (p.base_tokenizer == "code") {
        // code_config (CodeTokenizerConfig, index_old.proto). The two optional flags are written even when
        // false, as an explicit index-time choice; proto3 leaves out the other false ones.
        std::vector<std::uint8_t> code;
        if (p.split_identifiers) {
            put_uint(code, 1, 1);
        }
        put_uint(code, 2, p.split_on_numerics ? 1U : 0U);
        put_uint(code, 3, p.preserve_original ? 1U : 0U);
        if (p.index_operators) {
            put_uint(code, 4, 1);
        }
        put_string(out, 13, std::string(code.begin(), code.end()));
    }
    put_uint(out, 15, fts::resolved_format_version(p));  // posting_format_version
    if (granularity == DocGranularity::ListElement) {
        put_uint(out, 14, 1);  // document_granularity: LIST_ELEMENT (ROW is the default, left out)
    }
    return out;
}

// ── impacts (lance-index impact.rs) ─────────────────────────────────────────────────────────────

struct Impact {
    std::uint32_t doc;
    std::uint32_t freq;
    std::uint32_t doc_len;
};

std::uint8_t quantize_doc_length(std::uint32_t value) {
    const std::uint32_t bits = fts::bit_width(value);
    if (bits < 4U) {
        return static_cast<std::uint8_t>(value);
    }
    const std::uint32_t shift = bits - 4U;
    return static_cast<std::uint8_t>(((value >> shift) & 0x07U) | ((shift + 1U) << 3U));
}

/// One impact entry: the last document, then the (frequency, quantized length) frontier -- for
/// each frequency the shortest document, keeping only pairs no other pair dominates.
void encode_impact_entry(const std::vector<Impact>& docs, std::vector<std::pair<std::uint32_t, std::uint32_t>>& scratch,
                         std::vector<std::uint8_t>& out) {
    out.clear();
    auto& min_lens = scratch;
    min_lens.clear();
    for (const auto& d : docs) {
        min_lens.emplace_back(d.freq, d.doc_len);
    }
    std::sort(min_lens.begin(), min_lens.end());
    std::size_t w = 0;
    for (std::size_t r = 0; r < min_lens.size(); ++r) {
        if (w > 0 && min_lens[w - 1].first == min_lens[r].first) {
            continue;  // sorted: the first of a frequency is its shortest document
        }
        min_lens[w++] = min_lens[r];
    }
    min_lens.resize(w);
    std::vector<std::pair<std::uint32_t, std::uint8_t>> frontier;
    std::uint32_t best = std::numeric_limits<std::uint32_t>::max();
    for (std::size_t i = min_lens.size(); i-- > 0;) {
        if (min_lens[i].second < best) {
            frontier.emplace_back(min_lens[i].first, 0);
            frontier.back().second = quantize_doc_length(min_lens[i].second);
            best = min_lens[i].second;
        }
    }
    std::reverse(frontier.begin(), frontier.end());
    std::vector<std::pair<std::uint32_t, std::uint8_t>> quantized;
    for (const auto& [freq, norm] : frontier) {
        if (!quantized.empty() && quantized.back().second == norm) {
            quantized.back().first = freq;
        } else {
            quantized.emplace_back(freq, norm);
        }
    }
    fts::put_varint(out, docs.back().doc);
    fts::put_varint(out, quantized.size());
    std::uint32_t prev_freq = 0;
    std::uint8_t prev_norm = 0;
    for (const auto& [freq, norm] : quantized) {
        const auto norm_delta = static_cast<std::uint8_t>(norm - prev_norm);
        const bool explicit_norm = norm_delta != 1U;
        fts::put_varint(out, (static_cast<std::uint64_t>(freq - prev_freq - 1U) << 1U) | (explicit_norm ? 1U : 0U));
        if (explicit_norm) {
            out.push_back(norm_delta);
        }
        prev_freq = freq;
        prev_norm = norm;
    }
}

// ── Arrow ───────────────────────────────────────────────────────────────────────────────────────

bool field(ArrowSchema* s, const char* name, ArrowType type, bool nullable) {
    if (ArrowSchemaInitFromType(s, type) != NANOARROW_OK || ArrowSchemaSetName(s, name) != NANOARROW_OK) {
        return false;
    }
    if (!nullable) {
        s->flags &= ~ARROW_FLAG_NULLABLE;
    }
    return true;
}

bool list_field(ArrowSchema* s, const char* name) {
    if (ArrowSchemaInitFromType(s, NANOARROW_TYPE_LIST) != NANOARROW_OK || ArrowSchemaSetName(s, name) != NANOARROW_OK ||
        ArrowSchemaSetType(s->children[0], NANOARROW_TYPE_LARGE_BINARY) != NANOARROW_OK ||
        ArrowSchemaSetName(s->children[0], "item") != NANOARROW_OK) {
        return false;
    }
    s->flags &= ~ARROW_FLAG_NULLABLE;
    return true;
}

/// `_position`: list<list<large_binary>>, a posting's documents, each a list of compressed blocks.
bool legacy_position_field(ArrowSchema* s) {
    if (ArrowSchemaInitFromType(s, NANOARROW_TYPE_LIST) != NANOARROW_OK ||
        ArrowSchemaSetName(s, "_position") != NANOARROW_OK ||
        ArrowSchemaInitFromType(s->children[0], NANOARROW_TYPE_LIST) != NANOARROW_OK ||
        ArrowSchemaSetName(s->children[0], "item") != NANOARROW_OK ||
        ArrowSchemaSetType(s->children[0]->children[0], NANOARROW_TYPE_LARGE_BINARY) != NANOARROW_OK ||
        ArrowSchemaSetName(s->children[0]->children[0], "item") != NANOARROW_OK) {
        return false;
    }
    s->flags &= ~ARROW_FLAG_NULLABLE;
    return true;
}

bool struct_schema(ArrowSchema& out, std::size_t n) {
    ArrowSchemaInit(&out);
    return ArrowSchemaSetTypeStruct(&out, static_cast<std::int64_t>(n)) == NANOARROW_OK;
}

bool start(const ArrowSchema& schema, ArrowArray& out) {
    return ArrowArrayInitFromSchema(&out, &schema, nullptr) == NANOARROW_OK &&
           ArrowArrayStartAppending(&out) == NANOARROW_OK;
}

bool finish(ArrowArray& batch, std::int64_t rows, std::string& error) {
    batch.length = rows;  // every child holds `rows` values; no nulls
    batch.null_count = 0;
    ArrowError e{};
    if (ArrowArrayFinishBuildingDefault(&batch, &e) != NANOARROW_OK) {
        error = std::string("cannot assemble a batch: ") + e.message;
        return false;
    }
    return true;
}

bool append_bytes(ArrowArray* a, const std::uint8_t* data, std::size_t size) {
    ArrowBufferView v;
    v.data.as_uint8 = data;
    v.size_bytes = static_cast<std::int64_t>(size);
    return ArrowArrayAppendBytes(a, v) == NANOARROW_OK;
}

LanceFileExtras bitpacked() {
    LanceFileExtras extras;
    extras.bitpack_integers = true;
    return extras;
}

// ── the index ───────────────────────────────────────────────────────────────────────────────────

struct Built {
    std::vector<std::uint64_t> row_ids;
    std::vector<std::uint32_t> num_tokens;
    std::uint64_t total_tokens = 0;
    std::vector<std::string> tokens;  // by id
    std::unordered_map<std::string, std::uint32_t> ids;
    std::vector<std::vector<std::uint32_t>> docs;   // by token id
    std::vector<std::vector<std::uint32_t>> freqs;  // by token id
    /// with_position: by token id, every posting's positions in order (freqs[t][k] for posting k).
    bool with_positions = false;
    std::vector<std::vector<std::uint32_t>> positions;
    std::uint32_t format_version = 2;  // 1: fixed32_v1 tails and the legacy per-document _position
    std::size_t block_size = 128;      // posting blocks: 128 (BitPacker4x) or 256 (BitPacker8x)
    /// ListElement: one document per list element (`doc_index` is its position in the list), null and
    /// empty elements included; Row: one per row (no `doc_index`).
    bool elements = false;
    std::vector<std::uint32_t> doc_index;
};

/// One document: its tokens (already positioned) and length (Analyzer::document_length) given their row
/// address and, for a list-element index, the element's position. Ids and postings follow in document order.
void append_document(Built& b, std::vector<fts::Token>& tokens, std::uint32_t length, std::uint64_t row_id,
                     std::uint32_t element, std::vector<std::pair<std::uint32_t, std::uint32_t>>& counts) {
    const auto doc = static_cast<std::uint32_t>(b.row_ids.size());
    b.row_ids.push_back(row_id);
    b.num_tokens.push_back(length);
    b.total_tokens += length;
    if (b.elements) {
        b.doc_index.push_back(element);
    }
    counts.clear();
    for (auto& t : tokens) {
        auto [it, inserted] = b.ids.emplace(t.text, static_cast<std::uint32_t>(b.tokens.size()));
        if (inserted) {
            b.tokens.push_back(std::move(t.text));
            b.docs.emplace_back();
            b.freqs.emplace_back();
            if (b.with_positions) {
                b.positions.emplace_back();
            }
        }
        counts.emplace_back(it->second, b.with_positions ? t.position : 0U);
    }
    std::sort(counts.begin(), counts.end());
    for (std::size_t i = 0; i < counts.size();) {
        std::size_t j = i;
        while (j < counts.size() && counts[j].first == counts[i].first) {
            ++j;
        }
        b.docs[counts[i].first].push_back(doc);
        b.freqs[counts[i].first].push_back(static_cast<std::uint32_t>(j - i));
        if (b.with_positions) {
            auto& p = b.positions[counts[i].first];
            for (std::size_t k = i; k < j; ++k) {
                p.push_back(counts[k].second);
            }
        }
        i = j;
    }
}

/// A list-element batch's documents: one per element of each non-null row, in row order then element
/// order. Each element is tokenized alone, so its positions start at 0 (Lance's element documents).
bool add_element_documents(const ArrowArrayView* text, const std::vector<const ArrowArrayView*>& above,
                           const ArrowArrayView* addr, const ArrowArrayView& view, std::int64_t length,
                           const fts::Analyzer& analyzer, const AddressToRowId& to_row_id, Built& b,
                           std::string& error) {
    struct Element {
        std::int64_t row;  // the row, as the column's accessors take it
        std::uint32_t k;   // the element's position in its list
        std::string_view text;
        bool present;
    };
    std::vector<Element> elements;
    const ArrowArrayView* values = text->children[0];
    for (std::int64_t r = 0; r < length; ++r) {
        const std::int64_t row = view.offset + r;
        if (ArrowArrayViewIsNull(text, row) || fts::null_above(above, row)) {
            continue;  // a null row (or one under a null struct) has no documents
        }
        const std::int64_t first = ArrowArrayViewListChildOffset(text, text->offset + row);
        const std::int64_t last = ArrowArrayViewListChildOffset(text, text->offset + row + 1);
        for (std::int64_t e = first; e < last; ++e) {
            Element el{row, static_cast<std::uint32_t>(e - first), {}, !ArrowArrayViewIsNull(values, e)};
            if (el.present) {
                const ArrowStringView sv = ArrowArrayViewGetStringUnsafe(values, e);
                el.text = std::string_view(sv.data, static_cast<std::size_t>(sv.size_bytes));
            }
            elements.push_back(el);
        }
    }
    std::vector<std::vector<fts::Token>> tokens(elements.size());
    const std::size_t chunk = 1024;
    parallel::for_each((elements.size() + chunk - 1) / chunk, [&](std::size_t c) {
        for (std::size_t i = c * chunk; i < std::min(elements.size(), (c + 1) * chunk); ++i) {
            if (elements[i].present && !elements[i].text.empty()) {
                analyzer.tokenize(elements[i].text, tokens[i]);
            }
        }
    });
    std::vector<std::pair<std::uint32_t, std::uint32_t>> counts;  // token id, position
    for (std::size_t i = 0; i < elements.size(); ++i) {
        if (b.row_ids.size() >= std::numeric_limits<std::uint32_t>::max()) {
            error = "more than 2^32 documents";
            return false;
        }
        const std::uint64_t row_id = to_row_id(ArrowArrayViewGetUIntUnsafe(addr, elements[i].row));
        append_document(b, tokens[i], analyzer.document_length(tokens[i]), row_id, elements[i].k, counts);
    }
    return true;
}

/// The documents of `batches` (column 0 text, column 1 row address), added in order.
bool add_documents(const ArrowSchema& schema, std::vector<ArrowArray>& batches, const fts::Analyzer& analyzer,
                   const AddressToRowId& to_row_id, Built& b, const std::vector<std::string>& below,
                   std::string& error,
                   const std::function<void(std::size_t rows, std::uint64_t fragment)>* batch_done = nullptr) {
    // The text leaf: `below` names the struct fields under the top-level column (none for a top-level column).
    std::vector<std::size_t> path;
    if (!fts::text_child_path(schema.children[0], below, path)) {
        error = "the scanned batches have no text column";
        return false;
    }
    for (auto& batch : batches) {
        ArrowArrayView view{};
        ArrowError e{};
        if (ArrowArrayViewInitFromSchema(&view, &schema, &e) != NANOARROW_OK ||
            ArrowArrayViewSetArray(&view, &batch, &e) != NANOARROW_OK) {
            ArrowArrayViewReset(&view);
            error = std::string("cannot read a batch: ") + e.message;
            return false;
        }
        std::vector<const ArrowArrayView*> above;  // the structs above the text, null where they are
        const ArrowArrayView* text = fts::text_view_at(view.children[0], path, above);
        const ArrowArrayView* addr = view.children[1];
        if (text == nullptr) {
            ArrowArrayViewReset(&view);
            error = "the scanned batches have no text column";
            return false;
        }
        // A scan's batches do not cross fragments: the first row's names the batch's.
        const std::uint64_t fragment =
            batch.length > 0 ? ArrowArrayViewGetUIntUnsafe(addr, view.offset) >> 32U : 0U;
        if (b.elements) {
            const bool ok = add_element_documents(text, above, addr, view, batch.length, analyzer, to_row_id, b, error);
            ArrowArrayViewReset(&view);
            if (!ok) {
                return false;
            }
            if (batch_done != nullptr && batch.length > 0) {
                (*batch_done)(static_cast<std::size_t>(batch.length), fragment);
            }
            continue;
        }
        const fts::TextColumn kind = fts::text_column_kind(text);
        const auto rows = static_cast<std::size_t>(batch.length);
        // Tokenize side by side; then give ids and postings in row order.
        std::vector<std::vector<fts::Token>> tokens(rows);
        const std::size_t chunk = 1024;
        parallel::for_each((rows + chunk - 1) / chunk, [&](std::size_t c) {
            std::string joined;  // a list row's text, joined as Lance joins it
            for (std::size_t r = c * chunk; r < std::min(rows, (c + 1) * chunk); ++r) {
                const std::int64_t row = view.offset + static_cast<std::int64_t>(r);
                std::string_view document;
                if (!fts::null_above(above, row) && fts::row_text(text, kind, row, joined, document)) {
                    analyzer.tokenize(document, tokens[r]);
                }
            }
        });
        std::vector<std::pair<std::uint32_t, std::uint32_t>> counts;  // token id, position
        for (std::size_t r = 0; r < rows; ++r) {
            if (tokens[r].empty()) {
                continue;
            }
            if (b.row_ids.size() >= std::numeric_limits<std::uint32_t>::max()) {
                ArrowArrayViewReset(&view);
                error = "more than 2^32 documents";
                return false;
            }
            const std::uint64_t row_id = to_row_id(ArrowArrayViewGetUIntUnsafe(addr, view.offset + static_cast<std::int64_t>(r)));
            append_document(b, tokens[r], analyzer.document_length(tokens[r]), row_id, 0U, counts);
        }
        ArrowArrayViewReset(&view);
        if (batch_done != nullptr && rows > 0) {
            (*batch_done)(rows, fragment);
        }
    }
    return true;
}

bool write_tokens(const std::filesystem::path& dir, const Built& b, std::vector<WrittenFile>& files,
                  std::string& error) {
    std::vector<std::uint32_t> order(b.tokens.size());
    for (std::uint32_t i = 0; i < order.size(); ++i) {
        order[i] = i;
    }
    std::sort(order.begin(), order.end(), [&](std::uint32_t x, std::uint32_t y) { return b.tokens[x] < b.tokens[y]; });
    fts::FstBuilder fst;
    std::uint64_t total_length = 0;
    for (const auto id : order) {
        if (!fst.insert(b.tokens[id], id, error)) {
            return false;
        }
        total_length += b.tokens[id].size();
    }
    const auto bytes = fst.finish();
    OwnedSchema schema;
    OwnedArray batch;
    const auto next_id = static_cast<std::uint32_t>(b.tokens.size());
    if (!struct_schema(schema.s, 3) || !field(schema.s.children[0], "_token_fst_bytes", NANOARROW_TYPE_LARGE_BINARY, false) ||
        !field(schema.s.children[1], "_token_next_id", NANOARROW_TYPE_UINT32, false) ||
        !field(schema.s.children[2], "_token_total_length", NANOARROW_TYPE_UINT64, false) || !start(schema.s, batch.a) ||
        !append_bytes(batch.a.children[0], bytes.data(), bytes.size()) ||
        ArrowArrayAppendUInt(batch.a.children[1], next_id) != NANOARROW_OK ||
        ArrowArrayAppendUInt(batch.a.children[2], total_length) != NANOARROW_OK || !finish(batch.a, 1, error)) {
        if (error.empty()) {
            error = "out of memory";
        }
        return false;
    }
    return index_files::write_file(dir, "part_0_tokens.lance", schema.s, batch.a, bitpacked(), files, error);
}

bool write_docs(const std::filesystem::path& dir, const Built& b, std::vector<WrittenFile>& files, std::string& error) {
    OwnedSchema schema;
    OwnedArray batch;
    // Lance's v3 layout for list elements adds the element's position in its list.
    const std::int64_t columns = b.elements ? 3 : 2;
    if (!struct_schema(schema.s, columns) || !field(schema.s.children[0], "_rowid", NANOARROW_TYPE_UINT64, false) ||
        !field(schema.s.children[1], "_num_tokens", NANOARROW_TYPE_UINT32, false) ||
        (b.elements && !field(schema.s.children[2], "_doc_index_0", NANOARROW_TYPE_UINT32, false)) ||
        !start(schema.s, batch.a)) {
        error = "out of memory";
        return false;
    }
    for (std::size_t d = 0; d < b.row_ids.size(); ++d) {
        if (ArrowArrayAppendUInt(batch.a.children[0], b.row_ids[d]) != NANOARROW_OK ||
            ArrowArrayAppendUInt(batch.a.children[1], b.num_tokens[d]) != NANOARROW_OK ||
            (b.elements && ArrowArrayAppendUInt(batch.a.children[2], b.doc_index[d]) != NANOARROW_OK)) {
            error = "out of memory";
            return false;
        }
    }
    if (!finish(batch.a, static_cast<std::int64_t>(b.row_ids.size()), error)) {
        return false;
    }
    LanceFileExtras extras;
    extras.bitpack_integers = true;
    extras.schema_metadata["total_tokens"] = bytes_of(std::to_string(b.total_tokens));
    return index_files::write_file(dir, "part_0_docs.lance", schema.s, batch.a, extras, files, error);
}

/// The posting lists, by token id: blocks of 128 with Lance's block scores, the best of them, the
/// length and the impact skip data (an entry per block, then one per 32 blocks).
/// One posting block's positions as Lance's PackedDelta stream (encoding.rs): each document's
/// positions as deltas (the first absolute), 128 at a time bit-packed after a bit-width byte, the
/// rest as varints.
void encode_position_block(const std::uint32_t* positions, const std::uint32_t* freqs, std::size_t docs,
                           std::vector<std::uint8_t>& out) {
    std::uint32_t pending[fts::kPostingBlock];
    std::size_t count = 0;
    std::uint8_t packed[fts::kPostingBlock * 4];
    const auto push = [&](std::uint32_t delta) {
        pending[count++] = delta;
        if (count == fts::kPostingBlock) {
            std::uint32_t any = 0;
            for (const auto v : pending) {
                any |= v;
            }
            const auto bits = static_cast<std::uint8_t>(std::bit_width(any));
            fts::bitpack4x_pack(pending, bits, packed);
            out.push_back(bits);
            out.insert(out.end(), packed, packed + static_cast<std::size_t>(bits) * fts::kPostingBlock / 8U);
            count = 0;
        }
    };
    std::size_t at = 0;
    for (std::size_t d = 0; d < docs; ++d) {
        for (std::uint32_t i = 0; i < freqs[d]; ++i, ++at) {
            push(i == 0U ? positions[at] : positions[at] - positions[at - 1U]);
        }
    }
    for (std::size_t i = 0; i < count; ++i) {
        fts::put_varint(out, pending[i]);
    }
}

/// One document's positions as lance-index's compress_positions writes them, one element each: the
/// count (u32), a sorted block per full 128 positions ([u32 first][u8 bits][packed deltas]), then the
/// remainder's plain u32s.
void legacy_position_elements(const std::uint32_t* positions, std::size_t n,
                              std::vector<std::vector<std::uint8_t>>& out) {
    out.clear();
    std::vector<std::uint8_t> head(4);
    const auto count = static_cast<std::uint32_t>(n);
    std::memcpy(head.data(), &count, 4);
    out.push_back(std::move(head));
    std::size_t at = 0;
    for (; at + fts::kPostingBlock <= n; at += fts::kPostingBlock) {
        std::uint32_t deltas[fts::kPostingBlock];
        std::uint32_t any = 0;
        for (std::size_t i = 0; i < fts::kPostingBlock; ++i) {
            deltas[i] = positions[at + i] - (i == 0 ? positions[at] : positions[at + i - 1]);
            any |= deltas[i];
        }
        const std::uint8_t bits = fts::bit_width(any);
        std::vector<std::uint8_t> block(5 + 16U * bits);
        std::memcpy(block.data(), &positions[at], 4);
        block[4] = bits;
        fts::bitpack4x_pack(deltas, bits, block.data() + 5);
        out.push_back(std::move(block));
    }
    if (at < n) {
        std::vector<std::uint8_t> rest(4 * (n - at));
        std::memcpy(rest.data(), positions + at, rest.size());
        out.push_back(std::move(rest));
    }
}

bool write_postings(const std::filesystem::path& dir, const Built& b, std::vector<WrittenFile>& files,
                    std::string& error) {
    OwnedSchema schema;
    OwnedArray batch;
    const bool with_positions = b.with_positions;
    const bool legacy = with_positions && b.format_version == 1U;  // one _position per posting
    if (!struct_schema(schema.s, with_positions ? (legacy ? 5 : 6) : 4) ||
        !list_field(schema.s.children[0], "_posting") ||
        !field(schema.s.children[1], "_max_score", NANOARROW_TYPE_FLOAT, false) ||
        !field(schema.s.children[2], "_length", NANOARROW_TYPE_UINT32, false) ||
        !list_field(schema.s.children[3], "_impacts") ||
        (with_positions && !legacy &&
         (!field(schema.s.children[4], "_compressed_position", NANOARROW_TYPE_LARGE_BINARY, false) ||
          ArrowSchemaInitFromType(schema.s.children[5], NANOARROW_TYPE_LIST) != NANOARROW_OK ||
          ArrowSchemaSetName(schema.s.children[5], "_position_block_offset") != NANOARROW_OK ||
          ArrowSchemaSetType(schema.s.children[5]->children[0], NANOARROW_TYPE_UINT32) != NANOARROW_OK)) ||
        (legacy && !legacy_position_field(schema.s.children[4])) || !start(schema.s, batch.a)) {
        error = "out of memory";
        return false;
    }
    if (with_positions && !legacy) {
        schema.s.children[5]->flags &= ~ARROW_FLAG_NULLABLE;
    }
    std::vector<std::uint8_t> stream;
    const std::size_t n_docs = b.row_ids.size();
    const float avgdl = static_cast<float>(b.total_tokens) / static_cast<float>(n_docs);
    std::vector<std::uint8_t> bytes;
    std::vector<std::uint8_t> entry;
    std::vector<Impact> impacts;
    std::vector<Impact> level1;
    std::vector<std::vector<std::uint8_t>> level1_entries;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> scratch;
    ArrowArray* postings = batch.a.children[0];
    ArrowArray* impact_list = batch.a.children[3];
    bool ok = true;
    for (std::size_t t = 0; ok && t < b.tokens.size(); ++t) {
        const auto& docs = b.docs[t];
        const auto& freqs = b.freqs[t];
        const std::size_t length = docs.size();
        const float idf_scale = idf(length, n_docs) * (kK1 + 1.0F);
        float max_score = std::numeric_limits<float>::lowest();
        level1.clear();
        level1_entries.clear();
        std::size_t blocks = 0;
        const std::size_t block = b.block_size;
        for (std::size_t at = 0; ok && at < length; at += block) {
            const std::size_t n = std::min(block, length - at);
            float best = std::numeric_limits<float>::lowest();
            impacts.clear();
            for (std::size_t i = at; i < at + n; ++i) {
                const std::uint32_t dl = b.num_tokens[docs[i]];
                const float norm = kK1 * (1.0F - kB + kB * static_cast<float>(dl) / avgdl);
                const auto f = static_cast<float>(freqs[i]);
                best = std::max(best, f / (f + norm));
                impacts.push_back({docs[i], freqs[i], dl});
            }
            const float score = best * idf_scale;
            max_score = std::max(max_score, score);
            bytes.clear();
            fts::encode_posting_block(docs.data() + at, freqs.data() + at, n, score, bytes,
                                      b.format_version == 1U ? fts::TailCodec::Fixed32 : fts::TailCodec::VarintDelta,
                                      block);
            ok = append_bytes(postings->children[0], bytes.data(), bytes.size());
            encode_impact_entry(impacts, scratch, entry);
            ok = ok && append_bytes(impact_list->children[0], entry.data(), entry.size());
            level1.insert(level1.end(), impacts.begin(), impacts.end());
            if (++blocks % kLevel1Blocks == 0U) {
                encode_impact_entry(level1, scratch, entry);
                level1_entries.push_back(entry);
                level1.clear();
            }
        }
        if (!level1.empty()) {
            encode_impact_entry(level1, scratch, entry);
            level1_entries.push_back(entry);
        }
        for (const auto& e : level1_entries) {
            ok = ok && append_bytes(impact_list->children[0], e.data(), e.size());
        }
        ok = ok && ArrowArrayFinishElement(postings) == NANOARROW_OK &&
             ArrowArrayAppendDouble(batch.a.children[1], max_score) == NANOARROW_OK &&
             ArrowArrayAppendUInt(batch.a.children[2], length) == NANOARROW_OK &&
             ArrowArrayFinishElement(impact_list) == NANOARROW_OK;
        if (ok && with_positions && !legacy) {
            // Every block's positions, one stream after another, and where each starts.
            stream.clear();
            ArrowArray* offsets = batch.a.children[5];
            std::size_t first = 0;
            for (std::size_t at = 0; ok && at < length; at += b.block_size) {
                const std::size_t n = std::min(b.block_size, length - at);
                ok = ArrowArrayAppendUInt(offsets->children[0], stream.size()) == NANOARROW_OK;
                encode_position_block(b.positions[t].data() + first, freqs.data() + at, n, stream);
                for (std::size_t i = at; i < at + n; ++i) {
                    first += freqs[i];
                }
            }
            ok = ok && append_bytes(batch.a.children[4], stream.data(), stream.size()) &&
                 ArrowArrayFinishElement(offsets) == NANOARROW_OK;
        }
        if (ok && legacy) {
            // One list per document of this posting, in posting order.
            ArrowArray* per_doc = batch.a.children[4];
            std::vector<std::vector<std::uint8_t>> elements;
            std::size_t first = 0;
            for (std::size_t k = 0; ok && k < length; ++k) {
                legacy_position_elements(b.positions[t].data() + first, freqs[k], elements);
                for (const auto& e : elements) {
                    ok = ok && append_bytes(per_doc->children[0]->children[0], e.data(), e.size());
                }
                ok = ok && ArrowArrayFinishElement(per_doc->children[0]) == NANOARROW_OK;
                first += freqs[k];
            }
            ok = ok && ArrowArrayFinishElement(per_doc) == NANOARROW_OK;
        }
    }
    if (!ok || !finish(batch.a, static_cast<std::int64_t>(b.tokens.size()), error)) {
        if (error.empty()) {
            error = "out of memory";
        }
        return false;
    }
    LanceFileExtras extras;
    extras.bitpack_integers = true;
    extras.schema_metadata["format_version"] = bytes_of(std::to_string(b.format_version));
    extras.schema_metadata["posting_block_size"] = bytes_of(std::to_string(b.block_size));
    if (b.format_version >= 2U) {  // format 1's invert.lance has no posting_tail_codec
        extras.schema_metadata["posting_tail_codec"] = bytes_of(posting_tail_codec(b.format_version));
    }
    if (with_positions && !legacy) {
        extras.schema_metadata["positions_layout"] = bytes_of("shared_stream_v2");
        extras.schema_metadata["positions_codec"] = bytes_of("packed_delta_v1");
    }
    return index_files::write_file(dir, "part_0_invert.lance", schema.s, batch.a, extras, files, error);
}

bool write_metadata(const std::filesystem::path& dir, const fts::AnalyzerParams& params,
                    std::vector<WrittenFile>& files, std::string& error) {
    // deleted_fragments: an empty Roaring bitmap (portable format, no runs).
    static const std::uint8_t kEmptyBitmap[] = {0x3A, 0x30, 0, 0, 0, 0, 0, 0};
    OwnedSchema schema;
    OwnedArray batch;
    if (!struct_schema(schema.s, 1) || !field(schema.s.children[0], "deleted_fragments", NANOARROW_TYPE_BINARY, false) ||
        !start(schema.s, batch.a) || !append_bytes(batch.a.children[0], kEmptyBitmap, sizeof(kEmptyBitmap)) ||
        !finish(batch.a, 1, error)) {
        if (error.empty()) {
            error = "out of memory";
        }
        return false;
    }
    LanceFileExtras extras;
    extras.bitpack_integers = true;
    extras.schema_metadata["partitions"] = bytes_of("[0]");
    extras.schema_metadata["token_set_format"] = bytes_of("fst");
    extras.schema_metadata["params"] = bytes_of(fts::params_json(params));
    const std::uint32_t format = fts::resolved_format_version(params);
    extras.schema_metadata["format_version"] = bytes_of(std::to_string(format));
    extras.schema_metadata["posting_tail_codec"] = bytes_of(posting_tail_codec(format));
    extras.schema_metadata["posting_block_size"] = bytes_of(std::to_string(params.block_size));
    if (params.with_position && format >= 2) {  // format 1 keeps its positions in the legacy _position
        extras.schema_metadata["positions_layout"] = bytes_of("shared_stream_v2");
        extras.schema_metadata["positions_codec"] = bytes_of("packed_delta_v1");
    }
    return index_files::write_file(dir, "metadata.lance", schema.s, batch.a, extras, files, error);
}

}  // namespace

namespace {

/// Lance's rules (format.rs, tokenizer.rs): the block sizes, the format versions, their pairs. Writes the
/// resolved format version into `params`.
bool check_format(fts::AnalyzerParams& params, std::string& error) {
    if (params.block_size != 128U && params.block_size != 256U) {
        error = "FTS inverted index block_size must be one of 128 or 256, got " + std::to_string(params.block_size);
        return false;
    }
    const std::uint32_t format = fts::resolved_format_version(params);
    if (format < 1U || format > 3U) {
        error = "unsupported FTS format version " + std::to_string(format) + ", expected 1, 2, or 3";
        return false;
    }
    if (format < 3U && params.block_size == 256U) {
        error = "FTS format_version=" + std::to_string(format) +
                " is incompatible with block_size=256; use format_version=3";
        return false;
    }
    params.format_version = format;
    return true;
}

/// One INVERTED index build: committed as a new version, or (a segment target with `out`) left as the
/// manifest entry for the caller. Pylance's stages, each reported to the progress callback: load_data
/// (the documents, an old segment's first), tokenize_docs (one progress event per fragment, the documents
/// counted so far), copy_partitions (the partition's files; this build writes one partition),
/// write_metadata. Each event carries the stage's total, and "complete" the last count. Without a
/// callback the work and its order are the same.
class InvertedBuild {
public:
    InvertedBuild(const std::filesystem::path& dataset_path, const std::string& column,
                  const InvertedIndexOptions& options, const index_build::SegmentTarget* target,
                  const index_build::InvertedSegmentInputs& inputs, std::string& error)
        : path_(dataset_path), column_(column), options_(options), target_(target), inputs_(inputs), error_(error),
          progress_(target != nullptr ? target->progress : (options.progress ? &options.progress : nullptr)),
          commit_(target == nullptr || target->out == nullptr) {}

    bool run(std::uint64_t& new_version) {
        error_.clear();
        params_ = options_.params;
        return check_format(params_, error_) && analyzer_.init(params_, error_) && load() && read_documents() &&
               tokenize() && write_files() && finish(new_version);
    }

private:
    void report(int event, const char* stage, std::uint64_t total, const char* unit, std::uint64_t completed) const {
        if (progress_ != nullptr) {
            (*progress_)(event, stage, total, unit, completed);
        }
    }

    /// The version to index, its row ids, the column, and the index's name (refused if taken, unless replaced).
    bool load() {
        if (target_ != nullptr && target_->manifest != nullptr) {
            manifest_ = *target_->manifest;
            version_ = target_->version;
        } else if (!load_read_version(path_, options_.read_version, manifest_, version_, error_)) {
            return false;
        }
        if (!AddressToRowId::build(manifest_, to_row_id_, error_)) {  // stable row ids go into the index
            return false;
        }
        std::vector<std::string> parts;
        field_ = index_location::find_field(manifest_, column_, parts);
        if (field_ == nullptr) {
            error_ = column_.find('[') != std::string::npos
                         ? "FTS field path '" + column_ + "' does not exist in the dataset schema"  // a list element path
                         : "column '" + column_ + "' not found";
            return false;
        }
        // A nested column: its documents are the text leaf below the struct fields (parts[1..]); the scan
        // reads the top-level column, as a scalar index's does.
        top_ = parts.front();
        below_.assign(parts.begin() + 1, parts.end());
        elements_ = options_.granularity == DocGranularity::ListElement;
        // Lance's default names: the row index is <column>_idx, the list-element one <column>_list_element_idx.
        name_ = options_.name.empty() ? column_ + (elements_ ? "_list_element_idx" : "_idx") : options_.name;
        existing_ = std::any_of(manifest_.indices.begin(), manifest_.indices.end(),
                                [&](const pb::IndexMetadata& i) { return i.name == name_; });
        if (commit_ && existing_ && !options_.replace) {
            error_ = "Index name '" + name_ + "' already exists, please specify a different name or use replace=True";
            return false;
        }
        return true;
    }

    /// The documents: an old segment's rows by address (deleted or not), then the scan of the fragments.
    bool read_documents() {
        request_.has_version = true;
        request_.version = version_;
        columns_ = {top_};
        request_.columns = &columns_;
        request_.with_row_address = true;
        request_.fragment_ids = target_ != nullptr ? target_->fragments : nullptr;
        old_rows_ = inputs_.rows != nullptr && !inputs_.rows->empty();
        scan_ = request_.fragment_ids == nullptr || !request_.fragment_ids->empty();
        report(0, "load_data", 0, "rows", 0);
        if (old_rows_ && !take_old_rows()) {
            return false;
        }
        if (scan_ && !lance_dataset_scan_core(path_, request_, scanned_.s, batches_.v, error_)) {
            return false;
        }
        report(2, "load_data", 0, "rows", 0);
        return true;
    }

    bool take_old_rows() {
        LanceScanRequest by_address = request_;
        by_address.fragment_ids = nullptr;
        std::vector<std::uint64_t> addresses = *inputs_.rows;
        if (to_row_id_.stable()) {  // the old segment's rows are ids
            RowIdToAddress resolver;
            if (!RowIdToAddress::build(path_, manifest_, resolver, error_)) {
                return false;
            }
            for (auto& row : addresses) {
                if (!resolver.find(row, row)) {
                    row = UINT64_MAX;
                }
            }
            addresses.erase(std::remove(addresses.begin(), addresses.end(), UINT64_MAX), addresses.end());
        }
        return lance_dataset_take_rows(path_, by_address, addresses, taken_.s, rows_.v, error_);
    }

    /// The column read is text (a string or a list of strings), and a list for list-element documents.
    bool is_text(const ArrowSchema& schema) {
        std::vector<std::size_t> path;
        const ArrowSchema* text = schema.n_children == 2 && fts::text_child_path(schema.children[0], below_, path)
                                      ? fts::text_schema_at(schema.children[0], path)
                                      : nullptr;
        if (fts::text_schema_kind(text) == fts::TextColumn::kNone) {
            error_ = "an INVERTED index needs a string column or a list of strings column; " + column_ + " is not one";
            return false;
        }
        if (elements_ && fts::text_schema_kind(text) != fts::TextColumn::kStringList) {
            error_ = "Invalid user input: FTS field path '" + column_ +
                     "' has no List layer and cannot use ListElement document granularity";
            return false;
        }
        return true;
    }

    /// Every document through the analyzer, one progress event per fragment (the documents counted so
    /// far), as pylance reports: not per batch, whose size depends on how the scan was cut.
    bool tokenize() {
        built_.elements = elements_;
        built_.with_positions = params_.with_position;
        built_.format_version = params_.format_version;
        built_.block_size = params_.block_size;
        std::uint64_t tokenized = 0;
        std::optional<std::uint64_t> current_fragment;
        const std::function<void(std::size_t, std::uint64_t)> counted = [&](std::size_t rows_done,
                                                                            std::uint64_t fragment) {
            if (current_fragment && *current_fragment != fragment) {
                report(1, "tokenize_docs", 0, "rows", tokenized);
            }
            current_fragment = fragment;
            tokenized += rows_done;
        };
        const auto* counted_ptr = progress_ != nullptr ? &counted : nullptr;
        report(0, "tokenize_docs", 0, "rows", 0);
        if (old_rows_ && (!is_text(taken_.s) ||
                          !add_documents(taken_.s, rows_.v, analyzer_, to_row_id_, built_, below_, error_, counted_ptr))) {
            return false;
        }
        if (scan_ && (!is_text(scanned_.s) || !add_documents(scanned_.s, batches_.v, analyzer_, to_row_id_, built_,
                                                             below_, error_, counted_ptr))) {
            return false;
        }
        if (current_fragment) {
            report(1, "tokenize_docs", 0, "rows", tokenized);
        }
        report(2, "tokenize_docs", 0, "rows", tokenized);
        return true;
    }

    /// The files: the partition's (copy_partitions), then the metadata (write_metadata).
    bool write_files() {
        uuid_ = target_ != nullptr && target_->uuid != nullptr ? *target_->uuid : new_uuid();
        dir_ = path_ / "_indices" / pb::uuid_string(uuid_);
        if (!index_location::create_index_dir(dir_, error_)) {
            return false;
        }
        report(0, "copy_partitions", 1, "partitions", 0);
        if (!(write_postings(dir_, built_, files_, error_) && write_tokens(dir_, built_, files_, error_) &&
              write_docs(dir_, built_, files_, error_))) {
            index_location::remove_index_dir(dir_);
            return false;
        }
        report(1, "copy_partitions", 1, "partitions", 1);
        report(2, "copy_partitions", 1, "partitions", 1);
        report(0, "write_metadata", 1, "files", 0);
        if (!write_metadata(dir_, params_, files_, error_)) {
            index_location::remove_index_dir(dir_);
            return false;
        }
        report(1, "write_metadata", 1, "files", 1);
        report(2, "write_metadata", 1, "files", 1);
        return true;
    }

    /// The manifest entry: the fragments it covers (the target's, or every fragment), its files, now.
    pb::IndexMetadata entry() const {
        std::vector<std::uint32_t> fragment_ids;
        if (target_ != nullptr && (target_->coverage != nullptr || target_->fragments != nullptr)) {
            for (const auto id : target_->coverage != nullptr ? *target_->coverage : *target_->fragments) {
                fragment_ids.push_back(static_cast<std::uint32_t>(id));
            }
        } else {
            for (const auto& frag : manifest_.fragments) {
                fragment_ids.push_back(static_cast<std::uint32_t>(frag.id));
            }
        }
        std::sort(fragment_ids.begin(), fragment_ids.end());
        std::vector<pb::IndexMetadata::File> index_files_list;
        for (const auto& file : files_) {
            index_files_list.push_back({file.name, file.size});
        }
        const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::system_clock::now().time_since_epoch())
                             .count();
        return pb::make_index_metadata(uuid_, {field_->id}, name_, version_, fragment_ids,
                                       "/lance.table.InvertedIndexDetails", params_.format_version,
                                       static_cast<std::uint64_t>(now), index_files_list,
                                       index_details(params_, options_.granularity));
    }

    /// The entry handed back, or committed in place of any index of the same name.
    bool finish(std::uint64_t& new_version) {
        auto made = entry();
        if (!commit_) {
            *target_->out = std::move(made);
            return true;
        }
        if (existing_) {
            std::erase_if(manifest_.indices, [&](const pb::IndexMetadata& i) { return i.name == name_; });
        }
        manifest_.indices.push_back(std::move(made));
        if (!commit_next_version(path_, std::move(manifest_), new_version, error_)) {
            index_location::remove_index_dir(dir_);
            return false;
        }
        return true;
    }

    const std::filesystem::path& path_;
    const std::string& column_;
    const InvertedIndexOptions& options_;
    const index_build::SegmentTarget* target_;
    const index_build::InvertedSegmentInputs& inputs_;
    std::string& error_;
    const index_build::Progress* progress_;
    const bool commit_;
    fts::AnalyzerParams params_;
    fts::Analyzer analyzer_;
    pb::Manifest manifest_;
    std::uint64_t version_ = 0;
    AddressToRowId to_row_id_;
    const pb::Field* field_ = nullptr;
    std::string top_;                 // the top-level column the scan reads
    std::vector<std::string> below_;  // the path to the text below it
    bool elements_ = false;           // one document per list element
    std::string name_;
    bool existing_ = false;  // an index of this name is there
    LanceScanRequest request_;
    std::vector<std::string> columns_;
    bool old_rows_ = false;
    bool scan_ = false;
    OwnedSchema taken_;
    arrow_owned::OwnedBatches rows_;
    OwnedSchema scanned_;
    arrow_owned::OwnedBatches batches_;
    Built built_;
    std::array<std::uint8_t, 16> uuid_{};
    std::filesystem::path dir_;
    std::vector<WrittenFile> files_;
};

bool create_inverted_index(const std::filesystem::path& dataset_path, const std::string& column,
                           const InvertedIndexOptions& options, const index_build::SegmentTarget* target,
                           const index_build::InvertedSegmentInputs& inputs, std::uint64_t& new_version,
                           std::string& error) {
    return InvertedBuild(dataset_path, column, options, target, inputs, error).run(new_version);
}

}  // namespace

bool dataset_create_inverted_index(const std::filesystem::path& dataset_path, const std::string& column,
                                   const InvertedIndexOptions& options, std::uint64_t& new_version,
                                   std::string& error) {
    return retry_from_read_version(
        options.read_version,
        [&](ReadVersion from) {
            InvertedIndexOptions o = options;
            o.read_version = from;
            return create_inverted_index(dataset_path, column, o, nullptr, {}, new_version, error);
        },
        error);
}

bool index_build::build_inverted_segment(const std::filesystem::path& dataset_path, const std::string& column,
                                         const InvertedIndexOptions& options, const SegmentTarget& target,
                                         const InvertedSegmentInputs& inputs, std::string& error) {
    std::uint64_t unused = 0;
    return create_inverted_index(dataset_path, column, options, &target, inputs, unused, error);
}

std::vector<std::uint8_t> index_build::inverted_details(const fts::AnalyzerParams& params, DocGranularity granularity) {
    return index_details(params, granularity);
}

}  // namespace nano_lance
