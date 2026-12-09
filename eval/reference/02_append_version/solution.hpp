#pragma once
#include <string>

#include "nanolance/writer.hpp"

inline bool write_two_versions(const std::string& path, ArrowArray* first, ArrowSchema* first_schema,
                               ArrowArray* second, ArrowSchema* second_schema) {
    {
        nano_lance::Writer w;
        if (!w.open(path) || !w.write_batch(first, first_schema) || !w.commit()) return false;
    }
    nano_lance::Writer w;
    return w.open(path, {.append = true}) && w.write_batch(second, second_schema) && w.commit();
}
