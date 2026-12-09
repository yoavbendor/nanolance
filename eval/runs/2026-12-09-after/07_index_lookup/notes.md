Relied on: docs/RECIPES.md (Index a column, scan sections), include/nanolance/scalar_index.hpp, tests/recipes.cpp (int64_column helper).
Unclear: RECIPES shows `{}` for options but the doc doesn't say the header for LanceScanRequest in that section (found via includes list). No string-column reader helper in docs (only int64_column), had to adapt it with ArrowArrayViewGetStringUnsafe.
Not verified: whether the scan path with filter returns zero batches vs empty batch when no match (handled both).
