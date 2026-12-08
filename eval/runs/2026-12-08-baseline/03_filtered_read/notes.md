Relied on: README.md (C++ section), include/nanolance/lance_table_reader.hpp (LanceScanRequest, lance_dataset_scan), src/expr/expr.cpp (number lexing), tests/scan/test_lance_table_reader.cpp (result handling/release).
Unclear: no doc says the result is a struct-typed batch whose children are the columns (learned from tests); ownership/release of batches only in test helpers.
Unclear: filter SQL grammar for doubles (exponent, negative, inf/nan) not documented in the README; I read the lexer.
README example omits include of nanoarrow and shows no result-reading code.
