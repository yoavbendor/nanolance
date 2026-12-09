# Task 09: full-text search

Implement, in a header `solution.hpp`:

```cpp
std::vector<std::int64_t> ids_matching(const std::string& path, const std::string& word);
```

The Lance dataset at `path` has an `int64` column `id` and a `utf8` column `text` (English sentences).

1. Build a full-text (INVERTED) index on `text`, committed to the dataset.
2. Search it for `word` (one lower-case word) and return the `id` of every matching row, sorted
   ascending.

Return an empty vector on error.
