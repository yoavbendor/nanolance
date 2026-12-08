#pragma once
#include <string>
#include <nanoarrow/nanoarrow.h>
#include "nanolance/writer.hpp"

inline bool write_two_versions(const std::string& path, ArrowArray* first, ArrowSchema* first_schema,
                               ArrowArray* second, ArrowSchema* second_schema) {
    {
        nano_lance::Writer w;
        if (!w.open(path, {})) return false;
        if (!w.write_batch(first, first_schema)) return false;
        if (!w.commit(false)) return false;
        if (!w.close()) return false;
    }
    {
        nano_lance::Writer w;
        nano_lance::WriteOptions o;
        o.append = true;
        if (!w.open(path, o)) return false;
        if (!w.write_batch(second, second_schema)) return false;
        if (!w.commit(true)) return false;
        if (!w.close()) return false;
    }
    return true;
}
