# AI first-try benchmark

Many people who evaluate nanolance will ask an AI assistant to write the code for their use case and
judge the library by what comes out. This directory measures that experience: fifteen small, realistic
tasks, each with a self-checking test, and a script that scores solutions. It is the same method as
nanom's `eval/` (yoavbendor/nanom).

| task | what it exercises |
|---|---|
| `01_write_compressed` | create a dataset with the C++ `Writer`; find the compression option |
| `02_append_version` | create, then append as a second version |
| `03_filtered_read` | a scan with a projection and an SQL filter; Arrow results |
| `04_external_payloads` | the headline feature: rows that reference bytes in another file, fetched back |
| `05_time_travel` | read an older version |
| `06_delete_rows` | delete by predicate, committed as a new version |
| `07_index_lookup` | build a BTREE scalar index, then a filtered lookup |
| `08_nearest` | exact nearest-neighbour search; row addresses back to ids |
| `09_full_text` | build an INVERTED index, search it, addresses back to ids |
| `10_untrusted_read` | read damaged files safely: decode everything, report errors |
| `11_upsert` | merge-insert a change set by key; report inserted and updated counts |
| `12_compact` | compact many small fragments and materialize deletions; history stays readable |
| `13_vector_index` | build an IVF_PQ index, then approximate search through it with good recall |
| `14_computed_column` | add a column computed by an SQL expression, as a new version |
| `15_restore_version` | roll back to an older version as a new version, keeping history |

Each checker (`tasks/NN_*/check.cpp`) includes `solution.hpp`, builds its input with nanoarrow,
verifies the result with nanolance's own reader ([check.hpp](check.hpp)), and checks error cases.
Plausible wrong answers fail: trusting the metadata row count in task 10, ignoring the version in
task 05, skipping the index in task 07. `reference/` holds one solution per task, written from the
headers and docs. `python3 eval/run.py` with no arguments checks them.

## Results

| run | docs | attempt 1 compiles | attempt 1 passes | intended API | mean tool calls | notes |
|---|---|---|---|---|---|---|
| [2026-12-08-baseline](runs/2026-12-08-baseline/results.md) | `main` at 670af4f | 15 / 15 | 15 / 15 | 13 / 15 | 7.5 | solved from headers and tests, not docs; [gaps](runs/2026-12-08-baseline/NOTES.md) |
| [2026-12-09-after](runs/2026-12-09-after/results.md) | branch at ca29c05 (phases 1, 2, 4) | 15 / 15 | 15 / 15 | **15 / 15** | **6.6** | 14 of 15 solved from `docs/RECIPES.md`; 08 no longer brute-forces, 04 no longer uses `ifstream` |

The pass rate starts at the ceiling, so a docs change is judged by the other two columns: whether
the answer uses the library's own call for the job (not a brute-force loop or a raw file read), and
how many tool calls the agent needed to get there.

## Running a model

1. Give a fresh assistant a copy of the repository **without** `eval/` and `.git`, and one task's
   `prompt.md`. It may read any file. It may not compile or run anything for attempt 1.
2. Ask it, besides the answer, for `notes.md`: the files it relied on and what was missing.
   Record the agent's tool-call count, tokens and time from the harness.
3. Save its answer as `runs/<date>-<name>/<task>/attempt1.hpp`.
4. If attempt 1 fails, give it the compiler errors or the checker's `FAIL` lines and save the next
   answer as `attempt2.hpp`. Stop after 3 attempts.
5. Score it:

```sh
python3 eval/run.py --solutions eval/runs/<run> --markdown       # table for the README
python3 eval/run.py --solutions eval/runs/<run> --json out.json  # full results incl. first errors
```

The score per task: did attempt 1 compile, did attempt 1 pass, and which attempt first passed. Also
recorded: whether the solution used nanolance at all (`uses_nanolance`) and the warning count.

`run.py` builds nanolance once into `--work` (default `$TMPDIR/nanolance_eval`; a few minutes), then
compiles each attempt as its own target, linked with `nanolance::nanolance`. `--deps <dir>` reuses
already fetched dependencies (a `FETCHCONTENT_BASE_DIR` such as `.deps-Ninja`).

## What to do with the results

The first error a model hits is the most useful data. Each one is one of these:

- a missing or wrong line in the docs (README, AGENTS.md, a guide, a header comment);
- a missing recipe;
- an API that should accept what the model wrote.

Fix the cause, then rerun the same prompts.
