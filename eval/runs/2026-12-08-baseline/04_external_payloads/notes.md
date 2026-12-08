Relied on: AGENTS.md (sections 2, 4 "columns model"), include/nanolance/nano_lance_reader.h, nano_lance_writer.h, tests/api/test_nano_lance_table_reader_c.cpp, examples/layers/api.cpp, tests/test_readme_quickstart.c.
Chose plain columns uri/position/size (AGENTS.md section 4 recommends over blob.v2); fetch done with std::ifstream, not nano_lance_fetch_external_blob.
Unclear: no C++ example of writing blob.v2 external rows end to end (build_blob_v2_external_array exists but how to wrap into a write_batch schema is not documented).
Unclear: whether nano_lance_fetch_external_blob has path restrictions (path_safety) for absolute file:// URIs; not verified.
Unclear: whether a zero-row dataset write is valid; not handled specially.
