Relied on: include/nanolance/dataset_ops.hpp (dataset_delete signature), include/nanolance/expr.hpp (SQL dialect, % supported), README.md.
Unclear: README only shows the Python ds.delete; no C++ delete example. Whether dataset_delete returns false on zero matches is undocumented. Negative ids with % assumed truncating (-2 % 2 = 0).
