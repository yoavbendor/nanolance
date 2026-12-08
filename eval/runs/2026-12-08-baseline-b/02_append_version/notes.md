Relied on: AGENTS.md (sections 1-2), include/nanolance/writer.hpp, nano_lance_writer.h.
Unclear: docs never say whether write_batch consumes/moves the caller's ArrowArray (I assumed it copies and the caller still releases).
Unclear: whether close() returns true on success (assumed); no worked create-then-append example in README/getting-started.
