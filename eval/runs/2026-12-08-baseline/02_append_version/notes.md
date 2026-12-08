Relied on: AGENTS.md section 2, README C/C++ write snippets, include/nanolance/writer.hpp, nano_lance_writer.h, src/api/lance_c.cpp (to learn write_batch does not consume the array; caller releases).
Unclear: docs never state whether write_batch takes ownership of the ArrowArray (I inferred "no" from lance_c.cpp).
Unclear: whether Writer::close() returns false on already-closed or after failure; no README example of create-then-append across two writers.
Missing: no doc line saying each commit = one dataset version (only seen in max_pending_bytes comment).
