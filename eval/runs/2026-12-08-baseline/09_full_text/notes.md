Relied on: include/nanolance/fts_search.hpp, lance_table_reader.hpp, docs/FTS_INDEX.md, tests/api/test_lance_c_search.cpp, src/index/fts/fts_search.cpp (grep).
- README/AGENTS.md only show the C API / Python for FTS; no C++ example of dataset_create_inverted_index + dataset_full_text_search; had to find it via grep.
- No documented way to map FtsSearchResult.row_ids (row addresses) back to the id column; I scan with with_row_address and assume column order (id, _rowaddr) -- unverified.
- Unclear whether lance_dataset_scan returns uint64 _rowaddr readable via ArrowArrayViewGetIntUnsafe (assumed yes).
- Stop words/stemming: query word is analyzed (stemmed) by default; documented in FTS_INDEX.md.
