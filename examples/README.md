# Examples

Every program here builds with the library and runs as a test, so none of them can drift from the
API. Read one next to [docs/RECIPES.md](../docs/RECIPES.md): a recipe is the smallest code for one
call; an example is a whole task, with its data, its checks and the mistakes it avoids.

## Tasks (`tasks/`)

Short, self-checking programs, one task each. Each prints what it found and exits 0, or says what failed and exits 1.
Run them all with `ctest --test-dir build -L example --output-on-failure`.

| program | the task | shows |
|---|---|---|
| [filtered_read.cpp](tasks/filtered_read.cpp) | which sensors ran hot? | projection + SQL filter; results come in schema order, found by name |
| [versions.cpp](tasks/versions.cpp) | append, tag, a bad delete, roll back | time travel, tags, `restore` |
| [scalar_index.cpp](tasks/scalar_index.cpp) | look users up by id in 200k rows | BTREE index, same answer with and without it |
| [vector_search.cpp](tasks/vector_search.cpp) | nearest neighbours of an embedding | exact search, IVF_PQ index, recall check, addresses → rows |
| [full_text_search.cpp](tasks/full_text_search.cpp) | search support tickets | INVERTED index, BM25, stemming, addresses → rows |
| [external_payloads.cpp](tasks/external_payloads.cpp) | packets stored outside the table | uri / position / size columns, bounded fetch |
| [arrow_stream.cpp](tasks/arrow_stream.cpp) | copy a dataset without loading it | `ArrowArrayStream` out, streamed writes in |
| [untrusted_read.cpp](tasks/untrusted_read.cpp) | read a damaged download | the hardened reader reports corruption as an error |

`tasks/example.hpp` holds the few helpers they share: a scratch directory, `fail()`, and `ints` /
`strings`, which print the error of `nano_lance::ReadResult`'s column calls; reads go into a `ReadResult`,
which owns a read's schema and batches and gets a column by name.

## Larger programs

| directory | what |
|---|---|
| [layers/](layers/) | one program per library layer, from bytes to datasets |
| [ndjson2lance/](ndjson2lance/) | NDJSON to a Lance table |
| [pcapng2lance/](pcapng2lance/) | packet captures to a Lance table, with nanom |
| [fuselance/](fuselance/) | a FUSE file system over a dataset |
