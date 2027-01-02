# Changelog

Breaking changes to the public interface, newest first.

## An index is selected by its key, whatever it carries

- A covering index in the suffix layout stores `fields = [key, carried...]`. nanolance used an index only
  when its fields were exactly the filtered column, so it scanned where pylance 15 used the index. The rows
  were right; the scan read every fragment. It now selects scalar, full-text and vector indices by their key
  (Lance's `indexed_fields`), and lance-c's scalar-segment check does the same.
- `test_covering_fields.py` checks that nanolance's plan uses the index wherever pylance 15's does, in both
  corpus layouts.

## Writing datasets with Lance 15's covering fields (feature flag 13)

- **Writes:** nanolance now writes datasets with independent covering fields (flag 13) under either profile:
  append, delete, update, merge_insert, compaction, index builds, drops and overwrite. Before, it refused
  every write to them. The writer word accepts bit 13.
- **Flags:** each commit derives flags 7 and 13 afresh from the indices it keeps, in both words, as Lance's
  `build_manifest` does. Bit 7 is now cleared when the last covering index goes; before, it was carried over.
  Each index is stored in the layout the flags name (under 13: its keys only). A transaction file keeps the
  suffix layout.
- **Dependent columns:** an index depends on its keyed and its carried columns (Lance 15's
  `dependency_fields`). Dropping a carried column drops the index, and an in-place update of one takes the
  fragments out of it. The staleness of an overlaid fragment counts carried columns too.
- **CreateIndex commits carry covering fields.** Before, nanolance dropped them. Under lance15 it accepts
  what pylance 15 accepts: no repeated covering field, at least one key. Under lance12 it applies pylance 12's
  checks, which now include its trailing-entries rule, so nothing the lance12 profile commits needs bit 13.
- **Maintenance, lance15:** no Lance builder writes carried values, so compaction leaves a covered index as
  it was, and `optimize_indices` skips it with Lance's warning, or refuses it by name with Lance's error.
- **API:** `IndexSegmentInfo::covering_fields` and `IndexInfo::covering_field_ids` (added).
- **Tests:** `test_covering_fields.py` compares 42 write cases on the two corpus layouts, 7 multi-index
  transitions and 5 lance12 commits with pylance 15, or with pylance 12 for the lance12 commits, and with
  the recorded results where that pylance is not installed. The compat corpus no longer expects a refusal
  for `covering_index`.

## Float comparisons with a BTREE: pylance 15's answers, and its plan text pinned

- pylance 15 rewrites an ordered float comparison on an indexed column, so that it keeps IEEE semantics on a
  total-order index, and prints the rewrite: `d >= -inf && d < 2`, `IN [-0,0]`, `NOT(d = 2)`.
- nanolance's answers are already the same, with NaNs of both signs, both zeros and both infinities in the
  column. The new `test_float_btree_answers_equal_pylance_with_nans_and_zeros` checks that, against pylance 12
  and 15.
- nanolance's plan prints the comparison as written. `test_ngram_json_index.py` now pins each engine's plan
  text under pylance 15, and the whole file runs in the pylance 15 CI step.

## WARP over IVF_RQ scores rows as Lance 15 does under a segment pre-filter

- Lance 15's WARP scores a partition's IVF_RQ rows in two ways, depending on the segment's pre-filter:
  - empty: in 32-row blocks from the u8 table;
  - not empty (the index does not cover every fragment, a covered fragment has deletions, or the query has a
    prefilter): row by row from the f32 table.
- nanolance used the blocks in both cases. The two differ by up to about 0.005 per query token, which can move a
  row in or out of the `k * refine_factor` candidates. So with rows appended after the index was built,
  nanolance sometimes returned a different row from pylance 15. It now follows Lance's rule.
- Measured: `test_quantized_multivector_search_matches_pylance_at_dim_16[True-IVF_RQ]` failed in 5 of 9 runs
  under pylance 15 before the change and passed in 22 of 22 after.
- The new `test_ivf_rq_multivector_scores_rows_as_pylance_under_a_segment_prefilter` has four cases: appended,
  deleted, prefiltered, and a fully covered control. With the rule taken out, the first three fail in 4 of 4
  runs.
- `test_index_preservation.py` now counts an index's coverage as the union of its segments, and checks that no
  two of its segments overlap. pylance 15 lists each segment on its own, where pylance 12 listed the index
  once. The file runs in the pylance 15 CI step.

## Reading Lance 15's independent covering fields (feature flag 13)

- nanolance opens and reads a dataset whose manifest has feature flag 13 (Lance 15's
  FLAG_INDEPENDENT_COVERING_FIELDS, with flag 7). pylance 15 writes it when an index's covering fields, the
  columns it carries, are not a trailing slice of its fields. This applies under either profile, since only a
  Lance 15 writer sets the bit. Before, nanolance refused such a dataset ("cannot be read by this version",
  Flags: 8320).
- Its indexes are used as their keys say: an index's `fields` then holds only its keys.
- nanolance can't maintain carried columns, so writes to such a dataset are refused with Lance's writer
  message, as Lance asks of a writer without bit 13.
- As in Lance 15, a manifest with bit 13 but without bits 7 and 13 in both words is refused as corrupt.
- The compat corpus gains pylance 15's `covering_index` (independent) and `covering_index_suffix` (flag 7
  only) datasets. nanolance reads both under pylance 12 and 15, and changes the suffix one, keeping its
  covering fields.
