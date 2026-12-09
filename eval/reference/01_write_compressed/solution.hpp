#pragma once
#include <string>

#include "nanolance/writer.hpp"

inline bool write_dataset(const std::string& path, ArrowArray* batch, ArrowSchema* schema) {
    nano_lance::Writer writer;
    return writer.open(path, {.compression = true}) && writer.write_batch(batch, schema) && writer.commit();
}
