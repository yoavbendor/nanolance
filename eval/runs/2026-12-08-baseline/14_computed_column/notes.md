Relied on: include/nanolance/dataset_ops.hpp (dataset_add_columns_sql), tests/dataset/test_dataset_ops.cpp.
AGENTS.md/README don't mention dataset_ops at all; found it only by grepping "add_columns".
Unclear: whether SQL `price * qty` (double*int64) yields double; assumed yes (not verified in expr docs).
