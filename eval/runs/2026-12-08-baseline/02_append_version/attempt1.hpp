#pragma once

#include <nanoarrow/nanoarrow.h>

#include <string>

#include "nanolance/writer.hpp"

inline bool write_two_versions(const std::string& path, ArrowArray* first, ArrowSchema* first_schema,
                               ArrowArray* second, ArrowSchema* second_schema) {
    {
        nano_lance::Writer w;
        if (!w.open(path, {}) || !w.write_batch(first, first_schema) || !w.commit(false)) {
            return false;
        }
        if (!w.close()) {
            return false;
        }
    }
    nano_lance::Writer w2;
    nano_lance::WriteOptions opts;
    opts.append = true;
    if (!w2.open(path, opts) || !w2.write_batch(second, second_schema) || !w2.commit(true)) {
        return false;
    }
    return w2.close();
}