- Measured: `test_covering_fields.py`, and the corpus and flag tests, pass under pylance 12 and 15. Taking
  bit 13 out of the reader mask fails 6 of them; dropping the pairing rule fails 4.

## Multivector search by WARP, under the lance15 profile

- Under lance15, a multivector query over cosine IVF indexes with a FLAT sub-index (IVF_FLAT, IVF_PQ,
  IVF_SQ, IVF_RQ) is searched by Lance 15's WARP instead of XTR. WARP probes each query vector's nearest
  partitions (by default 32, or `maximum_nprobes`), scores every vector of them with the index's
  quantizer, and gives a vector that never meets a row an estimated similarity from the partition sizes.
  An HNSW sub-index keeps XTR, as in Lance 15. The plan names the search used.
- Under lance15, a list of vectors over a uint8 multivector column is cast to bytes and searched by
  Hamming distance, as pylance 15 does. pylance 12 refuses it, and so does the lance12 profile.
- Lance 12's XTR, its distances and the refusal are unchanged under lance12.
- Measured: under pylance 15, `test_multivector.py` had 29 failures before the change and has 37 with WARP
  turned off, counting a new test of every quantizer at dimension 16. With WARP on it passes under pylance
  12 (93 of 93) and under pylance 15. On six indexes, built three by each engine, nanolance's recall@10
  equalled pylance 15's to the last digit.
- Open: the build. Under WARP, nanolance's multivector IVF_PQ recalls about 0.03 below pylance 15's (over
  8 seeds, 0.827 against 0.858). `test_nanolance_ivf_pq_recall_within_pylance` can pass or fail depending
  on pylance's build, so it is not in the pylance 15 CI step yet.

## MemWAL's index as Lance 15 writes it, under the lance15 profile

