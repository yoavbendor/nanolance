# Task 07: index a column, then look a row up through the index

Implement, in a header `solution.hpp`:

```cpp
bool index_and_lookup(const std::string& path, std::int64_t key, std::string& name_out);
```

The Lance dataset at `path` has an `int64` column `id` (unique values) and a `utf8` column `name`.

1. Create a **BTREE** scalar index on `id`, committed to the dataset, so that lookups by `id` are
   answered from the index.
2. Find the row whose `id` equals `key` and put its `name` in `name_out`.

Return `true` when the row was found, `false` when there is no such row or on error.
