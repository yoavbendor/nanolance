# Task 12: compact a fragmented dataset

Implement, in a header `solution.hpp`:

```cpp
bool compact(const std::string& path);
```

The Lance dataset at `path` was written by many small appends and then had rows deleted, so it is
spread over many small data fragments, some with deleted rows. Rewrite it so that the latest version
holds the same rows in **a single fragment** with **no deleted rows left in its files**. Older
versions must stay readable. Return `true` on success.
