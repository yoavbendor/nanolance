# Task 15: roll back to an earlier version

Implement, in a header `solution.hpp`:

```cpp
std::uint64_t roll_back(const std::string& path, std::uint64_t good_version);
```

Bad data was written to the Lance dataset at `path` after version `good_version`. Make the dataset's
latest state equal to `good_version` again **without deleting history**: every existing version must
stay readable, and the rollback itself becomes a new version. Return the number of that new version
(0 on error).
