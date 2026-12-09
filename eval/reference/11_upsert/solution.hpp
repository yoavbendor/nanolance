#pragma once
#include <nanoarrow/nanoarrow.h>

#include <cstdint>
#include <string>

#include "nanolance/dataset_ops.hpp"

inline bool upsert(const std::string& path, ArrowArray* batch, ArrowSchema* schema, std::uint64_t& inserted,
                   std::uint64_t& updated) {
    // dataset_merge_insert reads an ArrowArrayStream and releases it; the stream takes over the batch
    // (moved, so the caller's copy is released already) and a copy of the schema.
    ArrowSchema stream_schema;
    if (ArrowSchemaDeepCopy(schema, &stream_schema) != NANOARROW_OK) return false;
    ArrowArrayStream stream;
    if (ArrowBasicArrayStreamInit(&stream, &stream_schema, 1) != NANOARROW_OK) {
        stream_schema.release(&stream_schema);
        return false;
    }
    ArrowBasicArrayStreamSetArray(&stream, 0, batch);
    nano_lance::MergeInsertSpec spec;
    spec.on = {"id"};
    spec.when_matched = nano_lance::MergeInsertSpec::WhenMatched::UpdateAll;
    spec.when_not_matched_insert_all = true;
    nano_lance::MergeInsertStats stats;
    std::uint64_t version = 0;
    std::string error;
    if (!nano_lance::dataset_merge_insert(path, spec, stream, stats, version, error)) return false;
    inserted = stats.inserted;
    updated = stats.updated;
    return true;
}
