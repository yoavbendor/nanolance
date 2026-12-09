#pragma once
#include <nanoarrow/nanoarrow.h>

#include <string>

#include "nanolance/writer.hpp"

inline bool write_two_versions(const std::string& path, ArrowArray* first, ArrowSchema* first_schema,
                               ArrowArray* second, ArrowSchema* second_schema) {
    bool ok = false;
    {
        nano_lance::Writer w;
        ok = w.open(path, {}) && w.write_batch(first, first_schema) && w.commit();
    }
    if (ok) {
        nano_lance::Writer w;
        ok = w.open(path, {.append = true}) && w.write_batch(second, second_schema) && w.commit();
    }
    return ok;
}
