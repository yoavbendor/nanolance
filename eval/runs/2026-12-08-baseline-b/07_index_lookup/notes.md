Relied on: include/nanolance/scalar_index.hpp, lance_table_reader.hpp (LanceScanRequest, lance_dataset_scan), examples/layers/index.cpp, tests/scan/test_lance_table_reader.cpp (release/column helpers).
Missing: no doc/example shows the "lookup by key" read path or how to read a utf8 column from the returned batches (had to infer offsets/data buffers from Arrow C layout).
Unclear: whether the columns list must include the filter column (header says filter columns are decoded anyway); whether the filtered scan really uses the index (README says so only vaguely).
README quick start only shows the pylance-style API; the C++ index API is only discoverable via examples/layers.
