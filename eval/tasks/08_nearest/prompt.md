# Task 08: nearest neighbours

Implement, in a header `solution.hpp`:

```cpp
std::vector<std::int64_t> nearest_ids(const std::string& path, const std::vector<float>& query, std::size_t k);
```

The Lance dataset at `path` has an `int64` column `id` and a column `emb` of 4-dimensional float32
vectors (a fixed-size list of 4 floats). Return the `id`s of the `k` rows whose `emb` is closest to
`query` by Euclidean (L2) distance, nearest first. The result must be exact. Return an empty vector on
error.
