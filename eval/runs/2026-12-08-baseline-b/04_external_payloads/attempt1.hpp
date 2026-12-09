#pragma once
#include "nanolance/lance_table_reader.hpp"
#include "nanolance/nano_lance_reader.h"
#include "nanolance/writer.hpp"

#include <nanoarrow/nanoarrow.h>

#include <cstdint>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

inline bool write_payload_refs(const std::string& path, const std::string& payload_file,
                               const std::vector<std::pair<std::uint64_t, std::uint64_t>>& spans) {
    const std::string uri = "file://" + payload_file;
    ArrowSchema schema{};
    ArrowArray array{};
    ArrowSchemaInit(&schema);
    bool ok = ArrowSchemaSetTypeStruct(&schema, 3) == NANOARROW_OK;
    ok = ok && ArrowSchemaSetType(schema.children[0], NANOARROW_TYPE_STRING) == NANOARROW_OK &&
         ArrowSchemaSetName(schema.children[0], "uri") == NANOARROW_OK;
    ok = ok && ArrowSchemaSetType(schema.children[1], NANOARROW_TYPE_UINT64) == NANOARROW_OK &&
         ArrowSchemaSetName(schema.children[1], "position") == NANOARROW_OK;
    ok = ok && ArrowSchemaSetType(schema.children[2], NANOARROW_TYPE_UINT64) == NANOARROW_OK &&
         ArrowSchemaSetName(schema.children[2], "size") == NANOARROW_OK;
    bool array_inited = false;
    if (ok) {
        ok = ArrowArrayInitFromSchema(&array, &schema, nullptr) == NANOARROW_OK;
        array_inited = ok;
    }
    ok = ok && ArrowArrayStartAppending(&array) == NANOARROW_OK;
    const ArrowStringView sv{uri.c_str(), static_cast<std::int64_t>(uri.size())};
    for (std::size_t i = 0; ok && i < spans.size(); ++i) {
        ok = ArrowArrayAppendString(array.children[0], sv) == NANOARROW_OK &&
             ArrowArrayAppendUInt(array.children[1], spans[i].first) == NANOARROW_OK &&
             ArrowArrayAppendUInt(array.children[2], spans[i].second) == NANOARROW_OK &&
             ArrowArrayFinishElement(&array) == NANOARROW_OK;
    }
    ok = ok && ArrowArrayFinishBuildingDefault(&array, nullptr) == NANOARROW_OK;
    if (ok) {
        nano_lance::Writer writer;
        ArrowSchema copy{};
        ok = ArrowSchemaDeepCopy(&schema, &copy) == NANOARROW_OK;
        if (ok) {
            ok = writer.open(path, {.compression = true}) && writer.write_batch(&array, &copy) &&
                 writer.commit(false) && writer.close();
            if (copy.release) ArrowSchemaRelease(&copy);
        }
    }
    if (array_inited && array.release) ArrowArrayRelease(&array);
    if (schema.release) ArrowSchemaRelease(&schema);
    return ok;
}

inline std::vector<std::uint8_t> fetch_payload(const std::string& path, std::size_t row) {
    ArrowSchema schema{};
    std::vector<ArrowArray> batches;
    std::string error;
    const std::vector<std::string> cols{"uri", "position", "size"};
    if (!nano_lance::lance_table_take(path, &cols, {static_cast<std::uint64_t>(row)}, schema, batches, error)) {
        return {};
    }
    std::vector<std::uint8_t> out;
    std::string uri;
    std::uint64_t position = 0, size = 0;
    bool found = false;
    int iu = -1, ip = -1, is = -1;
    for (std::int64_t c = 0; c < schema.n_children; ++c) {
        const std::string n = schema.children[c]->name ? schema.children[c]->name : "";
        if (n == "uri") iu = static_cast<int>(c);
        else if (n == "position") ip = static_cast<int>(c);
        else if (n == "size") is = static_cast<int>(c);
    }
    if (iu >= 0 && ip >= 0 && is >= 0) {
        for (ArrowArray& b : batches) {
            if (found || b.length < 1) continue;
            const ArrowArray& cu = *b.children[iu];
            const ArrowArray& cp = *b.children[ip];
            const ArrowArray& cs = *b.children[is];
            const auto* offs = static_cast<const std::int32_t*>(cu.buffers[1]) + cu.offset;
            const char* data = static_cast<const char*>(cu.buffers[2]);
            uri.assign(data + offs[0], static_cast<std::size_t>(offs[1] - offs[0]));
            position = (static_cast<const std::uint64_t*>(cp.buffers[1]) + cp.offset)[0];
            size = (static_cast<const std::uint64_t*>(cs.buffers[1]) + cs.offset)[0];
            found = true;
        }
    }
    for (ArrowArray& b : batches) {
        if (b.release) b.release(&b);
    }
    if (schema.release) schema.release(&schema);
    if (!found) return {};
    out.resize(static_cast<std::size_t>(size));
    if (size == 0) return out;
    std::size_t got = 0;
    char err[512]{};
    if (nano_lance_fetch_external_blob(uri.c_str(), position, size, out.data(), out.size(), &got, err,
                                       sizeof err) != NANO_LANCE_READER_OK ||
        got != out.size()) {
        return {};
    }
    return out;
}
