# Task 05: read an older version

Implement, in a header `solution.hpp`:

```cpp
std::uint64_t rows_at_version(const std::string& path, std::uint64_t version);
```

Return how many rows the Lance dataset at `path` had at version `version` (deleted rows do not count).
The dataset has several versions: rows were appended and deleted over time. Return 0 on error.
