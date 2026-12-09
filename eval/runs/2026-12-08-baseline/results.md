# Baseline, 2026-12-08: the docs on `main` at 670af4f

One fresh agent per task (a mid-size model), the repository without `eval/` and `.git`, no
compiling, one attempt. Run A did all 15 tasks; run B (`../2026-12-08-baseline-b/`) repeated
01–10 to measure the effort the agents spent.

## Score

| | run A (15 tasks) | run B (tasks 01–10) |
|---|---|---|
| attempt 1 compiles | 15 / 15 | 10 / 10 |
| attempt 1 passes | 15 / 15 | 10 / 10 |
| used the library's own API for the job | 13 / 15 | 9 / 10 |

The pass rate is at its ceiling: an agent that may read the whole tree finds a working call by
grep. So the score that can move is the cost of getting there, and whether the answer is the
intended one. The two answers that missed the intended API:

- `08_nearest` (both runs): a brute-force distance loop over a full scan instead of
  `dataset_nearest`. Both notes give the same reason: it returns row addresses, and nothing shows
  how to turn those back into the `id` column.
- `04_external_payloads` (run A): reads the payload with `std::ifstream` instead of
  `nano_lance_fetch_external_blob`, so it skips the reader's path and size checks.

## Effort (run B for 01–10, run A for 11–15)

| task | tool calls | tokens read | seconds |
|---|---|---|---|
| 01_write_compressed | 8 | 80 k | 18 |
| 02_append_version | 8 | 79 k | 19 |
| 03_filtered_read | 8 | 85 k | 26 |
| 04_external_payloads | 11 | 93 k | 39 |
| 05_time_travel | 6 | 81 k | 14 |
| 06_delete_rows | 6 | 72 k | 14 |
| 07_index_lookup | 10 | 87 k | 29 |
| 08_nearest | 7 | 83 k | 25 |
| 09_full_text | 7 | 91 k | 27 |
| 10_untrusted_read | 6 | 85 k | 21 |
| 11_upsert | 7 | 82 k | 22 |
| 12_compact | 7 | 79 k | 19 |
| 13_vector_index | 8 | 95 k | 30 |
| 14_computed_column | 8 | 88 k | 15 |
| 15_restore_version | 6 | 70 k | 15 |
| **mean** | **7.5** | **84 k** | **22** |

## Where the agents looked

Every task but 03 was solved from headers and tests, not from the docs. The README and AGENTS.md
were read first and then left: they show the C API and Python, and only one C++ read example.
See [NOTES.md](NOTES.md) for what was missing.
