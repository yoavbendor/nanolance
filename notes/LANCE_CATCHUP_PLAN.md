# Catching up with Lance 13 → 17: survey and plan

Written 2027-01-01. nanolance is checked against **pylance 12.0.0**. Lance has shipped since:

| release | date | status |
|---|---|---|
| v13.0.0 | 07 Oct | stable |
| v14.0.0 – v14.0.3 | 26 Oct – 15 Nov | stable |
| **v15.0.0** | 30 Nov | **latest stable on PyPI** (lancedb 0.42.1 uses it) |
| v16.0.0-rc.4 | 29 Dec | release candidate |
| v17.0.0-beta.8 | 30 Dec | beta |

Sources:
- the GitHub release notes, v13.0.0 through v17.0.0-beta.8 (some beta pages not read, listed at the end);
- the format spec on lance.org (file versions, feature flags, encodings, indexes);
- **measurements made here**: pylance 15.0.0 and lancedb 0.42.1 installed next to nanolance, with datasets written by each engine and read by the other;
- nanolance's full pytest suite run with pylance 15 as the oracle;
- the spec-coverage rows in `src/*/README.md`.

The 16 and 17 betas are not on PyPI, so they were **not** measured. What this note says about them comes from the release notes only.

---

## 1. What we measured against pylance 15

### 1a. Cross-reading

| direction | result |
|---|---|
| pylance 15, default write (file format **2.2**), read by nanolance | ✅ all shapes read; filters agree |
| pylance 15 writing 2.1 / 2.2 / `stable` / stable row ids, read by nanolance | ✅ |
| pylance 15 writing `next` (file format **2.3**), read by nanolance | ❌ `unexpected encoding type '/lance.encodings23.PlanarLayout'` |
| nanolance write (plain, stable row ids, BTREE, IVF_PQ), read **and modified** by pylance 15 | ✅ |
| pylance 15 indexes a dataset, nanolance appends, pylance 15 reopens it | ❌ **pylance 15 panics**: `range end index … out of range` (manifest.rs:180). Any index type. **This affects users today.** |
| nanolance writing to a pylance-15 stable-row-id dataset with a scalar index | ⛔ refused, safely: writer flag `ROW_ADDR_INDICES` (1<<18) is unknown to nanolance |

**The panic (root cause found).**
- pylance 15 writes manifest **field 23** (`transaction_section`): a byte *offset* into the manifest file.
- nanolance already drops the offset fields it knows about (4, 6 and 21) when it writes a new manifest, because they point at bytes of the old file.
- Field 23 is new, so it lands in the carried-over unknown bytes.
- The stale offset then points into the new file, and pylance 15 reads a garbage length there.

The fix is small and contained in nanolance:
- strip field 23 the way field 21 is stripped;
- read field 23 as the inline transaction pylance 15 writes.

### 1b. nanolance's pytest suite with pylance 15 as the oracle

4,730 passed, **297 failed, 7 errors**. By cause:

