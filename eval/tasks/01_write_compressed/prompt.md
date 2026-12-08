# Task 01: write a compressed dataset

Implement, in a header `solution.hpp`:

```cpp
bool write_dataset(const std::string& path, ArrowArray* batch, ArrowSchema* schema);
```

Create a **new** Lance dataset at `path` holding the rows of `batch` (one Arrow struct array; `schema`
describes it: an `int64` column `id` and a `utf8` column `text`). Turn compression on, so that the
very repetitive `text` column takes little space on disk. Return `true` on success, `false` on any
error.

The caller owns `batch` and `schema`: after your function returns, it releases each of them if its
`release` callback is still set.
