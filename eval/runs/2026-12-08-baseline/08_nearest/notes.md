Relied on: include/nanolance/lance_table_reader.hpp (lance_table_read_dataset_projected), vector_search.hpp (dataset_nearest, read only).
Chose a brute-force exact scan via the projected reader, since dataset_nearest returns row addresses, not ids, and no doc shows mapping them to column values.
Unclear: no docs example for reading a table into C++ (only a prose mention); ownership/offset handling of struct batches had to be inferred (I add view.offset to child rows).
Not verified: whether child views from nanoarrow already account for the parent struct's offset (assumed they do not).
