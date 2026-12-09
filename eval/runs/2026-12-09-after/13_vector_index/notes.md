Relied on: docs/RECIPES.md (nearest, vector_index, ids_from_addresses), docs/GOTCHAS.md, include/nanolance/vector_search.hpp, lance_table_reader.hpp, tests/recipes.cpp (int64_column helper).
Docs were clear. Minor: the helper int64_column/ids_at in RECIPES is not in a public header, so I re-implemented it.
Unclear: whether take_rows returns rows in sorted-address order when `columns` is set (docs say yes); no id-returning option on dataset_nearest.
