# Task 03: read with a filter

Implement, in a header `solution.hpp`:

```cpp
std::vector<std::int64_t> ids_with_score_above(const std::string& path, double threshold);
```

The Lance dataset at `path` has an `int64` column `id` and a `double` column `score` (and other
columns). Return the `id` of every row whose `score` is greater than `threshold`, in the order the rows
are stored. Let nanolance apply the filter while reading. Return an empty vector on error.
