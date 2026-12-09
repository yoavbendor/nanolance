# Task 13: build a vector index and search through it

Implement, in a header `solution.hpp`:

```cpp
bool build_vector_index(const std::string& path);
std::vector<std::int64_t> ann_ids(const std::string& path, const std::vector<float>& query, std::size_t k);
```

The Lance dataset at `path` has an `int64` column `id` and a column `emb` of 32-dimensional float32
vectors (a fixed-size list of 32 floats), 4000 rows.

- `build_vector_index` builds an **IVF_PQ** vector index on `emb` for Euclidean (L2) distance and
  commits it to the dataset. Return `true` on success.
- `ann_ids` returns the `id`s of `k` rows near `query`, nearest first, found **through that index**.
  The answer may be approximate, but it must be good: on average at least 7 of the true 10 nearest
  rows. Return an empty vector on error.
