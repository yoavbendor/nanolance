Relied on: include/nanolance/scalar_index.hpp, lance_table_reader.hpp, examples/layers/index.cpp, tests/scan/test_lance_table_reader.cpp, README (C++ section).
- No doc says how to read result batches (children layout, utf8 buffers); inferred from the test helper `column()`.
- Unclear whether lance_dataset_scan returns a struct-per-batch with children[i] by projected order; assumed so.
- README never shows the "create index then query" C++ flow; had to combine two headers.
- Unsure if dataset_create_scalar_index fails when an index named id_idx already exists (replace=true default, assumed fine).
