# Task 02: create a dataset, then append to it

Implement, in a header `solution.hpp`:

```cpp
bool write_two_versions(const std::string& path, ArrowArray* first, ArrowSchema* first_schema,
                        ArrowArray* second, ArrowSchema* second_schema);
```

Create a **new** Lance dataset at `path` from the rows of `first`, then **append** the rows of
`second` to it as a separate commit, so the dataset has two versions: version 1 holds only the rows of
`first`, version 2 holds both. Both batches have the same schema (an `int64` column `id`). Return
`true` on success.

The caller owns the four Arrow structures and releases each one whose `release` callback is still set.
