Relied on: docs/RECIPES.md (Upsert by key), include/nanolance/dataset_ops.hpp.
Recipe was a fragment (uses `schema`, `batch` as values, `return;`), so I adapted to pointers and bool returns.
Not stated: whether ArrowBasicArrayStreamSetArray moves (zeroes batch->release) - assumed yes per recipe comment.
