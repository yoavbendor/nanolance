Relied on: include/nanolance/dataset_ops.hpp (CompactionOptions, dataset_compact_files), src/dataset/dataset_ops.cpp planner (threshold semantics), tests/dataset/test_dataset_ops.cpp.
Docs (README/AGENTS.md/getting-started) have no compaction how-to; found only via grep. Namespace is nano_lance, not nanolance.
Threshold 0.0 chosen so a lone fragment with any deletions is still rewritten; not documented outside the source.
