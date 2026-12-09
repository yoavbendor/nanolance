Relied on: docs/RECIPES.md (External payloads, Write a dataset), docs/USING.md (data model: uri/position/size columns), docs/GOTCHAS.md, tests/recipes.cpp (make_people, int64_column), headers writer.hpp, lance_table_reader.hpp, nano_lance_reader.h.
Missing: the external recipe shows only the fetch, not writing the uri/position/size columns (had to adapt make_people); no doc line on a ready-made take-one-row helper or on how to read string/uint64 columns from take output.
Unclear: whether the uri must be "file://"+abs path (GOTCHAS says so; the header comment only says file://); size 0 means "to end" for blob v2 but my code returns empty for it.
Unclear: whether lance_dataset_take indices are row positions (assumed yes) and whether an empty span list can be written.
