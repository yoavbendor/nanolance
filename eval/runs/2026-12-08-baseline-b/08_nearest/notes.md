Relied on: include/nanolance/lance_table_reader.hpp (lance_table_read_dataset), tests/api/test_fsl_struct_list_write.cpp (how to walk batches), vector_search.hpp (skimmed).
Chose brute force over dataset_nearest because it returns row addresses, not ids, and no obvious row-addr->column mapping doc.
Unclear: no simple documented "read column as int64 vector" helper; had to infer struct-batch child/offset conventions from a test.
Unverified: whether batches are struct arrays with children in schema order (assumed, looked up by name).
