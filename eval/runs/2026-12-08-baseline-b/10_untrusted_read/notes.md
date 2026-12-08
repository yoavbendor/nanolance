Relied on: docs/SAFETY.md, include/nanolance/lance_table_reader.hpp (lance_dataset_scan, ownership rules), AGENTS.md.
Used lance_dataset_scan with a default LanceScanRequest and trusted_input=false; counted batch lengths.
Unclear: no single doc says "use this to read an untrusted dataset"; SAFETY.md describes defenses but not the entry point.
Unclear: whether a damaged dataset returns false for all cases (e.g. truncated page) vs. silently short data; assumed false.
Ownership of out_schema/out_batches on success is only stated via a cross-reference ("see lance_table_read_dataset").
