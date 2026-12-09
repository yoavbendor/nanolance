Relied on: docs/RECIPES.md "Read a file you did not write" (tests/recipes.cpp#untrusted), include/nanolance/lance_table_reader.hpp.
Recipe was directly usable; the recipe omits the include line and the namespace, but recipes.cpp shows it.
Unclear: whether partial batches are freed on failure (header says out_batches empty, so fine).
Unclear: whether the reader can throw; I wrapped it in try/catch anyway.
