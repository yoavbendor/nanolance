Relied on: docs/RECIPES.md (Full-text search, Search results back to your rows), docs/GOTCHAS.md, include/nanolance/fts_search.hpp, lance_table_reader.hpp.
- The recipe's ids_at helper uses an undefined int64_column(); I wrote my own column read from buffers[1] (offset handled).
- The recipe builds the query via JSON; I filled FtsQuery directly (Match, columns={"text"}); unclear if columns may be left empty.
- Unclear whether the default analyzer's stemming makes "word" match inflected forms (docs say stems); assumed index semantics are wanted.
- Not stated that struct batches from take_rows have no top-level offset; assumed 0.
