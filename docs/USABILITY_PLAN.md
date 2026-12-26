# Plan: make nanolance easier for people and AI agents to use, read and extend

Status: **proposed, not started.** Written 2026-12-08, after the same program in nanom
(yoavbendor/nanom PR #41). This plan uses what worked there. Every phase keeps all functions and
speed: byte-identical output files, the pylance interop checks, and the existing benchmark gate
must stay as they are.

## Where nanolance stands (measured 2026-12-08, commit 670af4f)

The counts come from nanom's function scanner (`tools/metrics.py` in nanom). The scanner is
heuristic, so treat them as close, not exact.

| | nanolance | nanom, for comparison |
|---|---|---|
| library code (`include/` + `src/`) | ~75k code lines | ~19k |
| functions over 60 lines or complexity 15 | **334 of 2,433 (13.7%)** | 45 of 1,233 (3.6%) |
| functions over 200 lines / complexity over 50 | **32 / 53** | 0 / 0 |
| largest function | `create_vector_index`, 1,023 lines, complexity 288 | 103 lines |
| C/C++ code blocks in README and docs that are compiled or tested | **0 of 12**; CI only builds and runs ctest on the README's build commands | all |
| CI check against new long functions | no | yes |
| public API pinned by a test | no; 66 headers in `include/nanolance/`, including `writer_internal.hpp` | yes |
| AI first-try eval | no | yes |
| docs pages published on the site | 13 of 31; the rest are plans and dated status notes | all |

The largest functions, besides `create_vector_index`, each 300–465 lines with complexity 85–170:

- `fts_search.cpp` `match`
- `lance_table_reader.cpp` `build_batch_from_schema` and `open_read_plan_from_manifest`
- `expr.cpp` `eval`
- `write_session.cpp` `commit_pending`
- `vector_search.cpp` `dataset_nearest`
- `scalar_index.cpp` `create_scalar_index`
- `dataset_transaction.cpp` `apply_operation`
- `index_optimize.cpp` `optimize_one`
- `lance_column_decoder.cpp` `classify_from_descriptor`
- `dataset_refs.cpp` `cleanup_old_versions`

By directory, the functions over the limits are in `src/index` (81), `src/encoding` (69),
`src/expr` (37), `src/table` (37), `src/file` (29) and `src/dataset` (24).

**Docs.**

- `docs/` mixes current guides with working notes: `NEXT_WEEK.md` ("written 2026-10-17"),
  `STATUS_2026-10-21.md`, `STATUS_2026-10-22.md`, `PROGRESS.md`, `tasks/`, and several `*_plan` and
  `*_notes` files. Agents read all of `docs/` and cannot tell which pages are current.
- `AGENTS.md` (350 lines) is a guide for *users*: the C API flow, compression, data model. It opens
  with "What changed (breaking)". Nothing tells a contributor how to work on nanolance.
- There is no `CLAUDE.md`.
- **The docs site did not build** (fixed 2026-12-08). `mkdocs build --strict` (`pages.yml`) has failed on `main` for at
  least its last 3 runs. The cause is 11 links in `LAYERS.md` to `../src/*/README.md`, which are not
  doc pages.

**What is already good.** Keep all of this:

- 176 tests run in about 22 s, with `smoke` and per-layer labels (`ctest -L layer:<layer>`).
- `quickstart.yml` runs the README's build commands exactly as written.
- ASan, UBSan and LSan run in CI, with libFuzzer over the whole decode chain.
- Files nanolance writes are checked to read in stock pylance, in CI.
- `docs/SAFETY.md` is a detailed threat model.

## Phase 0: measure before changing anything

In nanom, the AI baseline was taken after the first docs changes, so their effect was never
measured. Here the baseline comes first.

- [x] **Metrics ratchet.** Done: `tools/metrics.py`, `tools/metrics_budget.json` (334), CI `hygiene.yml`.
  - Give nanom's `tools/metrics.py` a root argument (or copy it), and run it on `include/` + `src/`.
  - Record today's 334 over-limit functions in `tools/metrics_budget.json`; that list may only shrink.
  - Add a CI step: no new function over 60 lines or complexity 15.
- [x] **AI first-try eval** (`eval/`, the same harness as nanom). About 10 tasks, each with a
  reference solution and a checking test:
  - write a table with external-blob rows;
  - read it back with a filter and a projection;
  - append, then read a version;
  - vector search;
  - a scalar index;
  - the Python round trip;
  - choose the compression for a column type;
  - stream a dataset larger than memory;
  - add a simple encoding behind a round-trip test;
  - one task that must refuse bad input.

  One fresh agent per task gets the repository without `eval/` and `.git`, and no compiler for
  attempt 1.

  **Done** 2026-12-08: 15 tasks, checks and reference solutions; `python3 eval/run.py`; CI runs the references (`hygiene.yml`).
- [x] **Publish the baseline score** under `eval/runs/<date>-baseline/`, before any Phase 1 change.
  Done 2026-12-08: `eval/runs/2026-12-08-baseline/`: 15/15 pass on attempt 1, 13/15 use the intended API, 7.5 tool calls per task; the gaps are in its `NOTES.md`.

## Phase 1: docs people and agents can trust

- [x] Fix the site build first (done 2026-12-08, links now point at GitHub): make the `LAYERS.md` links to `src/*/README.md` point at GitHub
  URLs, or copy those READMEs in at build time the way `pages.yml` copies `AGENTS.md`.
- [x] Move working notes out of the published docs (to `docs/archive/` or `notes/`, kept out of
  `llms.txt`):
  - `NEXT_WEEK.md`, `STATUS_*.md`, `PROGRESS.md`
  - `tasks/`
  - `*_plan.md` and `*_notes.md`, except the ones the site links to on purpose

  Fold anything still true into the current pages.

  Done 2026-12-08: moved to `notes/` (not `docs/archive/`, so `docs/` is all user-facing); every path that cited them was rewritten.
- [x] Split `AGENTS.md`:
  - **`AGENTS.md`** becomes the contributor guide: what is where, how to build and test, the rules,
    adding an encoding (today's §7), and CI. Add `CLAUDE.md` containing `@AGENTS.md`.
  - **`docs/USING.md`** (or `getting-started.md`) gets the user content: API lifecycle, compression
    table, data model, interop check. The "what changed" list moves to a changelog.

  **Done** 2026-12-09: `AGENTS.md` is the contributor guide (what is where, build and test, rules) and `CLAUDE.md` holds `@AGENTS.md`; the user content is in `docs/USING.md`; the "what changed" list is `CHANGELOG.md`.
- [x] Compiled snippets:
  - Every C, C++ and Python block in the README, `docs/` and the user guide becomes a region of a
    source file that is compiled and run (`tests/recipes.cpp`, `tests/recipes.py`).
  - A `check_snippets.py` CI step (nanom has one) fails when a block drifts from its source.

  **Done** 2026-12-09: `tests/recipes.cpp` (ctest `nano_lance_recipes`) holds every C++ block in the README and `docs/`; `tools/check_snippets.py` runs in `hygiene.yml`. Python blocks are still plain: they show pylance's API, which the pylance suite covers.
- [x] Shorten the README (363 lines) to what nanolance is, one quick start per language, where to
  go next, and the safety and interop claims with links.

  **Done** 2026-12-09: 363 to 271 lines: types, configuration, build options and testing moved to `docs/TYPES.md`, `docs/CONFIGURATION.md`, `docs/USING.md` and `AGENTS.md`; a "Where to go next" table.
- [x] Add `GOTCHAS.md` and `RECIPES.md`, task-shaped and built from the eval tasks and the "Things
  to know" section.

  **Done** 2026-12-09: both in `docs/`, from the eval tasks and the baseline notes; the headers now say who owns a written batch, that search results are row addresses, and what a delete matching nothing does.
- [x] Have `tools/gen_llms.py` generate `llms-full.txt`, as nanom does.

  **Done** 2026-12-09: `tools/gen_llms.py`; the Pages workflow publishes `llms-full.txt` beside `llms.txt`.

## Phase 2: a clear public API

- [x] Decide which of the 66 headers in `include/nanolance/` are public.
  - Public: the C ABI (`nano_lance_writer.h`, `nano_lance_reader.h`), `lance_table_reader.hpp`,
    `writer.hpp`, `dataset.hpp`, and whatever else examples and bindings need.
  - Internal (`writer_internal.hpp`, encoders, kernels, caches): move to `src/` or
    `include/nanolance/detail/`. Leave a forwarding header wherever a downstream project includes
    the old path.

  **Done** 2026-12-09: 16 public, 27 extension, 24 internal, in `docs/HEADERS.md`, with `nanolance/nanolance.hpp` as the one include for the public API. Nothing was moved: the bindings, lance-c and the tools include 21 of the extension and internal headers, and the docs already steer users to the public tier, so a move would churn every include for no gain to a user. `tools/check_headers.py` (CI) keeps every new header classified.
- [x] Add `docs/HEADERS.md`, one row per public header.

  **Done** 2026-12-09: one row per header with its tier.
- [x] Add `tests/api/api_surface.cpp` to pin the public names and signatures. It must fail to
  compile when one changes.

  **Done** 2026-12-09: every documented function as a pointer of its exact type, the `Writer` members, and the option and result fields the docs use (ctest `nano_lance_api_surface`).

## Phase 3: split the largest functions

Order: the 12 listed above, then the rest of the over-200-line group. Split each into named steps
(one function per stage, kind or case), as nanom did for its layout compiler and Arrow export.

Each split must show:

- **Same output:** byte-identical files from the writer (old vs new, on the test corpus and
  `REAL_DATASETS.md` data), and identical results from readers and searches.
- **Interop unchanged:** the pylance read checks still pass.
- **No slowdown:** benchmark numbers within noise (`PERFORMANCE_GATE.md`), plus callgrind
  instruction counts for hot paths.
- **Budget shrinks:** `metrics_budget.json` gets smaller (`--update-budget`).

A function that is long on purpose (a dispatch table, a state machine) can stay, with a one-line
reason in the budget file.

Progress:

- [x] 2026-12-09 `cleanup_old_versions` (`src/table/dataset_refs.cpp`, 308 lines, cc 90): now 50 lines
  of named steps (policy check, branch and tags, fork protection, manifest walk, file listing per
  store, removal). Off the read and write paths, so no benchmark applies; checked with every Python
  test file that runs a cleanup, S3 included (moto, as in CI): 375 passed before and after, none
  skipped. Budget 334 → 333.
- [x] 2026-12-09 `build_nested_page` (`src/file/data_file_writer.cpp`, 269 lines, cc 81): a 30-line
  function over named steps (plan the page: dictionary, FSST, element validity; reserve the payload;
  per chunk: level span, element bits, header and buffers, repetition-index entry; the descriptor).
  Same output: 50 shapes (the encoding matrix plus 14 nested ones) x 3 write modes, every data file
  byte-identical before and after; each branch shown to be reached by breaking it and seeing the
  hashes of exactly its shapes change (FSST 11, element validity 3, repetition index 42, page and
  Arrow dictionaries 9). Interop: 15 nested-write pytest files against pylance, 650 passed, none
  skipped. Cost: callgrind inside the function on 4 x 200k-row nested writes, 271.3 M → 272.0 M
  instructions (+0.26%). Budget 333 → 332.
- [x] 2026-12-09 `classify_from_descriptor` (`src/encoding/lance_column_decoder.cpp`, 323 lines,
  cc 89): a 20-line function over named classifiers (other layouts, chunk shape, dictionary, general
  compression, FSST, RLE, flat, fixed-size lists). Same reads: 250 datasets (the writer corpus in 3
  modes plus 100 written by pylance), every table's Arrow IPC hash and every error text identical
  before and after; each classifier shown to be reached by breaking it (byte-stream-split 17, FSST 18,
  fixed-width dictionary 11, RLE 10, nested fixed-size lists 5, dictionary index widths 40,
  dictionary schemes 12, boolean fixed-size lists 8). Full pytest 5431 passed, 24 skipped (optional
  dependencies); the read tests again under 8 threads and 1 KiB morsels, 712 passed. The classifier
  runs once per column, so it is off the per-row path. Budget 332 → 331.
  Found on the way: `tests/dataset/test_dataset_scan.cpp` assumed one batch per fragment and failed
  under the stress settings (before this change too); it now checks row addresses over every batch.
- [x] 2026-12-09 `commit_pending` (`src/dataset/write_session.cpp`, 432 lines, cc 132): a 35-line
  function over named steps (check the state, create the directories, the blob schema, tag the
  encodings, gather the columns, choose each column's structural encoding: constant, 128-bit
  dictionary, integers and floats, strings; write and commit). Same output: the 150 records of the
  writer corpus, plus 276 new records reaching what the encoding matrix does not (RLE without a
  dictionary, incompressible integers, 64- and 128-bit and float dictionaries, the caller's own
  `lance-encoding:compression`, the encoding knobs and their refusals), every data file and error text
  identical; a C API probe of declared encodings (84 cases, the four type refusals included) identical.
  Each branch shown to be reached by breaking it (own codec on strings 12, 128-bit dictionary 22,
  bss-zstd skip 9, incompressible integers 12, RLE 23, encoding knobs 30, own codec with nulls 4,
  constant 6, float bitpacking 1, dictionary+RLE 4, FSST 8). Full pytest 5407 passed, 24 skipped
  (optional dependencies); ctest 187 normally and under the stress settings. Budget 331 → 330.
- [x] 2026-12-09 `build_batch_from_schema` (`src/scan/lance_table_reader.cpp`, 465 lines, cc 127): a
  30-line function over a `PlanCollector` (list, struct, leaf, fixed_size_list of structs, each leaf's
  kind) and two fill paths, bulk (per leaf: fixed_size_list layers, nested nodes, validity, values) and
  row by row. Same reads: 250 datasets, every Arrow IPC hash and error text identical. Each step shown
  to be reached by breaking it (nested fixed_size_list validity: 5 reads changed, 27 pytest failures;
  fixed_size_list element validity 10 and 24; dictionary columns 5 and 31; fixed_size_list-of-struct
  layers 10 failures; blob locations 31 failures). Full pytest 5407 passed; under 8 threads and 1 KiB
  morsels 5401 passed; ctest 187 both ways. Cost: the whole read call over 150 datasets, 644.10 M →
  644.12 M instructions. Budget 330 → 329.
  Found on the way: no test reaches the row-by-row path at all (making it fail outright fails no C++
  or Python test), so its null handling and its two refusals are unchecked; the split moved that code
  unchanged.
- [x] 2026-12-09 `eval` (`src/expr/expr.cpp`, 332 lines, cc 168): now a 39-line dispatch over the
  operator, one helper per kind (AND, OR, NOT, comparisons, IS TRUE/FALSE, IN, BETWEEN, LIKE,
  negation, concatenation, CAST) and per function family (regexp, coalesce, and_/or_/equal, the
  array_has family, abs, the string functions). The dispatch stays on the budget list (cc 35: one per
  `case`), as a dispatch table may. Same results: 250 filters and projections over every operator and
  function, error texts included, identical before and after; each helper shown to be reached by
  breaking it (21 mutations, each changing 1 to 10 results; three first changed nothing and showed
  the corpus lacked a case -- nulls on different rows, a case-sensitive NOT ILIKE -- which it now
  has). Cost: row-wise evaluation over that set, 101.40 M → 100.91 M instructions (projections) and
  45.99 M → 45.49 M (filters).
- [x] 2026-12-09 `Search::match` (`src/index/fts/fts_search.cpp`, 445 lines, cc 142): a 30-line
  function over named steps (resolve the column's index, tokenize, expand fuzzy tokens, plan the
  terms and position groups, load the postings and weights, score each partition -- the pruned
  best-rows passes or the dense accumulation with its AND and phrase counts -- then the unindexed
  documents). Same results: 25,920 searches (match, AND, phrase with slop, fuzzy, multi-match, boost,
  list-element and ngram columns; whole, top-k and prefiltered) over indexes built by both writers
  with and without positions, plus 336 over stop words, folded originals, fuzzy AND and a
  segmented index; rows, row ids and scores bit for bit and error texts identical. Each step shown to
  be reached by breaking it (23 mutations, each changing 4 to 11,430 answers; the segment-statistics
  path, which pylance's API does not reach, caught by `tests/api/test_lance_c_search.cpp`; one, a
  phrase's every-term rule for unindexed rows, is equivalent to the position check after it). Cost: 600
  searches, 12.49 G → 12.43 G instructions. Full pytest 5407 passed, 24 skipped
  (optional dependencies), S3 included. Budget 329 → 328.
  Found on the way: a phrase query over an INVERTED index of several segments failed with an empty
  error (the gathered index lost the segments' positions layout); fixed in the next commit, with
  `test_fts_phrase.py::test_phrase_over_index_segments` (fails without the fix).
- [x] 2026-12-09 `create_vector_index` (`src/index/vector/vector_index_build.cpp`, 1023 lines,
  cc 288): a `VectorIndexBuild` whose `run` is four steps -- prepare (the type's checks, the version
  and the column, the vectors read, the partition count), train and assign (IVF centroids, the PQ
  codebook, every vector's partition), encode (PQ and SQ codes, HNSW graphs), write (auxiliary.idx,
  index.idx, the manifest entry) -- over about 45 named members, none over the limits. Same output,
  the random default seed pinned in both builds: 83 build cases (every type and metric, float16, float64,
  uint8 and multivector columns, a nested column, given centroids and codebooks, distributed
  segments merged and committed), optimize after appends (4 types x 4 modes: delta, merge, retrain,
  two segments; and a skewed append that splits partitions) and training alone give byte-identical index files, manifest entries and progress events, and the same 38
  error texts. Each step shown to be reached by breaking it (53 mutations, 49 changing 1 to 87
  results; two of them first showed the corpus lacked a nested column with two fields and SQ values
  just under the top code, which it now has; four cannot be seen from any caller today, which all pass
  the model's bit width and coverage as the options do). Cost: those builds, 15.634 G → 15.628 G
  instructions. Full pytest 5408 passed, 24 skipped (optional dependencies).
  Budget 328 → 327.
- [x] 2026-12-09 `dataset_nearest` (`src/index/vector/vector_search.cpp`, 363 lines, cc 121): a
  `NearestSearch` whose `run` is the steps of a search -- open (manifest, the column's type through a
  dotted path, multivector or binary), check the key, gather the column's segments and the chosen
  ones, load them (or say why the index is not used), then the exact search or the index search
  (each segment's row mask, the multivector XTR or per-segment search with refine, the unindexed
  fragments), then the post-filter. Same results: 1,325 searches (every index type and metric,
  binary, multivector and nested columns, appended, deleted and overlaid fragments, delta indexes,
  chosen and broken segments, pre- and post-filters, refine, fast_search, use_index=False, distance
  bounds, row-address allow lists, the error cases) with 1 and 8 threads; 1,872 more (float16 indexes
  pylance built, PQ deltas, two named indexes on one column, two broken segments, a segment whose
  every fragment is overlaid, index-cache counts); 360 over stable row ids and coarse PQ deltas; and 58 direct C++ calls with the inputs Python
  refuses first (empty key, several keys, wrong sizes, k=0, non-float lists) -- row ids, distances,
  plan lines and error texts identical. Breaking steps: 53 mutations, 50 change results (7 of them
  seen only by the direct C++ calls; finishing them added a nested column shaped unlike the top-level
  one of its name, two broken segments, a segment whose fragments are all overlaid, and stable row ids
  under PQ deltas). Three cannot change a result: a one-row-longer mask; the binary/hamming index
  check, which no writer can reach; and the cut of the merged candidates to k x refine, which each
  segment's search has already made. Cost: the direct calls, 52.76 M → 52.65 M instructions. ctest 187/187; full
  pytest 5408 passed, 24 skipped (optional dependencies), S3 included. Budget 327 → 326.
- [x] 2026-12-10 `apply_operation` (`src/table/dataset_transaction.cpp`, 362 lines, cc 102): the
  checks an operation must pass, the manifest it starts from, one step per kind (a table of 13:
  append, delete, update, overwrite with its initial bases, rewrite with its rewritten indices,
  merge, project, reserve fragments, the config and metadata maps, create index, data replacement,
  new bases, data overlays), then the finish every kind shares (fragments by id, tombstone-only files
  dropped, the high-water fragment id, the feature flags). Same manifests, byte for byte after the
  timestamps and random ids are masked, and the same error texts: 212 commits (every kind of change
  step by step on five tables; each recorded transaction committed again onto the version before it,
  and the next one rebased over it; and 52 hand-built ones no writer makes: fragments without fields,
  an Overwrite carrying deletions, invalid Merges and Rewrites, Overwrites onto a new path with bases
  or stable row ids, an index losing every fragment of one segment, rewrite-columns Updates under
  stable row ids, metadata updates, CreateIndex with the same uuid, removed indices, a gone fragment
  and a second MemWAL), 44 of them errors. Breaking steps: 60 mutations, 59 change results; finding
  them added the hand-built commits. The one left is the fallback for an unknown kind, which the
  decoder refuses first, as it did before. Cost: 60 hand-built commits, 71.89 M → 71.77 M instructions
  (a second run 72.08 M; the run-to-run spread). ctest 187 (159 passed, 28 skipped for a missing
  optional dependency); full pytest 5408 passed, 24 skipped (optional dependencies), S3 included. Budget 326 → 325.
- [x] 2026-12-10 `optimize_one` (`src/dataset/index_optimize.cpp`, 353 lines, cc 97): an
  `OptimizeOne` whose `run` is the steps of one index's optimize -- check its segments (a kind
  nanolance builds, one field still in the schema, every segment alike and with coverage), find the
  unindexed fragments (remapped through a deferred compaction's fragment-reuse index), choose what is
  replaced (or, with nothing new, whether a vector index needs Lance's steady rebalance), build the
  segment of its kind (NGram and inverted keep the old postings or documents; zone map, bloom filter
  and inverted keep the parameters; a vector index plans a delta, a split or join over every
  segment, or a rebalance on the stored partition sizes), then keep the replaced segments' index
  version. Same output: 1,264 steps over every scalar and vector kind (appends, deletes, every merge
  count, named indexes, compaction normal and deferred, retrains, stable row ids, clustered and
  tuned vector tables that split, join, write deltas and rebalance, indexes and a deferred
  compaction made by pylance, list-element FTS, copied segments, and hand-built segments for each
  error), at default threads and at one: index entries, a hash of every segment file, and 2,491
  query answers identical, and the same 64 error texts. Two things made the builds reproducible for
  the comparison: the random default vector seed pinned in both builds, and HNSW compared on one
  thread (its parallel graph build is not reproducible from run to run, before and after alike).
  Breaking steps: 57 mutations, 46 change results. Of the 11 left, eight cannot change a result
  today, in the original as in the split: the reference model reload (the replaced segments are
  always the tail, so the reference is the last segment); a retrain's target (the uncovered plus
  the covered fragments are the live ones); a delta's coverage (the builder falls back to the same
  fragments); the erasure of empty NGram posting lists (none can be made); the dead fragments
  dropped from a merge (a delete takes them out of every segment's coverage); and the index-version
  copy (the builders write the version pylance does). Two more, the sort and de-duplication of an
  inverted segment's old rows, changed nothing even when two copies of one segment were merged; and
  a compaction that asks for fragments none of which are unindexed was not found from the one caller. Cost: 6 appends and
  optimizes over four kinds, 399.5 M → 399.0 M instructions. ctest 187 (159 passed, 28 skipped for
  a missing optional dependency); full pytest 5408 passed, 24 skipped (optional dependencies), S3
  included. Budget 325 → 324.
- [x] 2026-12-10 `create_scalar_index` (`src/index/scalar/scalar_index.cpp`, 348 lines, cc 111): a
  32-line function over named steps on a `ScalarBuild` (load the manifest and find the column, scan
  it, take the JSON path, check the index kind, the key type and the key kind, collect the items,
  order them, write the files of its kind, commit). The refusals keep their order and texts. Same
  output: a dump of 108 results on a 3-fragment dataset with deletions, a stable-row-id dataset, and
  struct, list, `pa.binary(16)`, `pa.uuid()` and boolean columns; every build of every kind
  (BTREE, BITMAP, ZONEMAP, BLOOMFILTER, NGRAM, LABEL_LIST), 10 refusals with their texts, the reads
  and counts. Data and index files are byte-identical (sha256), old against new. Each branch is
  reached by breaking it: zoned values keep row ids (2 entries change), the uuid key as its storage
  type (14), the bloom probability (1), the label-list refusal (8). Interop: full pytest against
  pylance 12.0.0, 4887 passed, 544 skipped (optional dependencies). Cost: callgrind on one build and
  60 reads and counts, shared with the entry below, 2,754.4 M → 2,726.2 M instructions (the whole process; the
  wheel is stripped, so no per-function split). Budget 324 → 323.
- [x] 2026-12-10 `open_read_plan_from_manifest` (`src/scan/lance_table_reader.cpp`, 338 lines, cc
  86): a 14-line function over the steps of a read plan on a `ReadPlanBuild`: the start (the
  mapping), the projected columns and their descendants, the filter's columns, the projection's
  mappings, binding the filter, the output schema (with row ids), the scalar index's candidates,
  the fragments asked for, the range mode and the base paths, then each fragment (its rows, its
  files, row ids, deletions and overlays, the row-address mask, a whole or a ranged slice). A refusal
  releases the output schema once, where the old code did before each `return false`. Same output:
  the dump above (projections, filters, row ids and addresses, offsets and limits, counts, versions,
  deletions, stable row ids), identical old against new. Each step shown to be reached by breaking
  it: deleted rows counted as rows (76 entries change), a range slice starting at the fragment's
  first row (2). The filter's bind refusal is not shown: with it ignored the scan raises the same
  error later, so the dump cannot tell. Interop: the same pytest run, 4887 passed. Budget 323 → 322.
- [x] 2026-12-25 `merge_insert_once` (`src/dataset/dataset_ops.cpp`, 263 lines, cc 70): a
  `MergeInsertOnce` whose `run` is the steps of one attempt (the dataset's schema, the source and its
  keys, the dataset's keys and row addresses, the UPDATE_IF condition, each source batch -- matched
  rows, new rows, the kept runs written -- the rows no source row matched, then the commit or the
  uncommitted transaction). Same output: 1,520 merges (every `when_matched` kind, insert or not,
  delete-by-source with and without a condition, on plain, multi-fragment, deleted, stable-row-id,
  null-holding, already-merged and indexed tables, from an older read version, uncommitted ones
  committed, writes to a second storage base, the refusals), with stats, error texts, rows with
  addresses and ids, fragments, data file hashes and indices identical, old against new. Breaking
  steps: 24 mutations, 23 change 1 to 1,024 results; the one left, keeping indices in an uncommitted
  Update, cannot change one (Lance's Update transaction carries no indices). Off the read path.
  Budget 322 → 321.
  Found on the way: a key that is not unique. One source row matching several dataset rows changed
  only the last of them; two source rows matching one dataset row were both written, and under
  stable row ids that left a table neither engine could read. Fixed in the next commit to do what
  Lance does (every match changes; an ambiguous one is refused with Lance's error and key), with
  `test_merge_insert_key_multiplicity.py` (41 cases against pylance, 23 failing before; 380 more
  shapes compared by hand, 252 differing before and none after).
- [x] 2026-12-25 `dataset_compact_commit` (`src/dataset/dataset_ops.cpp`, 244 lines, cc 57): a
  `CompactCommit` whose `run` is the steps of committing a compaction (gather the rewrites and the
  metrics, check the latest version for a conflict, reserve the new fragments' ids, put the new
  fragments in place, then Lance's deferred remap through the fragment reuse index or the rewritten
  fragments leaving the indexes' coverage, the commit, the reindex). Same output: 147 compactions
  (plain, deleted, indexed with BTREE, BITMAP, ZONEMAP and INVERTED, partly indexed and mostly
  deleted tables, with and without stable row ids, eight option sets, a second deferred compaction
  over the first's reuse index, plans committed after another writer appended or deleted, and the
  refusals), with metrics, returned versions, fragments, file hashes, feature flags, every index's
  coverage, versions and details, and query answers from both engines identical, old against new.
  Breaking steps: 26 mutations, 25 change results (one by a crash). The one left, the conflict check
  after the reservation, only matters when a writer commits during the call. Off the read path.
  Budget 321 → 320.
- [x] 2026-12-25 `dataset_commit_index_segments` (`src/dataset/index_segments.cpp`, 238 lines): a
  `SegmentCommit` whose `run` is the steps of Lance's commit_existing_index_segments (load the
  latest manifest and the column, decode the set, check each segment, prune coverage the dataset no
  longer backs, build the new entries, find the index already there, refuse a partial type change,
  replace or keep each existing segment, check that coexisting vector segments agree, commit). Same
  output: 5,590 commits (11 dataset histories, among them deletes, updates, compaction, a deferred
  remap, removed old versions and a column file replaced in place; 9 indexes already there; segments
  built before and after the history; 30 good and bad sets: wrong or differing fields, future
  versions, duplicates, overlaps, no bitmap, no details, mixed types, no files, vector segments that
  disagree), with the error, the version, every index entry and query answers identical, old
  against new. Breaking steps: 38 mutations, 34 change results (two by a crash). Two of the rest
  need an index that an older Lance wrote (no details, no fragment bitmap), and two cannot change
  anything. Off the read path. Budget 320 → 319.
- [x] 2026-12-25 `operation` (`src/table/transaction_file.cpp`, 232 lines): the transaction a commit
  records, as steps -- the operations a commit states (reserve, append, restore, overwrite), how the
  fragments changed, whether the schema changed beyond field metadata, then one builder per message
  (Rewrite, Project or Merge, Append, Delete, Update, CreateIndex, UpdateConfig). Same output: a
  program calls `derive_transaction_operation` on every ordered pair of versions of three datasets
  (nanolance's and pylance's histories of about 40 commits each -- appends, deletes, updates, each
  merge_insert, added, renamed, cast and dropped columns, field, schema and table metadata, config,
  indexes created, replaced, optimized and dropped, compaction, deferred remap, DataReplacement,
  restore, overwrite -- and one with stable row ids), with the commit's stated operation as it was
  and forced to each kind, plus cases no public call makes (an index changed under its uuid, a
  field made non-nullable, a new non-nullable field): 31,201 messages, every byte identical, old
  against new. Breaking steps: 37 mutations, 35 change results (one by a crash); of the two left,
  one cannot change anything and one needs a new data file holding a tombstoned field. Off the read
  path. Budget 319 → 318.
- [x] 2026-12-25 `create_inverted_index` (`src/index/fts/fts_index_build.cpp`, 216 lines): an INVERTED
  index build, as a class whose `run` is pylance's stages in order -- the format checks, loading the
  version and the column (and refusing a taken name), reading the documents (an old segment's by
  address, then the scan), tokenizing (one progress event per fragment), writing the partition's
  files and the metadata, then the manifest entry, handed back for a segment or committed. Same
  output: 168 builds (20 analyzer settings over string, large string, list, struct-nested,
  non-text, missing and list-element-path columns; row and list-element documents; settings the
  Python layer refuses first, sent to the native call; given, taken and replaced names; deletions;
  an old version; an emptied table; uncommitted segments over chosen, unordered and no fragments
  and with a given uuid; optimize merging new rows into a segment, with deletions and with
  retrain; each with and without stable row ids), with the error, the progress events, every index
  entry and file and full-text answers with scores identical, old against new. Breaking steps: 35
  mutations, 32 change results (three by a crash); the other three cannot be reached from a public
  call (an old segment's rows under stable row ids, a scan of no fragments, a segment's own
  manifest, which is the latest). Off the read path. Budget 318 → 317.
- [x] 2026-12-25 `decode_operation` (`src/table/dataset_operation.cpp`, 200 lines, complexity 113): a
  transaction's operation read back, as one small decoder per operation kind chosen from a table
  (kinds without one, Clone among them, are refused before any field is read), sharing Overwrite's
  and Merge's first fields. Same output: a program decodes every transaction file of the three
  datasets above (95 operations) as its own kind and as each of the 18 numbers around them, 5,700
  byte-level mutations of them, and 320,000 generated messages (random fields of every wire type
  holding real fragments, indices, data files, schema fields and base paths, or nested random
  messages): 327,230 cases, the result, the error and a dump of every part of the operation
  identical, old against new. Breaking steps: 45 mutations, every one changes results. Off the read
  path. Budget 317 → 316.
- [x] 2026-12-25 `parse_format` (`src/arrow/schema_mapper.cpp`, 208 lines): an Arrow C format string's
  Lance logical type, as a table of the formats that name their type whole (27 of them) and one
  function each for timestamp (with the UTC-offset refusal), duration and decimal formats. Same
  output: every string of up to 4 characters over the 39 characters Arrow formats use, and
  structured timestamp, duration, decimal and fixed-width forms -- 2,374,517 inputs, the type, the
  support flag and the refusal identical, old against new. Breaking steps: 14 mutations, every one
  changes results. Called once per field, not per row. Budget 316 → 315.
- [x] 2026-12-25 `parse_arrow_ipc_uint32_column` (215 lines) and `parse_roaring_bitmap` (212 lines)
  (`src/table/deletion_vector.cpp`): the two deletion-file formats. The Arrow IPC parser is now its
  steps -- skipping to the first message, reading a message header, then the record batch's rows,
  compression and values buffer; the roaring parser a reader class with one method per part
  (header, descriptors, offsets, the declared-total budget, then run, bitmap and array containers).
  Same output: 134 deletion files (both writers' Arrow and roaring files from 12 delete shapes on
  small and large fragments, the tx datasets' files, the fuzz corpus, and crafted roaring bitmaps
  with every container type, run and no-run cookies, and 3 to 40 containers), every truncation of
  those up to 4 KiB and 400 byte changes of each, through both parsers under five value caps:
  1,077,390 cases, the result, the error and the values identical, old against new. Breaking steps:
  33 mutations, 31 change results (one by a hang, three by a crash); the two left are per-container
  budget checks that the declared-total check before them already covers. On the read path, once
  per deletion file: 2.1% fewer instructions than before on the real files (callgrind). Budget
  315 → 313.
- [x] 2026-12-26 `search_segment` (`src/index/vector/vector_search.cpp`, 236 lines): one vector index
  segment's best candidates, as a class whose `run` is the query check, the query prepared for the
  metric (Hamming bytes, cosine normalization and its float16 rounding), the partitions ranked by
  centroid distance, the shared distance tables (IVF_RQ's rotated query and centroids, IVF_PQ dot's
  table), then one of three searches: the global top-k heap (Hamming and IVF_RQ, one loop for both),
  or each partition's best gathered, the first ones in parallel. Same output: 60 indexes built by
  nanolance and pylance (IVF_FLAT, PQ, SQ, RQ, HNSW_SQ, HNSW_PQ, HNSW_FLAT; l2, cosine, dot and
  Hamming; float32 and float16 columns; deletions), queried with 18 search settings and 6 filters,
  prefiltered and not: 11,232 queries, ids, exact distance bits, the plan and errors identical, old
  against new, on the same index files. Breaking steps: 24 mutations, 20 change results (two by a
  crash); of the rest, the query-size check is repeated by the caller first, the two keep_best
  calls cannot change which rows are best, and an unstable partition order matters only for
  exactly tied centroid distances. Query path: 0.26% fewer instructions in the index search over
  1,440 queries (callgrind). Budget 313 → 312.
- [x] 2026-12-26 `encode_column` (`src/file/data_file_writer.cpp`, 244 lines): the writer's choice of
  one column's encoding, as the option checks (`check_layout_options`, `column_compression_level`),
  the tag the column is laid out by (`column_packing`), then the first of three layout steps that
  applies -- by the column's shape (blob, nested pages, all null, an Arrow dictionary), by its
  fixed-width form (list of lists, element nulls, FullZip, constant), by the writer's run or
  dictionary tag -- else the fixed or variable writer. The two FullZip decisions became one. Same
  output: every shape of `test_write_encoding_matrix.py` and 22 more (structs with leaf nulls and
  leaf options, wide and nullable lists, all-null and constant-with-nulls columns, 200-byte
  binaries), under the three write modes and 15 per-column option sets, good values and bad: 1,682
  writes, the bytes of every data file and every refusal identical, old against new. Breaking
  steps: 25 mutations, 22 change output; of the rest, a zero-row null column is refused before
  any column is written, the element-nulls flag changes only an encoding description the FullZip
  decision discards, and a fixed-width value over 32 bytes is never tagged constant. Write path:
  callgrind counts over every matrix shape within the run-to-run spread (about 3%). Budget 312 → 311.
- [x] 2026-12-26 `decode_fixed_width_column` (`src/encoding/lance_column_decoder.cpp`, 248 lines): the
  fixed-width (flat or bit-packed) reader, as a class: each page planned from its own descriptor,
  whether any page has levels, then per page its chunks, and per chunk its buffers unframed and put
  in place, its value count, its validity, its values and its list elements' validity. Same output:
  40 fixed-width shapes (every integer width, floats, float16, decimals, timestamps, binaries,
  fixed_size_lists with row nulls, element nulls and of bools, lists of lists with both levels of
  nulls) with no codec, zstd and lz4, written by pylance (storage 2.1 and 2.2) and nanolance; 12
  columns of 1.2-2 million rows over 2 to 74 pages (bit-packed then flat pages, nulls only on early,
  late or alternate pages); and 12 copies of each small dataset with one bit flipped in its data
  file: 3,132 datasets, each read whole, by column, by take and by slice, single-threaded and at 8
  threads with 1 KiB morsels, 25,056 reads, Arrow output and errors identical, old against new.
  Breaking steps: 26 mutations, 16 change results; the other 10 are checks only a malformed file
  reaches, which single bit flips did not (counts, sizes and buffer numbers, a later page of
  another kind, the declared row total). Read path: 0.06% more instructions reading every clean
  dataset three times (callgrind, 1.5043G against 1.5035G). Budget 311 → 310.

## Phase 4: examples that check themselves

There are 4 example programs today (`fuselance`, `layers`, `ndjson2lance`, `pcapng2lance`).

- [x] Add about 8 small, task-shaped examples. Each must check its own result and be run by ctest:
  - external blobs;
  - filtered read;
  - append and time travel;
  - vector search;
  - FTS;
  - a scalar index;
  - Arrow C stream in and out;
  - reading untrusted files safely.

  Done 2026-12-09: `examples/tasks/`, ctest label `example`. Writing them found a real trap: a scan
  returns the projected columns in the dataset's schema order, not the order of
  `LanceScanRequest::columns`, and the docs said otherwise. Fixed in the header comment, USING.md,
  GOTCHAS.md and the recipes (which now find columns by name and pin the order with a check).
- [x] Add `examples/README.md` with one line per example, linked from the README and the recipes.

## Phase 5: rerun the eval and publish

- [x] Rerun the Phase 0 tasks on the new docs. Use the same model, then a second model family.
  Same model done 2026-12-09 ([eval/runs/2026-12-09-after](https://github.com/yoavbendor/nanolance/blob/main/eval/runs/2026-12-09-after/results.md)):
  15/15 pass, intended API 15/15 (was 13/15), 6.6 tool calls (was 7.5), 14 of 15 answers from
  RECIPES.md. A second model family is still to do.
- [x] Turn every failure into a docs fix, or a library fix if the API invited the mistake (as
  `NANOM_DESCRIBE` in a namespace did in nanom).
  No answer failed; the gaps the agents named are fixed in the docs (RECIPES.md now defines the
  column helper it uses and links the whole external-payloads task). The library fix: every answer
  wrote its own nanoarrow loop to read one column, so `nano_lance::ReadResult` (`read_result.hpp`)
  now owns a read's result and reads a column by name; the recipes and examples use it.
- [x] Publish the baseline and final scores in `eval/README.md` and the README.
- [x] Add 5 harder tasks so the score is not at its ceiling.
  Done 2026-12-08: tasks 11–15 (upsert, compact, vector index, computed column, restore). The baseline still passed them all, so the plan now judges docs changes by intended-API use and tool calls (`eval/README.md`).
- [ ] One human check: a C++ developer new to nanolance gets the README and one task. Time it and
  note where they get stuck.

## Order and size

Phase 0 and Phase 1 give the fastest return (a day or two). Phase 2 is mostly moving files.
Phase 3 is the long one; do it a few functions per PR. Phase 4 can run alongside Phase 3.
