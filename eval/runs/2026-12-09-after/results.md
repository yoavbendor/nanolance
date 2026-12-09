# After the docs work, 2026-12-09: branch `claude/nanom-docs-usability-049lu4` at ca29c05

Same protocol and prompts as the [baseline](../2026-12-08-baseline/results.md): one fresh agent per
task (the same mid-size model), the repository without `eval/` and `.git`, no compiling, one attempt.
The docs had changed since the baseline: the user guide, compiled recipes, gotchas, the header tiers
and the self-checking examples (phases 1, 2 and 4 of [USABILITY_PLAN.md](../../../docs/USABILITY_PLAN.md)).

## Score

| | baseline | after |
|---|---|---|
| attempt 1 compiles | 15 / 15 | 15 / 15 |
| attempt 1 passes | 15 / 15 | 15 / 15 |
| used the library's own API for the job | 13 / 15 | **15 / 15** |
| mean tool calls | 7.5 | **6.6** |
| mean tokens read | 84 k | **80 k** |
| mean seconds | 22 | **20** |

The two answers that missed the intended API at the baseline now use it:

- `08_nearest` calls `dataset_nearest` and maps the row addresses back with `lance_dataset_take_rows`,
  following the "Search results back to your rows" recipe. Both baseline runs had brute-forced it.
- `04_external_payloads` fetches the payload with `nano_lance_fetch_external_blob` instead of
  `std::ifstream`.

## Effort per task

| task | tool calls (before → after) | tokens read | seconds |
|---|---|---|---|
| 01_write_compressed | 8 → 4 | 80 k → 75 k | 18 → 14 |
| 02_append_version | 8 → 5 | 79 k → 74 k | 19 → 14 |
| 03_filtered_read | 8 → 5 | 85 k → 75 k | 26 → 17 |
| 04_external_payloads | 11 → 14 | 93 k → 91 k | 39 → 45 |
| 05_time_travel | 6 → 5 | 81 k → 73 k | 14 → 13 |
| 06_delete_rows | 6 → 5 | 72 k → 72 k | 14 → 14 |
| 07_index_lookup | 10 → 6 | 87 k → 84 k | 29 → 19 |
| 08_nearest | 7 → 4 | 83 k → 78 k | 25 → 19 |
| 09_full_text | 7 → 10 | 91 k → 88 k | 27 → 32 |
| 10_untrusted_read | 6 → 9 | 85 k → 84 k | 21 → 21 |
| 11_upsert | 7 → 8 | 82 k → 76 k | 22 → 22 |
| 12_compact | 7 → 5 | 79 k → 78 k | 19 → 15 |
| 13_vector_index | 8 → 8 | 95 k → 93 k | 30 → 27 |
| 14_computed_column | 8 → 6 | 88 k → 79 k | 15 → 17 |
| 15_restore_version | 6 → 5 | 70 k → 74 k | 15 → 14 |
| **mean** | **7.5 → 6.6** | **84 k → 80 k** | **22 → 20** |

The per-task numbers are one run each and move by a few calls from run to run (the two baseline runs
differed by up to 3 on the same task), so read the means and the API column, not single rows.

## Where the agents looked

At the baseline, every task but 03 was solved from headers and tests. This time 14 of 15 notes name
`docs/RECIPES.md` as the source, usually with one header; only `05_time_travel` went straight to
`dataset.hpp`. No agent opened `examples/tasks/`, so the examples, which overlap some tasks, did not
feed the answers.

## What the agents still missed (see each `notes.md`)

- **The recipes used `int64_column`, which only USING.md defined** (08, 09, 13 rewrote it).
  Fixed after this run: RECIPES.md now opens with the helper.
- **The external-payloads recipe showed only the fetch**, not writing the `uri` / `position` / `size`
  columns (04, the slowest task). Fixed after this run: the recipe links the whole task in
  `examples/tasks/external_payloads.cpp`.
- **No public helper reads one column of a result by name**; every agent writes the nanoarrow loop
  (07 for strings). Fixed after this run: `nano_lance::ReadResult` (`read_result.hpp`) owns a read's
  result and reads a column by name; the recipes and examples use it.
- Smaller: the upsert recipe is a fragment (11); the filter syntax for float literals and type
  promotion in SQL expressions are not documented (03, 14).
