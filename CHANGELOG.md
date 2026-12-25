# Changelog

Breaking changes to the public interface, newest first.

## merge_insert with repeated keys

- **A dataset row that two source rows would update or delete is refused**, as Lance refuses it:
  `Invalid user input: Ambiguous merge inserts are prohibited: multiple source rows match the same
  target row on (<key>) ...` (`OSError` from Python). Before, every such source row was written; on a
  table with stable row ids the result could not be read. Source rows that change nothing (no
  `when_matched`, or an UPDATE_IF condition that holds for at most one of them) are still fine.
- **One source row matching several dataset rows now updates or deletes all of them**, a copy of the
  source row replacing each (keeping its row id), as Lance does. Before, only the last match changed and
  the others stayed. A merge whose source lacks some of the dataset's columns still refuses this case.

## Header and target rename

- **Public headers moved to `include/nanolance/`** (was `include/nano_lance_writer/`). Update every
  include: `#include "nanolance/nano_lance_writer.h"`, `#include "nanolance/nano_lance_reader.h"`, etc.
- **CMake targets are `nanolance`, `nanolance_reader`, `nanolance_proto`** plus the alias
  `nanolance::nanolance`. The old `nano_lance_writer` / `nano_lance_reader` / `nano_lance_proto_minimal`
  target aliases were removed. Link `nanolance` for writing; `nanolance_reader` alone if you only fetch
  external blobs.
- The C ABI symbol names are unchanged (`nano_lance_writer_*`, `nano_lance_*`). Only the header path
  and CMake target names changed.
