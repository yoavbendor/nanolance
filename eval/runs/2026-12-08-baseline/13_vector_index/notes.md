Relied on: docs/VECTOR_INDEX.md, include/nanolance/vector_search.hpp (VectorIndexOptions, NearestQuery, dataset_nearest), include/nanolance/lance_table_reader.hpp (LanceScanRequest), tests/api/test_lance_c_search.cpp (usage + ids_of pattern).
No quick-start for vector search in README/docs; had to find the C++ API by grep in tests.
dataset_nearest returns row addresses, not ids; no documented helper to project columns, so I scan id+_rowaddr and map.
Unclear: whether IVF_PQ num_sub_vectors has a default (header says required); default partitions would be 1 for 4000 rows.
Unclear: whether scan child order is data columns then _rowaddr (inferred from header comment).
