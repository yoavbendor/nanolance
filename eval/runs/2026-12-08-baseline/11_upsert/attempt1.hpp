#pragma once

#include <nanoarrow/nanoarrow.h>

#include <cstdint>
#include <string>

#include "nanolance/dataset_ops.hpp"

inline bool upsert(const std::string& path, ArrowArray* batch, ArrowSchema* schema,
                   std::uint64_t& inserted, std::uint64_t& updated) {
    inserted = 0;
    updated = 0;
    ArrowArrayStream stream{};
    // Both calls move schema/batch into the stream, leaving the caller's structs released-empty.
    if (ArrowBasicArrayStreamInit(&stream, schema, 1) != NANOARROW_OK) return false;
    ArrowBasicArrayStreamSetArray(&stream, 0, batch);

    nano_lance::MergeInsertSpec spec;
    spec.on = {"id"};
    spec.when_matched = nano_lance::MergeInsertSpec::WhenMatched::UpdateAll;
    spec.when_not_matched_insert_all = true;
    spec.when_not_matched_by_source_delete = false;

    nano_lance::MergeInsertStats stats;
    std::uint64_t new_version = 0;
    std::string error;
    const bool ok = nano_lance::dataset_merge_insert(path, spec, stream, stats, new_version, error);
    if (stream.release) stream.release(&stream);
    if (!ok) return false;
    inserted = stats.inserted;
    updated = stats.updated;
    return true;
}
