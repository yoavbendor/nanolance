// SPDX-License-Identifier: Apache-2.0
#pragma once
/// The public C++ API of nanolance in one include. Namespace `nano_lance`; the CMake target is
/// `nanolance::nanolance`. docs/HEADERS.md lists each header and what is public; docs/USING.md and
/// docs/RECIPES.md show how to use them. tests/api/api_surface.cpp pins these names and signatures.

#include "nanolance/compat.hpp"              // the Lance release nanolance behaves as
#include "nanolance/dataset.hpp"             // versions, fragments, restore, metadata
#include "nanolance/dataset_ops.hpp"         // delete, update, merge insert, columns, compaction
#include "nanolance/dataset_refs.hpp"        // tags, branches, cleanup, clones
#include "nanolance/expr.hpp"                // the SQL dialect of filters and computed values
#include "nanolance/fts_search.hpp"          // full-text index and search
#include "nanolance/lance_table_reader.hpp"  // scan, take, take_rows, counts, schema
#include "nanolance/read_result.hpp"         // ReadResult: owns a read, columns by name
#include "nanolance/nano_lance_reader.h"     // the C read API, external payload fetch
#include "nanolance/nano_lance_writer.h"     // the C write API
#include "nanolance/object_store.hpp"        // s3:// connection settings
#include "nanolance/parallel.hpp"            // thread count
#include "nanolance/scalar_index.hpp"        // BTREE, BITMAP, ... indexes
#include "nanolance/typed_writer.hpp"        // a writer whose schema is a C++ type
#include "nanolance/vector_search.hpp"       // nearest neighbours, vector indexes
#include "nanolance/version.hpp"             // nanolance::library_version()
#include "nanolance/writer.hpp"              // nano_lance::Writer