- The MemWAL index's details gain Lance 15's two fields: `maintain_all_indexes` (field 12) and `dir_id`
  (field 13, eight random hex digits whose `_{dir_id}_mem_wal` directory doesn't exist yet). Under lance15,
  nanolance writes them, reads them, and shows them in `mem_wal_index_details()`, as pylance 15 does.
- As in Lance 15, `initialize_mem_wal()` with no `maintained_indexes` maintains every index and checks none
  of them at initialization.
- An index kind the MemWAL can't maintain is refused with Lance 15's wording.
- Lance 12's details, dict and message are unchanged under lance12.
- Measured: `test_mem_wal.py` passes in full under pylance 12 and 15, 119 of 119. Nineteen of its cases
  failed under pylance 15 before the change, and fail again with it turned off. Each engine reads the
  other's index, `dir_id` included, and the index survives append, delete, update, merge_insert,
  compaction, index optimization and cleanup by nanolance on a pylance 15 dataset.
- MemWAL's writers, memtables and LSM scans remain unimplemented under both profiles.

## NGRAM folds as Lance 15 under the lance15 profile

- Lance 15 folds seven more characters to ASCII in the NGRAM index, both building the index and querying it:
  U+209D-U+209F to w, y and z; U+1D6A6 and U+1DF95 to "ss"; U+1DFD3 to d; U+1DFD5 to l. They are letters
  from a Unicode version later than Lance 12's, and Lance 12 leaves them alone.
- nanolance folds them under lance15. Its tables stay at Lance 12's Unicode, so lance12 is unchanged.
  Full-text search folds through its own path and is not affected.
- Measured: every code point from U+0080 to U+31FFF, plus U+E0000-U+E01FF, was checked against pylance 15's
  NGRAM tokens, and these seven are the only differences. Under pylance 12 none differ in the ranges
  probed (U+0080-U+2FFF, U+10000-U+1FFFF).
  `test_ngram_json_index.py` compares U+0080-U+2FFF and U+1D000-U+1E0FF token by token. Both fold tests
  fail under pylance 15 with the change turned off, and both run in the pylance 15 CI step.

## System columns inside projection expressions, under the lance15 profile

- Lance 15 lets a projection expression read a system column (`{"y": "_rowid + 1"}`, `_rowaddr`,
  `_rowoffset`, `_row_created_at_version`, ...). Lance 12 says "No field named _rowid". nanolance now does
  the same under lance15.
- A column only an expression reads is not returned, unless a flag asks for it (`with_row_id`,
  `with_row_address`), as in pylance 15.
- `test_sql_surface.py` now runs nanolance's subprocess under the profile conftest chose for the installed
  pylance. It ran under lance12 before, whichever pylance was installed.
- `test_progress.py`: pylance 15 also reports `complete` for an append, and nanolance's equals it.
- Measured: both files pass in full under pylance 12 and 15. Nine projection shapes, with and without
  flags and filters, equal pylance 15's. The SQL test fails under pylance 15 with the change turned off.

## Lance 15's transaction and fragment fields; `merge` refuses duplicate keys under lance15

- **New fields, with pylance 15's defaults.** nanolance now has the fields Lance 15 added to its Python
  classes, whichever profile is set:
  - `DataFile.file_metadata_size_bytes`;
  - `FragmentMetadata.clustering_id` and `.metadata`, and the same two on `Index`;
  - `Transaction.tag`;
  - `Update.compacted_sstables`, `.mem_wal_dir_id` and `.inserted_rows_filter`;
  - `Rewrite.frag_reuse_index` and `DataReplacement.data_change`.
- **What this fixes.** pylance 15's fragment JSON now loads; before, `DataFile(file_metadata_size_bytes=)`
  raised `TypeError`.
- **JSON.** `FragmentMetadata.to_json` writes the three new keys only under lance15, so its output equals
  the installed pylance's under each profile.
- **Refused settings.** A commit that sets a tag, the MemWAL fields, a `frag_reuse_index` or
  `data_change=False` is refused rather than dropped.
- **`merge` under lance15.** A right-side key seen twice is refused, with Lance 15's message naming its
  batch and row (`HashJoiner::try_new`). Under lance12 the last row still wins.
- **Measured.** `test_small_apis.py` and `test_fragment_writes.py` pass in full under both pylance versions.
  Under pylance 15, `test_transactions`, `test_merge` and `test_fragments_cross_libraries` failed before.

## Cleanup as Lance 15 decides it, under the lance15 profile

- **Verdicts:** a file that a removed version names is reported as verified (`unverified: false`), however
  old it is (Lance 15 `Verdict::decide`). Lance 12 marks every file past the 7-day guard as unverified.
- **`delete_unverified`:**
  - every unreferenced file is listed, including files newer than the earliest kept version;
  - a version removed by version number alone (`retain_versions`, `versions`, no age rule) vouches for
    none of its files, because Lance 15 does not read its manifest.
- lance12 is unchanged.
- Measured: `test_version_housekeeping.py` passes in full under pylance 15 (25 tests, two new policies;
  6 fail with the three rules turned off) and under pylance 12.

## HNSW search past deletions, under the lance15 profile

- Lance 15 searches an HNSW partition differently when deletions are the only thing removing rows: no
  prefilter, no row mask, and no fragment overlaid since the index was built (`search_past_deletions`).
  nanolance now does the same under lance15:
  - it samples the deleted share at 64 fixed rows;
  - it widens the beam and the rows fetched by 1 / (1 - share), plus 8 rows;
  - it searches the graph without the mask and drops the deleted rows afterwards.
- It falls back to the masked search as Lance does: with a distance range, over 75% deleted, a non-finite
  distance, or too few rows left. lance12 still applies the mask during the search.
- Measured: `test_hnsw.py` and `test_float16_vectors.py` pass in full under pylance 15 (70 tests; 4
  failed before). The new 40%-deletion test fails for IVF_HNSW_SQ with the path turned off.

## Legacy blob columns stored as Blob v2, under the lance15 profile

- **A legacy blob column** is a binary field marked `lance-encoding:blob`. Under lance15 it is now stored as
  Blob v2 instead of refused, as Lance 15 stores it (`promote_legacy_blob_schema`):
  - the bytes are kept inline, with the default thresholds;
  - the marker is dropped, and the field's other metadata is kept;
  - this happens at any depth (top level, in a struct, in a list).
- **Write paths covered:** create, insert, merge_insert, add_columns, and a schema given to a commit.
- lance12 still refuses legacy blob columns. An append to a 2.0 or 2.1 dataset keeps its legacy blob columns.
- Measured: for four shapes and four more write paths, the stored type, metadata, rows and blob bytes equal
  pylance 15's (`test_legacy_blob_promotion.py`). Before this change, every one of them raised.

## `delta()` as Lance 15 resolves it, under the lance15 profile

- **Arguments:** every argument that is not `None` counts, so version 0 is a valid begin or end (the empty
  snapshot). `compared_against` together with `begin_version` or `end_version` raises Lance 15's
  `Cannot combine ...` error, and a `compared_against` past the current version is the range's end.
- **The range is checked when it is read, not when it is made:**
  - `list_transactions` names the first missing version.
  - Row reads name a missing end version's manifest, as Lance's `checkout_version` does.
  - Inserted and updated rows need stable row ids at each nonzero end (at the begin only when it differs
    from the end).
  - Deleted row ids need them at both ends, and raise on a reversed range.
- lance12 keeps its behaviour.
- Measured: for 16 ways of calling `delta()` and its 4 reads, on tables with and without stable row ids,
  nanolance gives pylance 15's result or error in all 128 cases (`test_delta_matrix.py`). Before this
  change, 95 of the 128 differed.

## Lance 15's vector build policy under the lance15 profile

- **`VectorIndexOptions::train`** (new, default `true`). `false` records the index without training it, as
  Lance 15's `train=False` does: a definition in the manifest, with no files and no fragments. `optimize`
  trains it later. It applies under the lance15 profile only; `create_index(train=False)` still raises
  `NotImplementedError` under lance12, as pylance 12 does.
- **A whole-table build under lance15** sizes itself as Lance 15's does (`vector.rs`
  `supported_num_partitions`, `create.rs` `should_train_index`):
  - given more partitions than its vectors support, it trains fewer instead of failing. The cap is vectors
    / sample_rate for an IVF_PQ-based index (3 of 6 partitions at 900 rows), else one partition per vector;
  - with no vectors, or fewer than its PQ codebook's 2^num_bits, it records the index untrained.
  - Under lance12 these builds fail as before. Their messages now start with `Unprocessable:`, as
    pylance 12's do.
