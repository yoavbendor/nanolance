Relied on: docs/SAFETY.md, include/nanolance/lance_table_reader.hpp (lance_table_read_dataset, trusted_input=false).
Unclear: whether lance_table_read_dataset decodes every column (it appears to; no doc says explicitly) and whether
it checks decoded rows vs manifest count; lance_table_count_rows is the metadata-only trap (documented, good).
Failure contract (schema/batches released on error) is documented clearly; exception behaviour is not, so I catch.
