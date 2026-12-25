# Making nanolance's CI fast without testing less

**Status (2026-12-25): steps 1–3 are implemented** in `bindings-python.yml`, `memory-safety.yml`,
`linux-bench.yml`, `wheels.yml`, `.github/actions/bindings-setup`, `report-failure.yml`, `tools/ci_fuzz.sh`
and `tools/ci_perf_scope.sh`. Two more findings while doing it: linux-bench installed the binding three
times, and the nightly fuzzing the workflow's comment planned had never been scheduled. The wheel builds
are not on ccache yet (the Linux ones run in a container); the PR subset covers them for now.

## Measured after #116 (warm caches, PR #117)

| workflow | before | after | what moved |
|---|---|---|---|
| Python bindings | 31 min | **7 min** | three jobs side by side; binding build 3 min → 70 s with ccache; pytest 9 min → 6 min on 4 workers |
| Memory safety: ASan + UBSan | 16–24 min | **6 min** | build 15 min → 2.3 min with ccache; no apt |
| Memory safety: libFuzzer | 23 min | **11 min → ~5** | targets side by side (5 min for all eight); #117 drops the disk cleanup and an apt step that took 6 minutes to fetch packages the image has |
| linux-bench, no index change | 35 min | **4 min** | clang build 17 s with ccache; the binding built once; no index gate or Rust build |
| linux-bench, with the index gate | 35 min | ~22 min | the gate itself (18 min); on main, nightly, index changes and `full-ci` |
| wheels (PR) | 25 min | 12–14 min → ~7 | 6 wheels instead of 20; then (#121) 5, in four jobs side by side |

The same tests ran: pytest 4906 passed / 547 skipped before and after; ASan 151 ctest tests; all eight fuzz
targets for their full time; the interop suites' counts unchanged. A PR now waits about **10 minutes** where
it waited 30. Caches are per branch with main as the fallback, so a branch's first run uses main's caches.

Nightly-length runs, started by hand (fuzz_scale 7; linux-bench with the gate): memory safety 36 min (each
fuzz target 7-21 min, all eight passed), linux-bench 26 min, of which 6 min linked the Rust driver though
every dependency came from cache; the built driver is now cached by its source, so a gate run builds it
only when it changes.

Wheels on a pull request (PR #120): the Linux job took 12–14 minutes, the longest check, because the
pattern `cp39-* cp313-*` also picks the musl wheels: four Linux wheels in one job, 2.8 min for each glibc
wheel and 3.8 min for each musl one, plus a container pull for each libc. Linux is now two jobs, glibc
(cp39, cp313) and musl (cp313 on a PR, every version on main), side by side.

The first runs on a branch with no cache, and the first run on main after this change, were slower (the
Rust driver's first build with rust-cache took 21 minutes, once).

Measured 2026-12-25 from the GitHub Actions API (the last 10 successful runs of each workflow, plus a
step-by-step breakdown of PR #115's runs).

## Where the time goes

A typical PR waits about **30 minutes**: all workflows start together, so the wait is the slowest one.

| workflow | typical wall time | what takes the time |
|---|---|---|
| linux-bench (runs on every branch push) | **35 min** | index benchmarks 17–19 min; Rust driver rebuilt 6–10 min on every run; clang build 3–5 min |
| Python bindings | **31 min** (max 46) | the whole pytest suite run twice, serially, 9 min each; S3 and lance-c builds; everything in one job |
| wheels (when packaging or `nanolance/**` changes) | **25 min** | 5 Python versions × 4 builds (glibc and musl Linux, two Macs), each recompiling nanolance from scratch (Linux 26 min) |
| Memory safety | **24 min** (max 54) | ASan build 13 min, nothing cached; 9 fuzz targets run one after another, 2 min each (23 min) |
| quickstart, ci-platforms, wasm, hygiene | 2–5 min | fine |

Three more findings:

- **No ccache anywhere.** Every C++ build (ASan, clang bench, bindings, wheels) compiles all of nanolance
  from nothing, even for a one-line change.
- **Almost no timeouts.** PR #115 waited 54 minutes because `apt-get` hung for 38 minutes in the ASan
  job; it normally takes 25 s. Without a `timeout-minutes`, a hang only ends at GitHub's 6-hour limit.
- **The CPU sits idle.** The runners have 4 cores. pytest runs on one (pytest-xdist is installed but
  unused), and the fuzzers run one at a time.

## The idea

Keep every check. Change how fast each one runs, and run the few long checks that are rarely what
catches a bug where they cost nobody a wait.

- **PR gate (target: ~10 min).** Everything that checks correctness: every C++ test, the full pytest
  suite plus the stress run, ASan + UBSan, every fuzz target, interop with pylance and lance-c, wasm, the
  quick benchmark matrix with its size and speed ratios, the wheel build.
- **On main and nightly.** The 18-minute index performance gate, longer fuzzing (15 min per target), and
  the full 15-wheel matrix. A failure there fails the release tag, and a `full-ci` label (or
  workflow_dispatch) runs this tier on a PR on demand, e.g. for a change to an index or to packaging.

## The steps, by payoff and risk

### 1. Pure speed-ups: same checks, same coverage (no decision needed)

| change | saves | evidence / risk |
|---|---|---|
| `pytest -n 4` for both pytest runs | ~10 min of bindings | Ran locally on 4 cores: **5273 passed, 0 failed, 231 s** (CI runs it serially in 539 s). The suite is process-safe already: work counters are per process. |
| Split the bindings job in three parallel jobs (pytest · stress pytest · S3 + pylance suite + lance-c suite), sharing one built wheel through an artifact | 31 → ~10 min | Same steps, run side by side. |
| Run the fuzz targets 4 at a time (or as a matrix), each still for its full 2 min | 23 → ~7 min | Same fuzzing time per target. |
| Cache the built Rust driver binary, keyed on the hash of `tools/lance_rs_bench/**` (or Swatinem/rust-cache, which also caches `~/.cargo`) | 6–10 min of bench | Today only `target/` is cached; without the crate sources, cargo rebuilds everything. |
| Drop `apt-get` where the image has the tools already (gcc 13, cmake and ninja are on ubuntu-24.04; `libfuse3-dev` is only for the FUSE example, which these jobs turn off). Add `timeout-minutes` to every job and to install steps. | 38 min on PR #115; ~30 s normally | A hang fails in minutes, not hours. |

### 2. ccache for every C++ build

`hendrikmuhs/ccache-action`, keyed per job and branch, falling back to main's cache. A PR that touches a
few files rebuilds only those: the 13-minute ASan build should drop to 2–4 min, the clang build to about
1 min. The same in cibuildwheel through `CIBW_ENVIRONMENT` and a cached ccache directory. Risk: none for
correctness. ccache hashes the preprocessed source and the flags, so a wrong hit is not a realistic
failure. One cost: Actions cache space (10 GB per repository; old entries are evicted).

### 3. Tiering: the one step that changes what a PR waits for (needs your OK)

| check | PR today | proposed PR | proposed main / nightly |
|---|---|---|---|
| index benchmarks vs Rust Lance (18 min) | every push | when `src/index/**`, `tools/lance_rs_bench/**` or the bench scripts change, or with the `full-ci` label | every push to main, and nightly |
| fuzzing | 2 min × 9 targets | unchanged (now in parallel) | nightly, 15 min per target (the workflow's comment already plans this; it was never set up) |
| wheels | 20 builds | glibc Linux cp39 + cp313 (the oldest and newest Python), musl Linux cp313, macOS arm64 and Intel cp312, each with the smoke test | all 20 on main and on tags; publishing still needs all 20 |

Why the coverage stays: an index change still runs the index gate on its own PR; a change elsewhere
cannot move index performance much, and main catches it the same day. A wheel's build differs by Python
version only in the binding's ABI, which oldest + newest cover; the full set still gates every release.

## Expected result

| workflow | today | after 1 | after 1–3 |
|---|---|---|---|
| Python bindings | 31 min | ~12 | ~10 (with ccache) |
| Memory safety | 24 | ~20 | ~8 |
| linux-bench | 35 | ~27 | ~8 (no index change) |
| wheels | 25 | 25 | ~8 |
| **PR wait** | **~30 min** | **~27** | **~10 min** |

Step 1 alone moves the wait little, because linux-bench and wheels stay long. The large gain comes from
ccache and tiering together.

## How to roll it out

1. **PR A: step 1.** Workflows only. Before merging, compare one run against the last baseline: the
   same tests ran (pytest counts, the ctest list, the fuzz targets) and nothing became a skip.
2. **PR B: ccache.** Measure a second push to the same PR, where the cache is warm.
3. **PR C: tiering**, after your OK. Adds the `full-ci` label, the nightly schedule, and a failure issue
   from main/nightly runs so a late failure is not missed.

Then record the PR wait over the next 5 PRs and keep these numbers here.
