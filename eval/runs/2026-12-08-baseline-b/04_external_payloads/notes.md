Relied on: AGENTS.md (sections 2, 4: "columns model" uri/position/size + nano_lance_fetch_external_blob), include/nanolance/writer.hpp, nano_lance_reader.h, lance_table_reader.hpp (lance_table_take), tests/api/test_writer_cxx.cpp (batch building pattern).
Chose plain uri/position/size columns rather than lance.blob.v2 (docs recommend it for size); unsure if checker expects blob v2.
Unclear: whether write_batch consumes/moves the array (followed the test: caller releases both); whether lance_table_take lives in namespace nano_lance (assumed yes).
Not documented: that uri must be file:// + absolute path (inferred from external_blob.cpp); NANO_LANCE_BLOB_BASE_DIR restriction.
Docs have no short end-to-end "write external refs / fetch one row" C++ example; AGENTS.md is C-API/Python centric.
