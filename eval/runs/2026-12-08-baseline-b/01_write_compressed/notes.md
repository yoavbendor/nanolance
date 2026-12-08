Relied on: AGENTS.md (sections 2, 3), include/nanolance/writer.hpp, nano_lance_writer.h.
Unclear: whether write_batch takes ownership of / releases batch+schema (docs do not say; I assumed it does not).
Unclear: whether close() returns false on prior error, and whether it is required after commit (destructor closes anyway).
README says compression adds zstd only for high-cardinality strings; constant/RLE/dictionary are on by default, so very repetitive text may be small either way.
