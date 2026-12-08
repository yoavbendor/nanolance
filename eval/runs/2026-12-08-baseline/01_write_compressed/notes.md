Relied on: AGENTS.md (sections 2, 3), include/nanolance/writer.hpp, nano_lance_writer.h, README quick example.
- Docs never state who owns batch/schema after write_batch (I read src/dataset/write_session.cpp: it does not move/release them, so caller keeps ownership).
- Not documented whether open() fails if the path exists/is a directory, or whether close() returns true on success.
- "compression" only zstd-compresses high-cardinality strings; repetitive text may instead be handled by structural encodings (default on); docs a bit confusing on which knob matters.
