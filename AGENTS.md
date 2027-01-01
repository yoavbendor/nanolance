# Working on nanolance

For people and coding agents changing nanolance itself. To **use** nanolance, read
[docs/USING.md](docs/USING.md) (user guide), [docs/RECIPES.md](docs/RECIPES.md) (one compiled recipe
per task) and [docs/GOTCHAS.md](docs/GOTCHAS.md).

nanolance is a C++20 implementation of the Lance format with no Rust `lance` core. Everything it writes
must stay readable by stock `lance` (checked against `pylance` 12.0.0) unless a feature is marked
"nanolance-only".

## What is where

| path | what |
|---|---|
| `include/nanolance/` | public headers, namespace `nano_lance`; the C API is `nano_lance_*.h` |
| `src/<layer>/` | the library by layer, lowest first: `base`, `io`, `arrow`, `encoding`, `file`, `table`, `expr`, `scan`, `index`, `dataset`, `api`. Each has a `README.md` (what it implements of the Lance spec, where, and the test that proves it; [docs/LAYERS.md](docs/LAYERS.md)) |
| `tests/<layer>/`, `tests/api/` | C++ tests, one program per feature, registered in `CMakeLists.txt` |
| `tests/recipes.cpp` | every C++ block in `docs/` and the README, compiled and run |
| `bindings/python/` | nanobind bindings, `nanolance.lance` (pylance's API), `nanolance.lancedb`, and the pytest suite that checks interop with pylance |
| `compat/`, `wasm/`, `examples/` | lance-c's C API over nanolance, the WebAssembly reader, example programs |
| `tools/` | `metrics.py` (size ratchet), `check_snippets.py` (docs = compiled code), `check_headers.py` (every header has a tier in docs/HEADERS.md), `check_spec.py` (layer READMEs = code), benchmarks |
| `eval/` | the AI first-try benchmark: task prompts, checks, reference solutions, scored runs |
| `notes/` | planning notes and task specs, kept for history; not user docs |

## Build and test

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release && cmake --build build -j
ctest --test-dir build -j                  # the C++ tests
ctest --test-dir build -L smoke            # writer -> reader round trips, the recipes
ctest --test-dir build -R nano_lance_recipes
pip install -e bindings/python && pytest bindings/python/tests   # interop with pylance
python3 tools/metrics.py --check           # no new function over 60 lines / complexity 15
python3 tools/check_snippets.py            # docs code blocks equal tests/recipes.cpp
python3 tools/check_spec.py                # layer READMEs match the code and tests
python3 eval/run.py                        # the eval's reference solutions still pass
```

## Where the tests are

| What | Where |
|---|---|
| C++ unit tests, by layer | `tests/<layer>/`, `ctest -L layer:<layer>` |
| cross-layer and smoke tests | `tests/integration/`, `tests/*.sh` |
| Python, including every comparison with pylance | `bindings/python/tests` (`pytest`) |
| backward compatibility: datasets each pylance and nanolance release wrote, read and changed | `bindings/python/tests/compat_corpus/` (`test_compat_corpus.py`; `tools/compat_corpus.py` adds one per release) |
| pylance's own test suite against nanolance | [docs/PYLANCE_COMPAT.md](docs/PYLANCE_COMPAT.md) |
| lance-c's tests against `liblance_c` | [docs/LANCE_C_COMPAT.md](docs/LANCE_C_COMPAT.md) |
| Lance's Rust encoding tests, read back by nanolance | [docs/RUST_SUITE.md](docs/RUST_SUITE.md) |
| datasets published on the Hugging Face Hub, read by both | [docs/REAL_DATASETS.md](docs/REAL_DATASETS.md) |
| fuzzing and sanitizers | `tests/fuzz/`, `.github/workflows/memory-safety.yml` |

## CI: what a pull request waits for

A pull request runs every correctness check: all C++ tests (ASan + UBSan included), the whole pytest suite and
its stress run (on four workers, `pytest -n 4`), every fuzz target, interop with pylance and lance-c, wasm, the
27-type benchmark matrix with its ratio check, and a wheel build on each platform. Three slower checks run in
full off the PR path: the index performance gate (main and nightly; on a PR only when it touches index code or
its benchmarks), long fuzzing (nightly), and all 20 wheels (main and tags; a PR builds 5: glibc and musl
Linux, both Macs). The `full-ci` label, or `[full-ci]` in a commit message for linux-bench, runs them on a PR. A failed nightly run opens an issue labelled `ci-failure`. Why and
the measurements: `notes/CI_SPEED.md`.

## Build notes

- Standalone: `cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release && cmake --build build -j`.
  First configure uses FetchContent for nanoarrow (pinned), zstd, CLI11 (needs network).
- **zstd under MinGW/Windows:** if a system MSVC `zstd_static` is on the prefix path, linking fails
  with undefined `__security_cookie`. Force the source build:
  `-DCMAKE_DISABLE_FIND_PACKAGE_zstd=ON`.
- Tools (`arrowipc2lance`) need CLI11; turn off with `-DNANOLANCE_BUILD_TOOLS=OFF` if unavailable.
- **`-DNANOLANCE_ENABLE_AVX2=ON`** compiles nanolance's own targets (not FetchContent'd dependencies)
  with `-march=haswell` (AVX2 + BMI2 + FMA). Off by default because it raises the minimum supported CPU
  to Haswell-class (~2013+ Intel/AMD) for whoever links the library — a real portability tradeoff, not a
  free win, so it must be opted into explicitly. Measured (callgrind, this repo's own benchmark
  datasets): bitpack-heavy columns ~11-20% fewer instructions on write/read; zstd-heavy high-cardinality
  string columns ~4-11% (zstd's own compiled-in dispatch is unaffected — the win here is nanolance's own
  auto-vectorizable loops); float/bool paths see negligible change (already memory-bound). A *scoped*
  per-function `[[gnu::target("avx2")]]`/`target_clones` dispatch was tried and measured to give no
  benefit on the FastLanes pack/unpack kernels specifically, because it blocks inlining across the
  attribute boundary — the win only shows up compiling the whole translation unit at this target, which
  is what this flag does.

## Rules

1. **Readable by Lance.** A new encoding or layout is checked both ways: nanolance writes, pylance
   reads; pylance writes, nanolance reads. Add the shape to `test_write_encoding_matrix.py` (§7).
2. **Small functions.** `tools/metrics.py --check` fails on a new function over 60 lines or
   complexity 15. The existing ones are listed in `tools/metrics_budget.json`; that list may only
   shrink (`--update-budget` after a refactor).
3. **Docs show compiled code.** A C++ block in the README or `docs/` is a `<!-- snippet: file#name -->`
   region of `tests/recipes.cpp` (or another compiled source); edit the source, then
   `python3 tools/check_snippets.py --write`.
4. **A test skips for a missing optional dependency and for nothing else** (§7).
5. **Read paths go through `io::ByteSource`**, never `std::ifstream` (§8).
6. **CI builds with `-DNANOLANCE_WERROR=ON`.**
7. **The public API is pinned.** A new header gets a tier in `docs/HEADERS.md`. Changing a public name or
   signature fails `tests/api/api_surface.cpp`: update it, the docs and `CHANGELOG.md` together.

## 6a. Threads: rules for code on the read and write paths

Reads, takes and writes run on several threads (`src/base/parallel.cpp`; README "Threads"). Keep it safe:

- **No shared mutable state without a lock.** Per-call scratch is `thread_local` (see the `packed`,
  `scratch` and zstd context buffers); process-wide caches take a mutex. A new `static` that is written
  after start-up needs one too.
- **Per-thread settings travel with the task.** The read limits (`read_safety.hpp`) and the file
  validation scope (`DataFileReadScope`) are thread-local; `parallel::for_each` re-establishes both on
  whichever thread runs a task. Anything else thread-local that a decode depends on must do the same.
- **Never assume one batch per fragment** in a reader test: iterate every batch (the C++ tests show the
  pattern), or `set_threads(1)` when the one-per-fragment shape is itself what is tested.
- **Files must not depend on the thread count.** `test_parallel.py` checks it byte for byte.
- **Test with the stress settings** before pushing a read-path change:
  `NANOLANCE_THREADS=8 NANOLANCE_MORSEL_KB=1` for both `ctest` and `pytest` (1 KiB morsels cut every
  page of every column mid-page). A ThreadSanitizer build (`-fsanitize=thread`) of `tools/nlbench`
  over a few datasets, `--write` and `--take` included, is the check for the pool itself.
- **A write memory budget turns column-parallel writes off** (edge devices: resident bytes first).

## 6b. Guarding performance and real-data findings

A fix for a slowdown or a bloat needs a test that fails when it is undone -- a correctness test
still passes when the rows come back right but slowly. Don't time it (CI machines are noisy):

- **Guard the work, not the clock.** `nanolance._work_stats()` / `nano_lance_work_stats()` count bytes
  read and the largest read, page windows, the row ranges a read was cut into, bytes a write buffered,
  buffer-pool and take-cache hits. Add the bound to `bindings/python/tests/test_work_guards.py`, set
  from the measured value with room to spare, then undo the fix locally and watch the guard fail.
  A new kind of work gets a new counter (`include/nanolance/work_stats.hpp`).
- **Keep the shape that found it.** A bug found on real data gets a focused test and, if its shape is
  new, a place in `test_training_shapes.py` (COCO- and Speech-Commands-shaped tables, both writers,
  1 and 4 threads). `test_real_datasets.py` reruns the checks on the real files when
  `NANOLANCE_DATASETS` points at them (`tools/bench_multimodal.py` lists the downloads).
  `tools/real_lance_check.py` reads Lance datasets published on the Hugging Face Hub with both
  engines and compares them (`docs/REAL_DATASETS.md`); run it before calling a read path done.
- **The matrix is checked in CI** as ratios to Rust Lance (`tools/bench_compare.py` against
  `bench/results/ci/`, one baseline per runner CPU: the ubuntu-latest pool mixes AMD and Intel, and
  the ratios differ between them). A change that moves performance on purpose re-records them: run
  the linux-bench workflow by hand (`matrix_runs` 7) and commit the `MATRIX_JSON` line of its log as
  `bench/results/ci/<cpu>-<cores>c.json`, once per CPU the runs land on. A run on a CPU with no
  baseline still checks correctness and per-type falls; its means are reported, not enforced.
  `bench/results/matrix-quick.json` stays the dev-machine baseline for local comparisons.

## 7. When adding a new Lance encoding (how this codebase does it)

1. Find the authoritative format in the Lance Rust source (`protos/encodings_v2_1.proto` for the
   `PageLayout` / `CompressiveEncoding` field numbers; `rust/lance-encoding/src/encodings/...` for the
   byte layout). Don't guess from prose docs — verify against real `lance` output bytes.
2. Writer: build the exact `PageLayout` protobuf + data buffer in `src/file/data_file_writer.cpp`.
3. Reader: invert it in `src/encoding/lance_column_decoder.cpp`. The decoder dispatches on the on-disk field's
   `encoding` and `nanolance:*` metadata tags set by the writer (Lance ignores those tags and reads the
   real `PageLayout`).
4. Validate both directions: nanolance write → nanolance read, **and** nanolance write → `lance` read.
5. **Add the shape to `bindings/python/tests/test_write_encoding_matrix.py`.** That file writes one
   table of every shape the writer's heuristics can pick, under all three write modes, and asserts
   both readers agree -- whole table and every column on its own. A dictionary-page bug once made
   every *other* column in the same file unreadable by Lance and survived for months because no test
   wrote that shape; the matrix is what closes that gap.

Two repo rules that came out of the same incident:

- **A test may skip for a missing optional dependency and for nothing else.** Four tests here once
  reported success for a genuine failure (`exit 0`, or `except Exception: sys.exit(77)` which ctest
  reports as SKIP). Do not add a handler that turns a red result green.
- **CI builds with `-DNANOLANCE_WERROR=ON`** (`-Wall -Wextra -Werror` on nanolance's own three
  library targets), in `linux-bench.yml` under clang and `memory-safety.yml` under gcc. The option
  defaults OFF so a downstream build on an unknown compiler cannot be broken by a new warning.

## 8. Delegated sessions and remote reads

- Delegating work to another model session: follow `notes/DELEGATION.md` (brief format, stop rules,
  run-once test rules, what the reviewer checks). Current state and open items: the **Status** lines of
  `notes/ROADMAP.md` (`notes/NEXT_WEEK.md` is a snapshot of 2026-10-17).
- File I/O on read paths goes through `io::ByteSource` (`include/nanolance/byte_source.hpp`), never
  `std::ifstream` or `std::filesystem` directly, so the reader keeps working from `https://` in the
  WebAssembly build (`wasm/`). Writers and maintenance (cleanup, drop) stay on local files.
- The WebAssembly build is guarded by `.github/workflows/wasm.yml`: Emscripten (single-threaded,
  `-Oz`, `-Werror`) builds `libnanolance`, `wasm/build_weblance.sh` links weblance, the gzipped
  `weblance.wasm` must stay under the budget in that workflow, and `wasm/test/run_browser_test.cjs local`
  must pass in headless Chromium. Locally: `emcmake cmake -S . -B build-wasm -G Ninja
  -DCMAKE_BUILD_TYPE=MinSizeRel -DFETCHCONTENT_BASE_DIR=$PWD/.deps` with the `NANOLANCE_BUILD_*`
  options off (see the workflow), then `cmake --build build-wasm` and `wasm/build_weblance.sh OUTDIR`.
