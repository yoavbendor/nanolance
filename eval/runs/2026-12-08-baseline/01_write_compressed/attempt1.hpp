#pragma once
#include <string>
#include <nanoarrow/nanoarrow.h>
#include "nanolance/writer.hpp"

inline bool write_dataset(const std::string& path, ArrowArray* batch, ArrowSchema* schema) {
    if (batch == nullptr || schema == nullptr) return false;
    try {
        nano_lance::Writer writer;
        nano_lance::WriteOptions options;
        options.compression = true;
        options.compression_level = 3;
        if (!writer.open(path, options)) return false;
        if (!writer.write_batch(batch, schema)) return false;
        if (!writer.commit(false)) return false;
        return writer.close();
    } catch (...) {
        return false;
    }
}
