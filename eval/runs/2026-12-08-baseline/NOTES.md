# What the agents' notes say was missing (baseline, 2026-12-08)

Counted by hand (roughly) over the 25 `notes.md` files of both runs. Each line is a change for Phase 1 of
`docs/USABILITY_PLAN.md`.

| gap | notes | fix |
|---|---|---|
| no C++ example for this operation in README / AGENTS.md / getting-started; found by grep in headers or tests | 13 | a compiled C++ recipe per task: write, append, scan with filter, delete, update, merge-insert, add column, compact, restore, time travel, scalar / vector / FTS index and search, external payloads |
| who owns the `ArrowArray` / `ArrowSchema` after `write_batch` (and after a failed call) | 5 | one sentence in `writer.hpp` and the user guide: the caller keeps both and releases them |
| search results are row addresses; how to get the `id` column back | 4 | a recipe: `lance_dataset_take_rows` with the sorted addresses, or a scan with `with_row_address`; say so in `NearestResult` / `FtsSearchResult` |
| what a scan returns: struct batches, children in projection order, who releases | 4 | a "reading results" recipe and a line in `lance_table_reader.hpp` |
| the namespace is `nano_lance`, the library and headers `nanolance` | 2 | say it in the first C++ example |
| each commit is one version, numbered from 1 | 2 | the user guide's data-model section |
| the SQL filter dialect | 2 | link `expr.hpp` from the scan recipe; list the operators |
| external payloads: `uri` must be `file://` + an absolute path; which reader entry checks it | 2 | the external-payload recipe |
| the entry point for untrusted input (SAFETY.md lists defenses, not the call) | 1 | SAFETY.md: "to read a file you did not write, call ..." |
| IVF_PQ: `num_sub_vectors` must divide the dimension; partitions default to 1 for small data | 1 | `VectorIndexOptions` comments and the recipe |
| whether `dataset_delete` with no match is an error | 1 | `dataset_ops.hpp` comment |
