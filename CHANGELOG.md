# Changelog

Breaking changes to the public interface, newest first.

## Header and target rename

- **Public headers moved to `include/nanolance/`** (was `include/nano_lance_writer/`). Update every
  include: `#include "nanolance/nano_lance_writer.h"`, `#include "nanolance/nano_lance_reader.h"`, etc.
- **CMake targets are `nanolance`, `nanolance_reader`, `nanolance_proto`** plus the alias
  `nanolance::nanolance`. The old `nano_lance_writer` / `nano_lance_reader` / `nano_lance_proto_minimal`
  target aliases were removed. Link `nanolance` for writing; `nanolance_reader` alone if you only fetch
  external blobs.
- The C ABI symbol names are unchanged (`nano_lance_writer_*`, `nano_lance_*`). Only the header path
  and CMake target names changed.
