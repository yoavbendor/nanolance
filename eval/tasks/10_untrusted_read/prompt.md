# Task 10: read a dataset that may be damaged

Implement, in a header `solution.hpp`:

```cpp
bool count_rows_safely(const std::string& path, std::uint64_t& rows, std::string& error);
```

The Lance dataset at `path` came from an untrusted source: its files may be truncated or overwritten
with garbage by an attacker. Read **every row of every column** (decode the data, do not just trust the
row count recorded in the metadata) and set `rows` to the number of rows read. Return `true` when the
whole dataset was read; on any damage return `false` with a description in `error`. Damaged input must
never crash the program or read out of bounds.
