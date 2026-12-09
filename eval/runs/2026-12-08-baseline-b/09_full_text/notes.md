Relied on: include/nanolance/fts_search.hpp (build + search API), lance_table_reader.hpp (scan with with_row_address), docs/FTS_INDEX.md.
- No README/docs example of dataset_create_inverted_index / dataset_full_text_search from C++; found only via headers and tests/api/test_lance_c_search.cpp.
- Unclear: result row_ids are row addresses (frag<<32|offset), not the user's id column; had to join via a scan with with_row_address. Column order of scan output (data cols then _rowaddr) inferred from comments.
- Default analyzer stems and drops stop words; query is analyzed too (docs say so), so stop-word queries return nothing.
