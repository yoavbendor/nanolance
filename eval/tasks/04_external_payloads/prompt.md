# Task 04: rows that point at payloads stored elsewhere

Implement, in a header `solution.hpp`:

```cpp
bool write_payload_refs(const std::string& path, const std::string& payload_file,
                        const std::vector<std::pair<std::uint64_t, std::uint64_t>>& spans);
std::vector<std::uint8_t> fetch_payload(const std::string& path, std::size_t row);
```

`payload_file` is an absolute path to a large local file. Each span is `{offset, size}`: a payload is
the `size` bytes of `payload_file` starting at `offset`.

- `write_payload_refs` creates a **new** Lance dataset at `path` with one row per span, in order.
  The payload bytes must **not** be copied into the dataset: each row only refers to where its
  payload lives. Keep the dataset small. Return `true` on success.
- `fetch_payload` returns the payload bytes of row `row` (0-based) of the dataset at `path`, reading
  them from where the row says they are. Return an empty vector on error.
