Relied on: docs/RECIPES.md and docs/USING.md (scan recipe + int64_column helper), include/nanolance/lance_table_reader.hpp.
Unclear: the filter's double-literal syntax (exponent, inf/nan) is not documented in the recipe; I used %.17g. Whether filter columns must be in the projection is not stated (I projected both). Batch order = stored order is implied, not stated.
