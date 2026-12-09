# Task 14: add a computed column

Implement, in a header `solution.hpp`:

```cpp
bool add_total(const std::string& path);
```

The Lance dataset at `path` has a `double` column `price` and an `int64` column `qty`. Add a new column
`total` holding `price * qty` for every row, committed as a new version of the dataset (the existing
columns and rows stay as they are). Return `true` on success.
