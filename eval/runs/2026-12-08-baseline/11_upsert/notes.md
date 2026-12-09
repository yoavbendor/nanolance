Relied on: include/nanolance/dataset_ops.hpp (MergeInsertSpec, dataset_merge_insert), tests/dataset/test_dataset_ops.cpp (stream setup via ArrowBasicArrayStreamInit/SetArray).
Docs gap: AGENTS.md/README do not mention merge insert in the C++ API at all; found only by grepping. No example of an upsert.
Unclear: whether the stream init moves (not copies) schema/batch; inferred from the test's "stream consumed" check.
