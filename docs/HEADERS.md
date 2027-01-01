# Headers

Every header in `include/nanolance/`, by tier. `#include "nanolance/nanolance.hpp"` gives the whole
public C++ API at once.

- **public**: the API you build on. Documented in [USING.md](USING.md) and [RECIPES.md](RECIPES.md),
  pinned by `tests/api/api_surface.cpp`. A change is a breaking change and goes in the
  [changelog](https://github.com/yoavbendor/nanolance/blob/main/CHANGELOG.md).
- **extension**: building blocks the Python bindings, lance-c and the tools use: lower-level reads
  and writes, hand-built transactions, tokenizers, I/O backends. Usable, but they may change between
  versions.
- **internal**: the implementation, shared between layers of `src/`. Not for use outside nanolance.

`python3 tools/check_headers.py` fails when a header is missing from this table.

| header | tier | what |
|---|---|---|
| `nanolance.hpp` | public | the public C++ API in one include |
| `writer.hpp` | public | `nano_lance::Writer`: open, write_batch, commit; `WriteOptions` |
| `typed_writer.hpp` | public | a writer whose schema is a C++ struct type, checked at compile time |
| `lance_table_reader.hpp` | public | scan (columns, filter, version, range), take, take_rows, counts, schema |
| `read_result.hpp` | public | `ReadResult`: owns what a read returns; columns by name as integers, doubles or strings |
| `dataset.hpp` | public | versions, fragments, restore, configuration and metadata |
| `dataset_ops.hpp` | public | delete, update, merge-insert, add / drop / alter columns, compaction |
| `dataset_refs.hpp` | public | tags, branches, cleanup of old versions, clones, drop |
| `expr.hpp` | public | the SQL dialect of filters and computed values |
| `scalar_index.hpp` | public | BTREE, BITMAP, LABEL_LIST, ZONEMAP, BLOOMFILTER, NGRAM indexes; list and drop |
| `vector_search.hpp` | public | nearest neighbours; IVF_FLAT / PQ / SQ / RQ and HNSW vector indexes |
| `fts_search.hpp` | public | INVERTED full-text indexes and search |
| `object_store.hpp` | public | `s3://` connection settings |
| `compat.hpp` | public | the Lance release nanolance behaves as (`set_lance_compat`, `NANOLANCE_COMPAT`) |
| `parallel.hpp` | public | the thread count (`parallel::set_threads`) |
| `version.hpp` | public | `nanolance::library_version()` |
| `nano_lance_writer.h` | public | the C write API |
| `nano_lance_reader.h` | public | the C read API and `nano_lance_fetch_external_blob` |
| `dataset_transaction.hpp` | extension | transactions built by hand, as Lance's commit API takes them |
| `dataset_commit.hpp` | extension | the version a change is made from; commit retries |
| `dataset_stitcher.hpp` | extension | stitch many datasets into one without re-encoding |
| `index_optimize.hpp` | extension | bring indexes up to date after appends (Lance's optimize_indices) |
| `index_segments.hpp` | extension | indexes built a segment at a time |
| `mem_wal.hpp` | extension | Lance's MemWAL system index |
| `frag_reuse.hpp` | extension | Lance's fragment-reuse index after a deferred compaction |
| `fts_tokenizer.hpp` | extension | Lance's full-text analyzer, token for token |
| `fts_jieba.hpp` | extension | the jieba tokenizer (Chinese) |
| `fts_lindera.hpp` | extension | the lindera tokenizer (Japanese, Korean) |
| `byte_source.hpp` | extension | where a read's bytes come from: local file or a registered URI scheme |
| `byte_sink.hpp` | extension | where a write's bytes go |
| `lance_file_writer.hpp` | extension | one standalone Lance file (not a dataset) |
| `data_file_reader.hpp` | extension | one Lance data file: footer, columns, pages |
| `data_file_writer.hpp` | extension | schema metadata and global buffers of a data file |
| `manifest_reader.hpp` | extension | a dataset's manifests and version files |
| `manifest_writer.hpp` | extension | writing manifests; commit modes |
| `schema_mapper.hpp` | extension | Arrow schema to Lance fields and back |
| `arrow_slice.hpp` | extension | zero-copy slices of a record batch |
| `array_accessor.hpp` | extension | a field's Arrow array inside a batch, as a borrowed view |
| `blob_builder.hpp` | extension | building blob columns |
| `blob_v2_external.hpp` | extension | `lance.blob.v2` external references |
| `column_values.hpp` | extension | decoded column values, before Arrow assembly |
| `jsonb.hpp` | extension | JSON as Lance stores it (JSONB) |
| `path_safety.hpp` | extension | confines manifest-derived paths under the dataset |
| `read_safety.hpp` | extension | checked arithmetic and read limits of the hardened reader |
| `work_stats.hpp` | extension | counters of the work a call did (for tests; not stable) |
| `writer_internal.hpp` | internal | hooks into a staged writer for operations that commit themselves |
| `base_paths.hpp` | internal | Lance's base paths (data outside the dataset directory) |
| `blob_v2_layout.hpp` | internal | the packed blob v2 descriptor's byte layout |
| `bloom_filter.hpp` | internal | Parquet / Lance split-block bloom filter |
| `bool_bitpack.hpp` | internal | bool bit packing |
| `buffer_pool.hpp` | internal | reuse of large decoded buffers |
| `child_block.hpp` | internal | one block of values inside another encoding |
| `column_slice.hpp` | internal | trim a decoded column to a row range |
| `commit_backoff.hpp` | internal | retry timing for lost commit races |
| `deletion_vector.hpp` | internal | deletion files |
| `encodings_io.hpp` | internal | a data file's bytes as the page decoders see them |
| `fsst.hpp` | internal | FSST compression |
| `fsst_kernel.hpp` | internal | the AVX-512 FSST kernel's interface |
| `index_maintenance.hpp` | internal | keeping indexes across nanolance's commits |
| `index_search.hpp` | internal | answering a filter from scalar indexes |
| `lance_column_decoder.hpp` | internal | decode one physical column |
| `lance_v20_decoder.hpp` | internal | the Lance 2.0 file format decoder |
| `lz4_block.hpp` | internal | LZ4 block decompression |
| `overlays.hpp` | internal | data overlay files |
| `page_layout.hpp` | internal | the PageLayout protobuf, typed |
| `repdef.hpp` | internal | repetition and definition levels |
| `roaring_bitmap.hpp` | internal | 32-bit Roaring bitmaps |
| `row_ids.hpp` | internal | stable row id sequences |
| `sparse_layout.hpp` | internal | the sparse page layout (format 2.3) |