- **4-bit PQ distances under lance15** are summed as Lance 15 sums them: every row exactly, bit for bit
  (`lance-linalg` `f32_row_sum`). Lance 12 sums most rows over a `u8`-quantized table, and lance12 keeps those
  sums. Measured: before this change, nanolance's 4-bit IVF_PQ L2 distances differed from pylance 15's for
  the same rows (8.264 against 8.083 for one); with it, they are equal.
- Measured: for seven small-table builds, nanolance under each pylance gives the same error as that
  pylance, or the same rows, fragments, partition count, details and version. pylance 15 reads, searches and
  trains an untrained index nanolance wrote, with the same result as nanolance's own optimize
  (`test_vector_build_policy.py`).

## Vector index details from the manifest; Lance 15's untrained vector indexes

- **`describe_indices()` details** of a vector index come from the manifest's `VectorIndexDetails`, as
  pylance reads them: `metric_type` in capitals (`COSINE`, `DOT`, where nanolance gave `Cosine`, `Dot`),
  `target_partition_size` when recorded, the HNSW settings and every compression (`sq`, `rq` as well as `pq`).
  Measured equal to pylance 12's and pylance 15's for eight index kinds built by either engine.
- **An untrained vector index** pylance 15 records (`train=False`, or too few vectors for the codebook: a
  definition in the manifest and no files) is described and searched (every row, exactly), and
  `optimize_indices` trains it once the table has the vectors, from its recorded definition; before, both
  failed looking for the index file. Under both profiles, since it is reading what pylance 15 wrote.
