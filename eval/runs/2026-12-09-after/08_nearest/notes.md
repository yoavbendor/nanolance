Relied on: docs/RECIPES.md (Nearest neighbours, Search results back to rows), include/nanolance/vector_search.hpp, lance_table_reader.hpp, tests/recipes.cpp (int64_column).
Docs clear. Minor: recipe uses test helpers (ids_at, int64_column, child_index) not in the library, so I had to rewrite them; a public helper would help.
Unverified: whether use_index=false is exactly needed when no index exists (assumed fine).
