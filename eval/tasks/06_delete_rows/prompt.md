# Task 06: delete rows

Implement, in a header `solution.hpp`:

```cpp
std::uint64_t delete_even_ids(const std::string& path);
```

The Lance dataset at `path` has an `int64` column `id`. Delete every row whose `id` is even, committed
as a new version of the dataset, and return how many rows were deleted (0 on error).