- **Under lance15**, a whole-table vector build given a partition count records the partition size it gave
  (`ceil(vectors / partitions)`), as pylance 15 does.

## Lance 15's system columns under the lance15 profile

Measured against pylance 15.0.0; the lance12 profile is unchanged.

- **`fast_search` adds no `_rowid`** of its own: a vector search returns `_rowid` only when it is named or
  `with_row_id` is set (pylance 12 added it before `_distance`).
- **Row version columns need stable row ids**: `_row_created_at_version` and `_row_last_updated_at_version`
  on a dataset without stable row ids raise, a take `OSError` and a scan `ArrowInvalid`, with Lance 15's
  message (lance-table-runtime `rowids.rs`). Under lance12 they read as 1, as before.
- **`Bitmap.add` / `discard` / `remove` of a non-integer** raise pylance 15's `TypeError`, without the
  `argument 'value':` prefix pylance 12 gives.

## Lance 15's full-text search under the lance15 profile

Measured against pylance 15.0.0; the lance12 profile is unchanged.

- **Corpus statistics**: an exact Match or a Phrase at the root, on one row-document column, scores with the
  index's statistics and every unindexed row's, whatever the filter (the filter applies when rows are
  returned). A plain text query (a string, or `{"query", "columns"}`) on one column counts as a Match;
  a `multi_match` of match queries does not.
- **Fuzzy Match beside unindexed rows**: each query position's terms expand over the index's dictionary and the
  unindexed rows' words together, in key order under one `max_expansions` budget. The indexed and unindexed
  rows then score as one corpus with those terms.
- **ngram**: a query's grams are independent terms, so AND needs every gram (Lance 12: any).
- **Code tokenizer with `split_identifiers`**: a token at the previous one's position (a part beside its
  preserved original) does not add to the document's length, in the index and in the unindexed rows.
- **Phrase positions** count from the query's smallest token position (Jieba's search mode emits overlapping
  terms out of order).
- Tests: `test_fts.py`, `test_fts_nested.py`, `test_fts_lists.py` and `test_fts_jieba.py` join the pylance
  15 CI step. pylance 15 numbers one fragment's documents in the order its build workers finish, so the
  byte comparison of block-256 builds runs pylance with `num_workers=1`. The list-element limit test
  compares the kept scores best first, because pylance 15 picks at random among rows tied at the cut.

## IVF_RQ and Hamming searches stop after the first pass when the prefilter passes fewer rows than k

- **Fix**: with a prefilter that passes fewer rows than k, Lance searches no partitions past the first pass
  (the probe budget) and returns the rows that pass it but were not reached at an infinite distance.
  nanolance's one-heap search (IVF_RQ, Hamming) searched on instead, and returned those rows' estimated
  distances. Lance 15's smaller probe budgets reach this; under pylance 12's the first pass covered every
  partition in the cases measured.

## Lance 15's samplers, Session size and argument errors under the lance15 profile

- **`lance.sampler` draws pylance 15's rows under lance15**: pylance 15 rewrote `maybe_sample` (strata
  sampled in proportion to their size, coalesced takes, Floyd's draw for a small `n`, batches of exactly
  `batch_size` when filtered, a `ValueError` for a negative `n`), seeds the fragment and batch shuffles
  with `seed + epoch`, skips shard-scan batches shorter than the world size, and checks
  `ShardedFixedBatchSampler`'s arguments (`len()` counts only the rank's own batches). The same seed
  therefore gives other rows than under lance12, which keeps pylance 12's sampler unchanged.
- **Session sizes and argument errors follow the profile**: under lance15 a Session's struct overhead is
  160 bytes (pylance 15's, 152 under lance12), and the TypeErrors for a wrong argument type (a `Session`
  budget, a `BFloat16` value or `from_bytes`) drop pylance 12's leading `argument 'name': `, as pylance 15
  words them.
  A full-text query's integer fields (`fuzziness`, `max_expansions`, `prefix_length`) read
  `<message>\nwhile processing '<field>'` under lance15, as pylance 15's do.

## Lance 15's English stop words under the lance15 profile

