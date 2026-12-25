# Gotchas

What trips people (and AI assistants) up, most common first. Each has the fix.

**The namespace is `nano_lance`; the headers and the CMake target are `nanolance`.**
`#include "nanolance/writer.hpp"`, `nano_lance::Writer`, `target_link_libraries(... nanolance::nanolance)`.

**You keep ownership of what you pass to `write_batch`.** It copies; release the `ArrowArray` and
`ArrowSchema` yourself afterwards, whether it succeeded or not. With `borrow_buffers = true` the
buffers must also stay valid until `commit()`.

**You own what a read returns.** Release every `ArrowArray` in the vector and the `ArrowSchema`, or
read into a `nano_lance::ReadResult`, which does it for you. Each batch is a *struct* array: the
columns are its `children`, in the dataset's schema order -- **not** the order of
`LanceScanRequest::columns`. Get a column by name: `result.int64_column("id", ids, error)` (also
`double_column`, `string_column`), or `schema.children[i]->name` by hand.

**A dataset is not always one batch.** A read returns one or more batches per fragment.
Loop over all of them.

**Searches return row addresses, not your ids.** `NearestResult::row_ids` and
`FtsSearchResult::row_ids` are `fragment << 32 | offset`. Map them back with
`lance_dataset_take_rows` (sorted ascending): [RECIPES.md](RECIPES.md#search-results-back-to-your-rows).
Don't rewrite the search as a loop over a full scan.

**`lance_dataset_take` and `lance_dataset_take_rows` differ.** `take` wants row positions (0-based
over the whole dataset); `take_rows` wants row addresses, ascending.

**Every commit is a version.** Create is version 1. Appends, deletes, updates, merge-inserts, new
columns, new indexes, compactions and restores each add one. Read an old one with
`LanceScanRequest::has_version = true` and `version`.

**Counting rows from metadata trusts the file.** `lance_table_count_rows` and `dataset_info` read the
manifest only. To validate a file you did not write, read every page (`lance_table_read_dataset`)
with `trusted_input = false`, the default.

**Fetch external payloads with `nano_lance_fetch_external_blob`,** not your own `fopen`: it checks
the path and the bounds. The `uri` is an absolute `file://` URI, `s3://`, or `http://`/`https://` (pylance 12.0.0 refuses these at write time, so a dataset that holds them is read by nanolance only). An http(s) object fetched whole (a 200, or a range that held all of it) is cached for the process (`NANOS3READER_HTTP_CACHE_MB`, 64 by default), so many passages of one page cost one download; a 200 to a range request is cut to the slice, never taken from byte 0. 429 and 503 are retried after Retry-After, waited for as long as the server asks up to `NANOS3READER_HTTP_MAX_WAIT` (600 s; a longer one fails at once and names the wait) (`NANOS3READER_HTTP_RETRIES`, 5), requests in flight are limited (`NANOS3READER_HTTP_MAX_CONNECTIONS`, 4), and public servers such as Wikipedia want a descriptive `NANOS3READER_HTTP_USER_AGENT`. The bytes are returned as they are, whatever the file type (a PDF is its PDF bytes). One exception: an HTML answer for a URL whose path names another kind of file (`.pdf`, `.png`, ...) is refused, since it is a login, consent or error page sent with 200; a URL with no extension or a page extension (`.html`, `.php`, ...) may be HTML. `NANOS3READER_HTTP_ALLOW_HTML=1` turns the check off. A `file://` object is read as the path holds it at each read: a file replaced or rewritten after a dataset was opened is read anew (each read checks its size, modification time and inode). The reader is nanos3reader's `HttpRangeSource`, so http(s) URIs are read in a build with nanos3reader (`-DNANOLANCE_ENABLE_S3=ON`; the Python package has it); any other build refuses them by name.

**Small files of references: plain columns, not the blob descriptor.** `uri` / `position` / `size`
as three columns cost about 3 bytes a row; the packed `lance.blob.v2` descriptor about 41
([USING.md](USING.md#data-model-small-files-of-references)).

**`compression = true` is zstd on top.** Structural encodings (bitpacking, constant, run-length,
dictionary, FSST for long strings) are on by default; `compression` adds zstd for high-cardinality
strings and byte-stream split + zstd for floats.

**IVF_PQ needs `num_sub_vectors`,** and it must divide the vector dimension. Set `num_partitions`
too: the default is small for small data.

**The schema is fixed by the first batch** of a write session; an append must match the dataset's.

**Memory while writing:** the writer holds rows until `commit()`. `max_pending_bytes` makes
`write_batch` commit a fragment whenever the buffered data reaches the budget (peak about 3–4x it).

**nanolance-only features** that pylance cannot read: the external-URI dictionary
(`blob_uri_dictionary`) and full-text indexes built with the multi-script settings.

**S3 credentials** are resolved as the AWS tools do (environment, profiles, `credential_process`,
ECS/EKS, IMDSv2), but not SSO or assume-role profiles: export their credentials first
([s3_reader_notes.md](s3_reader_notes.md)).
