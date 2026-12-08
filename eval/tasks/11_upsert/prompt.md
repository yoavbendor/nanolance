# Task 11: upsert by key

Implement, in a header `solution.hpp`:

```cpp
bool upsert(const std::string& path, ArrowArray* batch, ArrowSchema* schema,
            std::uint64_t& inserted, std::uint64_t& updated);
```

The Lance dataset at `path` has an `int64` key column `id` (unique) and a `utf8` column `value`.
`batch` (described by `schema`, same two columns) holds new data. In **one** commit: every row of
`batch` whose `id` already exists replaces that row; every row whose `id` is new is added. Rows of the
dataset that `batch` does not mention stay as they are. Set `inserted` and `updated` to the number of
rows added and replaced. Return `true` on success.

The caller owns `batch` and `schema` and releases each one whose `release` callback is still set when
your function returns.