- **Full-text search drops Lance 15's English stop words under lance15**: lance-tokenizer 15 ships its own
  list, which keeps negations and contraction fragments (`not`, `no`, `nor`, `don`, `t`, `s`, ...: 49 words
  fewer). `tokenize` and a new FTS index follow the profile; lance12 keeps the `stop-words` crate's list.
  `tools/fts_stop_words.py` writes the table from the published crate (`--check` compares).

## ZoneMap version 1 and Lance 15's NaN order under the lance15 profile

- **A new ZoneMap index is version 1 under lance15**, as Lance 15 writes it: a `negative_nan_count` column
  and bounds without NaNs. Lance 12 refuses version 1, so the lance12 profile (the default) still writes
  version 0. `ScalarIndexOptions::zonemap_index_version` picks one explicitly. Optimize upgrades a version 0
  segment under lance15, as pylance 15 does, and keeps a version 1 segment version 1 under either profile.
- **Every NaN sorts above +inf in a filter under lance15**, whatever its sign bit, as Lance 15 answers by
  scan and through every scalar index; Lance 12 (and the lance12 profile) puts a negative NaN below -inf.

## Lance 15's projection typing under the lance15 profile

- **`timestamp - timestamp` is a duration in the finer unit** (Lance 15's DataFusion keeps every digit);
  Lance 12 used the coarser one.
- **In `col op (expr)` only a literal-only right side takes the column's type**, as Lance 15's `resolve_expr`
  does; other literals keep DataFusion's types (`dec + i32 * 2` is decimal(23, 2), not (22, 2)).
- **A decimal column compared with a fractional literal is answered by exact value** (`v > 2.545`,
  `v IN (2.5)`, `v BETWEEN 1.005 AND 2`): the literal is read as the decimal it was written as, as Lance 15's
  planner does, where Lance 12 refused it. Lance 15's other numeric lowerings (integer columns against
  out-of-range or fractional literals, the plans they print) are not ported yet.

## Lance 15's IVF_RQ dot estimator under the lance15 profile

- **Under `lance15` an IVF_RQ search with the dot metric scores rows as Lance 15 does.** Lance 15 scales a
  row's stored add factor by the projection of the query onto the partition's centroid
  (alpha = q.c / ||c||^2: alpha * (A - 1) + 1 - q.c, where Lance 12 adds A - q.c), and bounds its error by
  ||q - alpha c||. Distances for the same row differed slightly, and so did rows near the cut. L2 and
  cosine, and the default `lance12` profile, are unchanged.

## Lance 15's JSON index details (`target_data_type`)

- **nanolance describes the JSON indexes pylance 15 builds.** Lance 15 records the type a JSON index's values
  were decoded to (JsonIndexDetails field 3, with `target_index_version`, field 4); `describe_indices`
  refused those details ("unexpected protobuf field"). Queries through such an index already worked.
- **`optimize_indices` keeps a recorded type**: the segment it adds decodes the new rows to it, rather than
  inferring a type from the rows it covers (which, once a row is deleted, could be Int64 on a Float64 path).
  Details that record no type (pylance 12's, nanolance's so far) are rebuilt as they were: a guess is never
  recorded. New `ScalarIndexOptions` fields: `json_target_data_type`, `json_target_index_version`,
  `json_record_type`.