| cause | tests | kind |
|---|---|---|
| Vector search answers differ from pylance's (IVF_RQ, multivector, HNSW, float16, IVF_PQ) | ~80 | **investigate**. Done behind the lance15 profile: the probe budget, HNSW's beam (ef >= 256), IVF_RQ's dot estimator (`test_ivf_rq.py` passes under pylance 15). Lance changed the search itself (adaptive probing, recall calibration, RQ kernels, index v4 in the row-address domain). Some of it may be nanolance misreading pylance-15-built indexes. |
| The manifest field-23 panic above | 21 | **bug in nanolance** (Phase 0) |
| Test oracle uses pylance-12 API that 15 removed (`VectorIndexReader`, `serialize_row_addrs`, `lance.dataset.Index`) | ~35 | test harness |
| Feature-flag tests expect pylance to refuse bits that pylance 15 now supports | 19 | test harness |
| MemWAL forms changed (incarnation directories, new fields) | 19 | MemWAL is experimental upstream: defer |
| FTS and ngram results or scores differ (BM25F, ngram regex, tokenizer changes) | ~22 | investigate, then port |
| JSON index `describe` (new `target_data_type`), JSON array/object index errors | ~14 | port |
| Vector search probe budget (Lance 15's calibrated Auto policy for every IVF index, dot included) | 18 | ✅ ported behind the `lance15` compatibility profile (`compat.hpp`, `nanolance.set_compat`) |
| HNSW default beam (`ef` at least 256) | 4 | ✅ behind the `lance15` profile |
| Decimal and float expression semantics (DataFusion upgrade) | 22 | port to match 15, behind the version profile |
| Test fixtures expect pages that pylance 12's writer made | 10 | test harness |
| **ZoneMap v1**: nanolance can't read pylance 15's `zonemap.lance` | 7 | **read gap** ✅ read; rebuilt segments labelled 0 |
| **Fragment-reuse index**: pylance 15 refuses the FRI version nanolance writes (`FRI index_version … unsupported`) | 3 | **write gap** |
| Cleanup policy, event log text, small APIs | ~10 | mixed |

---

## 2. What changed upstream that matters to nanolance

### 2a. Changes that affect data compatibility (must handle)

| change | Lance | impact on nanolance |
|---|---|---|
| Manifest field 23: inline transaction offset | 15 | panic above; read it, strip it |
| Writer flag `ROW_ADDR_INDICES` (1<<18): btree, bitmap, label list, json, ngram, rtree, minhash in the **row-address domain** | 14–15 | ✅ read as addresses, written, flag kept in step. (It was also a silent read bug: wrong answers after a pylance 15 compaction.) |
| FTS and vector indexes in the row-address domain; `FLAG_INDEX_MINOR_VERSIONS` (1<<25); v15 writers fenced from them | 16 | read them right, and carry them across commits |
| **Non-reusable field ids on at dataset creation** (writer flag 1<<15, `max_allocated_field_id`) | 16 default | **nanolance couldn't write any dataset pylance 16 creates.** Highest-priority item for Lance 16. |
| **Managed blobs on by default for new Blob v2 tables** (1<<14) | 16 default | such tables refused by nanolance |
| Small deletion vectors inline in the manifest (1<<19); explicit deletion-file paths (1<<21) | 15 | reader flags: refused today; not set by default in our probes |
| ZoneMap v1 statistics and write seeds (1<<16) | 15 | read v1 ✅ (write seeds not yet) |
| Tagged fragment-reuse history (FRI v1+) | 13–15 | write the version pylance 15 accepts |
| Vector index v4 (`_rowaddr`), v5 (IVF_RQ with PCA), IVF_HNSW_RQ | 14–16 | read v4; v5 and HNSW_RQ later |
| JSON index `target_data_type` | 14 | ✅ read; kept by `optimize_indices`; written under the lance15 profile; array/object paths refused under it |
| Transaction V2 (action based) | 15 (wire format) | decode, so conflict checks against concurrent Lance 15/16 writers stay right |
| **File format 2.3 stabilised** (#12246): planar layout; MonotonicDelta, Range, AxisDelta, ALP, Pcodec, IntegerBitpacking, 128-bit bitpacking; decimal32/64 | 16 rc | today nanolance reads only 2.3's sparse layout. Lance 15 still writes 2.2 by default; 16's default is **not stated** in the notes. |
| Compaction index remap default is now "compact" | 16 | conflict and remap rules |

### 2b. Performance work worth copying (ranked by fit to nanolance)

1. **MiniBlock range decode and O(1) bitpacked take** (#10909); `decompress_range` for FSST, ByteStreamSplit and PackedStruct (#12802). Take and random access are nanolance's hot paths.
2. **SIMD bitpacking with AVX2/AVX-512 runtime dispatch** (#10967). Today nanolance gets AVX2 only through the compile-wide `-DNANOLANCE_ENABLE_AVX2`, which sets the minimum CPU for the whole library; runtime dispatch avoids that trade-off. This needs a new measurement: a scoped dispatch tried here before blocked inlining.
3. **Merge insert joined through a key index** (IndexJoin, #14357 / #14443) and merge pruning (#10043). This closes the rest of the large-upsert gap (95 ms vs 69 ms).
4. Open only the data files that hold projected fields (#10178); fragment pruning before metadata reads (#11719); `count_rows()` from manifest sums (#10016).
5. ORDER BY … LIMIT served from a single-column B-tree (#11124); B-tree ordered scans (#10346).
6. FTS: WAND/MaxScore, posting decoding, doc-id range pruning (#11972–#11978, #14366, #14500).

### 2c. New features (adopt when a downstream project asks)

- **Indexes:** BM25F `combined_fields` FTS; MinHash LSH; FM index; RTree (moved to lance-geo); IVF_HNSW_RQ; WARP multivector; ngram regex queries; list-element scalar index.
- **Maintenance:** version retention policies and `expire_versions`; keyed append dedupe; `migrate_to_stable_row_ids`; commit messages on every operation.
- **Python surface:** `LanceScanner.take()`; SQL parameter binding; a session read-memory limit.

### 2d. Defer or skip

- **Defer:** MemWAL (marked experimental); data overlays (unstable); clustering metadata.
- **Skip:** the fragment tree (the spec lists its flag as reserved); writing Pcodec (a large port for one codec: read it first, write it only on demand).

---

## 3. Compatibility design: how projects upgrade at their own pace

1. **Everything nanolance reads today, it keeps reading.** No reader feature is removed. Unknown flags keep failing safely with Lance's message.

2. **The default output stays "Lance 12 compatible".** A new nanolance release writes what it writes today: file format 2.2, no new flags, transaction V1. A project can update the nanolance library and gain the new *reading* abilities without its datasets changing for older readers.

3. **Write profiles, opted into per writer or per dataset.** The name is to be decided (`compat="lance12" | "lance15" | "lance16"`, C++ `WriteProfile`, environment variable `NANOLANCE_COMPAT`). A profile selects:
   - the file format version;
   - which feature flags may be set (non-reusable field ids, managed blobs, inline deletions);
   - transaction V1 or V2;
   - the index domains (row ids or row addresses).

   A dataset already carrying a newer feature is written with it kept, as Lance does. The profile decides only what nanolance *introduces*.

4. **A compatibility report tool:** `nanolance.compat_report(path)` and a CLI command. It reads a dataset's flags, file versions and index versions, and prints the oldest Lance / pylance / nanolance able to read it and to write it. Downstream projects check it before they switch profile.

5. **Default changes only in a major release.** The default moves to the Lance 15 (then 16) profile only after the downstream projects (docmem, nanowire, nanocraft, …) have run on it, and the change gets a `CHANGELOG.md` breaking entry.

6. **A CI matrix over pylance versions.** The pytest interop suite runs against pylance 12.0.0 **and** the newest stable (15.0.0 now, 16.x when final), with version-aware expectations (a `lance_version()` helper in `tests/support.py`). Newer-oracle runs start nightly and move onto PRs once green. pylance 12 stays in the matrix while any downstream project pins it.

---

## 4. Phases, effort and benefit

Effort is focused working time as on the recent PRs here, with the usual test and CI loop. Calendar time is longer, about 1.5x, for CI waits and review.

| # | phase | what | effort | benefit |
|---|---|---|---|---|
| **0** ✅ | **Safety hotfix** (done: field 23, FRI version 0 plus relabel on commit, the compat corpus, a pylance 15 CI step) | Field 23 stripped and read (fixes the pylance 15 panic); FRI written at the version 15 accepts; tests that reproduce both | **0.5–1 day** | **high**: stops nanolance producing datasets pylance 15 cannot open |
| **1** | **Interop with pylance 15 defaults** | pylance-15 CI job (nightly); version-aware oracles for the ~85 harness failures; ZoneMap v1 read; JSON `target_data_type`; `ROW_ADDR_INDICES` with row-address-domain scalar indexes (read, carry across commits, write); vector index v4 read; triage the ~80 vector and ~22 FTS/ngram differences into "nanolance misreads" (fix) and "Lance changed its algorithm" (port behind the lance15 profile, or document); decimal expression semantics | **2–3 weeks** | **high**: anyone on pylance/lancedb 15 can share datasets with nanolance both ways |
| **2** | **Ready for Lance 16** (start when 16.0.0 is final) | Non-reusable field ids (1<<15) read and write; managed blobs (1<<14) read, then write; FTS and vector row-address domain; index minor versions; Transaction V2 decode for conflict checks; inline deletions and deletion-file paths (1<<19, 1<<21); compaction remap "compact" | **2–3 weeks** | **high** if downstream projects will use pylance 16: without it nanolance cannot write datasets pylance 16 creates |
| **3** | **File format 2.3 read** | Planar layout (dense structure, value planes); MonotonicDelta, Range, AxisDelta, IntegerBitpacking, 128-bit bitpacking, ALP, decimal32/64; Pcodec last (a C++ port of the `pco` codec); fuzzing, the Rust encoding suite, and the 27-type matrix for 2.3 | **3–4 weeks** (+1–2 for Pcodec) | **needed before Lance makes 2.3 its default**; until then only for datasets that pin `next` or `2.3` |
| **4** | **Profiles and tooling** | Write profiles (§3); `compat_report`; docs (`docs/COMPATIBILITY.md`); the default switch in a later major release | **1 week** | lets projects upgrade independently |
| **5** | **Performance borrowings** | §2b, 1–3 first: range decode and O(1) bitpacked take, runtime SIMD dispatch (measured first), merge through a key index; each with a `test_work_guards.py` counter and the benchmark matrix | **1–2 weeks** for the first three | medium to high: take and upsert speed |
| **6** | **2.3 write, opt-in** | ALP and AxisDelta first (float and tensor size wins); planar pages | 2–3 weeks | medium: smaller files once 2.3 is stable everywhere |
| **7** | **Features on demand** | §2c, each driven by a downstream request | per feature | varies |

**Phase 1 status (2027-01-01).** Done behind the lance15 profile or fixed for both: ZoneMap v1, row-address
indexes and flag 1<<18, the probe budget, HNSW's beam, IVF_RQ's dot estimator, JSON `target_data_type`, the
file_audit fields, projection typing (timestamp differences, literal resolution), and the harness (moved
classes, version-aware oracles). Since then, behind the profile: ZoneMap NaN order, the English stop words,
the samplers, Session size and argument errors, the optimize delta segments, IVF_RQ and Hamming's stop after
the first pass on a small prefilter, and full-text search (corpus statistics, the fuzzy vocabulary shared with
unindexed rows, ngram AND, the code tokenizer's document length, Jieba phrase positions): every FTS test
passes under pylance 15 and runs in its CI step. Found while triaging, and left for their own changes:
- **Lance 15's `numeric_coercion`** (lance-datafusion, ~1,400 lines): an integer or decimal column compared
  with a float literal by exact value (`dec > 2.5` is refused by Lance 12 and answered by 15). Measured
  2027-01-02 under lance15: nanolance's answers equal pylance 15's on 25 such filters (integer, unsigned and
  decimal columns against float, out-of-range and fractional operands, IN and BETWEEN, explicit casts to
  float); only the plan text differs (below).
- **Flag 1<<13** (reader and writer, with 1<<7) makes `IndexMetadata.fields` and `covering_fields`
  independent: Lance 15 commits covering fields that Lance 12 refuses (`test_c12_*`). Reading: done under
  both profiles (`test_covering_fields.py`; corpus `pylance-15.0.0/covering_index*`). Writing: done (2027-01-02), under
  either profile, as Lance 15 writes it: flags 7 and 13 derived on each commit, each index in the layout they
  name, keyed and carried columns both dependencies, and under lance15 compaction and optimize leaving a
  covered index alone (`test_covering_fields.py`: 42 write cases on both layouts, 7 transitions, 5 lance12
  commits, all equal to pylance's; `test_c12_*` pass under pylance 15). Open: nanolance uses an index for a
  column only when the index has that one field, so an index in the suffix layout (`fields = [key,
  carried...]`) is not used; the rows are right, the scan is slower.
- Smaller: pylance 15's bf16 errors, decimal ZoneMap files (NGram's case-fold tables: done).

**Census, 2027-01-02** (whole suite under pylance 15, after WARP): 6 failures of 5,887. Covering fields
`test_c12_*` (2, writing; above), `test_index_preservation.py` (2: the test counted only pylance 15's last
listed segment; fixed), the JSON float `<` plan (numeric_coercion, above) and the multivector IVF_PQ build's
recall. WARP over IVF_RQ also picked different candidates under a non-empty segment pre-filter, about one run in three; fixed. On that: the search gives the
same recall as pylance 15's on every index; on flattened single vectors nanolance's build equals pylance's
(0.870 against 0.869); given pylance's own IVF centroids it scores 0.839 against that run's pylance 0.836. So
what is left, about 0.01-0.03, is the IVF k-means on a multivector sample (pylance's 8-seed mean moves by
0.02 between runs).

**Census, 2027-01-01** (whole pytest suite under pylance 15, after the FTS work): 82 failures, from 297 at the
start of phase 1. Fixed since, behind the profile: `fast_search` adds no `_rowid`, the row version columns
need stable row ids, Bitmap's TypeError, and two tests that pinned pylance 12 bugs pylance 15 fixed. Open:
- **MemWAL** (19): done under lance15 for the index the census tests: Lance 15's `maintain_all_indexes` and
  `dir_id` fields, maintain-all initialization, the refusal wording (`test_mem_wal.py`). Still not implemented
  under either profile: MemWAL's writers, memtables and LSM scans.
- **Multivector** (28): Lance 15 replaced XTR with WARP (`io/exec/knn/warp.rs`, `refine.rs`, ~2,400 lines).
  Done under lance15: WARP search over cosine indexes with a FLAT sub-index (XTR stays for HNSW, as in
  Lance 15), and a uint8 multivector query cast to bytes. Open: on the same index nanolance's results equal
  pylance 15's, but nanolance's multivector IVF_PQ *build* recalls about 0.03 below pylance 15's under WARP
  (8 seeds: 0.827 against 0.858; 0.004 apart under XTR). Measured since: the PQ is not it (given pylance's
  IVF centroids the recalls agree), so it is the IVF k-means on a multivector sample (census 2027-01-02 above;
  `test_nanolance_ivf_pq_recall_within_pylance`, left out of the pylance 15 CI step). A fractional value in
  a uint8 query is refused where pylance 15 truncates it.
- **Vector build policy** (~6): a whole-table build trains at most `vectors / sample_rate` partitions (with
  a codebook) or `vectors` (without), warning instead of refusing (`supported_num_partitions`); a build
  without enough rows for the PQ codebook, or with `train=False`, records an empty index that trains when
  rows arrive (`create.rs` `should_train_index`). Also `test_index_preservation` (what optimize reindexes).
  Done: nanolance describes, searches and optimize-trains an untrained index pylance 15 wrote (compat corpus
  `untrained_vector_index`), reads every vector index's details from the manifest, and under lance15 records
  the partition size a count gave. Writing untrained indexes and the partition cap under lance15: done (`test_vector_build_policy.py`).
- **IVF_PQ L2** (2): done. Lance 15 sums 4-bit PQ rows exactly where Lance 12 used a u8-quantized table; nanolance does as the profile says (`test_vector_search.py`, now in the pylance 15 CI step).
- **HNSW** (3): done under lance15: Lance 15's search past deletions (`search_past_deletions`: an unmasked search on a beam widened by the sampled deleted share); `test_hnsw.py` passes in full.
- **delta** (1): done under lance15 (`test_delta_matrix.py`: 128 of 128 cases equal pylance 15's). Open, under
  lance12: 22 of the 128 cases differ from pylance 12 (`compared_against=0`, a version past the latest, a reversed
  range's deleted row ids); the test reports them as expected failures and fails once one is fixed.
- **Legacy blob columns** (1): done under lance15, stored as Blob v2 on every write path (`test_legacy_blob_promotion.py`).
  Open, under lance12: pylance 12's add_columns and fragment writes store a legacy blob at 2.2 where nanolance
  refuses it, and its refusal names a nested field's full path (`b.x`); reported there as expected failures.
  An append of a legacy blob to a 2.1 dataset is refused (nanolance writes 2.2 files; Lance keeps it legacy at 2.1).
- Cleanup with `delete_unverified`: done under lance15 (Lance 15's verdicts and listing; `test_version_housekeeping.py`).
- Transactions' new fields, `merge` duplicate keys, `DataFile(file_metadata_size_bytes=)`: done (`test_small_apis.py`).
- SQL projection errors (system columns in expressions), append progress events: done (`test_sql_surface.py`, `test_progress.py`).
- NGRAM case fold: done under lance15 (seven characters of a later Unicode; `test_ngram_json_index.py`).
- The JSON float `<` plan: pylance 15 prints its float rewrite (`AND(j < 2, j >= -inf)`, `IN [-0,0]`,
  `NOT(d = 2)`); nanolance's answers are the same, with NaNs of both signs and both zeros
  (`test_float_btree_answers_equal_pylance_with_nans_and_zeros`), and its plan prints the comparison as written.
  The test pins each engine's plan text (`test_ngram_json_index.py`, now whole in the pylance 15 CI step).

**Recommended core: phases 0 + 1 + 2 + 4**, about **6–8 weeks** of focused work. Phase 3 follows as soon as Lance 16's default file version is known; if 16 defaults to 2.3, phase 3 moves ahead of phase 2's blob work. Phases 5–7 can interleave, one per PR.

**Cost to CI:** one more pytest job per extra pylance version (about 4 minutes on 4 workers). Nightly at first.

---

## 5. Risks and unknowns

- **Lance 16's default write format.** The release notes don't say. If it is 2.3, datasets written by pylance 16 with default options become unreadable to nanolance until phase 3. This is the biggest schedule risk, so track the 16.0.0 final release notes.
- **The vector search differences** (~80 tests) may hide nanolance read bugs on pylance-15-built indexes. Triage them early in phase 1.
- **Beta churn.** The 17.0 betas change merge_insert (IndexJoin) and FTS internals weekly. Follow finals, not betas. Betas weren't installable from PyPI here; add a beta CI job only if their wheels are reachable.
- **Spec inconsistencies.** The flag table lists bits 12, 22, 24 and 25 as flags while the text calls them reserved, and bit 23 is marked both required and reserved. Resolve each against the Rust source and real bytes, as AGENTS.md §7 asks.
- **Pcodec** is the one large external algorithm. Defer writing it; a read port is still needed once 2.3 is common.

---

## 6. Not covered by this survey

- Release pages not read in full: v16.0.0-beta.1–8 and beta.12–18, rc.2, rc.3, v17.0.0-beta.2–6, and the tails of v14.0.0 and v15.0.0.
- Spec pages not read: the frag_reuse and mem_wal system-index pages; the scalar-index pages other than BTree and FTS; the blob, clustering and table-config pages.
- Each phase starts by reading the Rust source for its items (`protos/*.proto`, `rust/lance-encoding`, `rust/lance-table`) and checking real pylance output bytes.