- **Under the `lance15` profile** a new JSON index records its type and target_index_version 0, as Lance 15
  does, `describe_indices` shows `target_data_type`, and an array or object path is refused ("only scalar
  values are supported") with Lance 15's message. Lance 12 ignores both fields; the default `lance12`
  profile writes the details as before.

## Lance 15's HNSW beam under the lance15 profile

- **Under `lance15` an HNSW search without `ef` uses a beam of at least 256**, as Lance 15 does (lance-index's
  `DEFAULT_MIN_EF`); Lance 12, and the default `lance12` profile, use 1.5 times the candidates kept.

## Compatibility profile; Lance 15's vector probe budget (phase 1 of notes/LANCE_CATCHUP_PLAN.md)

- **New: `nano_lance::set_lance_compat` / `nanolance.set_compat("lance12" | "lance15")`**, and the environment
  variable `NANOLANCE_COMPAT` (`compat.hpp`): the Lance release nanolance behaves as where releases differ in
  behaviour, not in format. The default stays `lance12`; nothing changes unless it is set. `NearestQuery`
  gains a `compat` field, taken from the setting when the query is made.
- **Under `lance15` a vector search without `nprobes` probes as Lance 15 does.** Lance 15 applies its calibrated
  probe budget to every IVF index type and to dot (at least 56 partitions at k = 1), and to k up to 100000;
  Lance 12 only to IVF_FLAT under L2 and cosine with k <= 100. nanolance answered as pylance 12 where
  pylance 15 searched more partitions: different tail rows, and for dot different nearest rows.

## Lance 15 row-address indexes (phase 1 of notes/LANCE_CATCHUP_PLAN.md)

- **nanolance answers correctly through the scalar indexes pylance 15 builds on a stable-row-id dataset.**
  From Lance 15 a BTree or Bitmap segment at index_version 1 (LabelList 2, NGram 1) holds row addresses,
  not row ids. nanolance translated them as ids, which gives wrong answers once a compaction has moved rows:
  `id = 150` found nothing, and `c = 'c1'` counted 0 rows of 113.
- **nanolance writes such datasets** (append, delete, update, compaction, optimize). It refused them, since
  pylance 15 sets writer flag ROW_ADDR_INDICES (1 << 18) on them; nanolance now sets or clears the flag
  from the indices each commit keeps, as Lance does, and `optimize_indices` does not give the row-id segment
  it rebuilds the address-domain version of the one it replaced.

## Lance 15 zone maps (phase 1 of notes/LANCE_CATCHUP_PLAN.md)

- **nanolance reads the ZoneMap index pylance 15 writes** (version 1: a `negative_nan_count` column, and min
  and max that leave NaNs out). It failed with `zonemap.lance is not min, max, ...`. A zone holding NaNs is
  always kept, since NaN sorts above every number and version 1's bounds do not show it.
- **`optimize_indices` no longer labels a rebuilt zone map with a version nanolance did not write.** It kept
  the replaced segment's version 1 on its version 0 file, and pylance 15 then refused the index as corrupt.

## Lance 15 interoperability (phase 0 of notes/LANCE_CATCHUP_PLAN.md)

- **A dataset pylance 15 indexed stays readable by pylance 15 after nanolance writes to it.** pylance 15
  stores the inline transaction's position in manifest field 23; nanolance carried that field into its own
  manifests, where it pointed at the wrong bytes, and pylance 15 panicked opening them (`range end index ...
  out of range`). nanolance now reads field 23 as that position (so `get_transactions()` finds a pylance 15
  transaction without its `.txn` file) and never copies it.
- **nanolance writes its fragment reuse index as index_version 0**, as Lance does. It wrote 3, which pylance
  15 refuses (`FRI index_version 3 is unsupported`) on every read of the dataset. Datasets already written
  that way are relabelled 0 by their next nanolance commit (the layout is the same); nanolance still reads
  both. A fragment reuse index of a version nanolance does not know (Lance 15's tagged version 1) is refused
  by name rather than misread or extended.
- **Backward-compatibility corpus:** `bindings/python/tests/compat_corpus/` holds datasets written by
  pylance 12.0.0, pylance 15.0.0 and nanolance 0.2.0; `test_compat_corpus.py` checks, on every build, that
  nanolance reads each to the rows its writer recorded, changes a copy, and that pylance (12 and 15 in CI)
  reopens the copy and agrees. `tools/compat_corpus.py` adds a directory per new release.

## merge_insert integrity, FTS options, zero retention

- **A merge_insert source without a key column is refused** (`ValueError: ... no key column '<key>'`) before
  anything is written, from `nanolance.lancedb` as from `nanolance.lance`; so is a list of rows where a later
  row lacks a key. Before, the lancedb wrapper filled the key with nulls, inserted rows with null keys and,
  with `when_not_matched_by_source_delete`, deleted every existing row. A source with the key column and no
  rows is still a real (empty) source: a sync with it deletes every row, as LanceDB's does.
- **`nanolance.lancedb` merge_insert keeps the columns a source leaves out** (as LanceDB does). Before, they
  were overwritten with nulls on every matched row. An explicit null still clears a value.
- **A key of a type with no encoding (dictionary, map, union, interval, null) is refused**: `merge insert: key
  column '<key>' is of a type nanolance cannot match on`. List, fixed-size list and struct keys are now compared
  by value; before, distinct ones could match each other.
- **A partial-schema merge that loses a commit race is made again from the latest version**, so it no longer
  writes the values it read from the older version back over the concurrent change. `MergeInsertSpec` has a
  new member, `rerun_on_conflict` (default true: unchanged for C++ callers).
- **`Table.optimize(cleanup_older_than=timedelta(0))` removes every old version**, as LanceDB does. Before, a
  zero (falsy) value fell back to the 7-day default and kept them. Only `None` means the default now.
- **A partial-schema merge whose source row matches several dataset rows updates all of them**, each keeping
  its own values in the columns the source leaves out, as Lance does (rewrite_columns mode too). Before, it was
  refused ("a source row matches more than one row of the dataset"). `MergeInsertSpec` has a new member,
  `address_column`, that this uses: each source row names the dataset row it replaces.
- **`conflict_retries`, `retry_timeout` and LanceDB's merge `timeout` are obeyed.** They were accepted and
  ignored (a merge always retried up to 20 times, with no time limit). Now, as in Lance: at most
  `conflict_retries` re-runs after a commit conflict (default 10; 0 fails on the first), none started once
  `retry_timeout` (default 30 s) has passed, both failing with `OSError: Too many concurrent writers. ...`;
  `merge_insert(...).execute(data, timeout=...)` in `nanolance.lancedb` raises `RuntimeError: merge insert
  timed out` when the merge is still running at the limit, first attempt included, and writes nothing.
  C++: `MergeInsertSpec::conflict_retries`, `retry_timeout`, `deadline`, and `MergeInsertStats::attempts`.
  `use_index` is recorded and shown by `explain_plan(verbose=True)`: nanolance's merge reads no index, so
  it is the full scan `use_index(False)` asks for either way.
- **Large upserts on an integer key are about 3x faster.** A merge built a key string for every dataset row
  to compare it with the source's; with one integer-valued key column it now tests the value first and builds
  the string only for the rows a source key may match. A 100k-row upsert into 2M rows: 315 ms to 95 ms (full
  schema; pylance 69 ms), 358 ms to 155 ms (partial schema; pylance 226 ms); a 3-row one: 49 ms to 19 ms.
  New work counter `merge_keys_encoded` (`work_stats.hpp`, `NanoLanceWorkStats`, `_work_stats()`).
- **`to_batches` / `to_reader` stream a plain scan**, in `nanolance.lance` (dataset and scanner) and in
  `nanolance.lancedb` queries (sync `to_batches`, async `to_batches` and `output_schema`): batches are decoded
  as they are read, not after the whole result. A search, an ordering, a row-id filter, computed columns,
  `batch_size_bytes` and the other shapes that need the whole result are still read whole first.
- `create_fts_index` with LanceDB's `ngram_min_length` / `ngram_max_length` (defaults included) now builds:
  they are passed to Lance as `min_ngram_length` / `max_ngram_length`. Before, every call was refused.

## merge_insert with repeated keys

- **A dataset row that two source rows would update or delete is refused**, as Lance refuses it:
  `Invalid user input: Ambiguous merge inserts are prohibited: multiple source rows match the same
  target row on (<key>) ...` (`OSError` from Python). Before, every such source row was written; on a
  table with stable row ids the result could not be read. Source rows that change nothing (no
  `when_matched`, or an UPDATE_IF condition that holds for at most one of them) are still fine.
- **One source row matching several dataset rows now updates or deletes all of them**, a copy of the
  source row replacing each (keeping its row id), as Lance does. Before, only the last match changed and
  the others stayed. A merge whose source lacks some of the dataset's columns does this too now, each
  matched row keeping its own values in the columns the source leaves out (see the section above).

## Header and target rename

- **Public headers moved to `include/nanolance/`** (was `include/nano_lance_writer/`). Update every
  include: `#include "nanolance/nano_lance_writer.h"`, `#include "nanolance/nano_lance_reader.h"`, etc.
- **CMake targets are `nanolance`, `nanolance_reader`, `nanolance_proto`** plus the alias
  `nanolance::nanolance`. The old `nano_lance_writer` / `nano_lance_reader` / `nano_lance_proto_minimal`
  target aliases were removed. Link `nanolance` for writing; `nanolance_reader` alone if you only fetch
  external blobs.
- The C ABI symbol names are unchanged (`nano_lance_writer_*`, `nano_lance_*`). Only the header path
  and CMake target names changed.
