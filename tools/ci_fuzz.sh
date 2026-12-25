#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Runs every libFuzzer target of memory-safety.yml, as many at once as the machine has cores. Each target
# gets its full time (libFuzzer is single-threaded, so running side by side takes no fuzzing time from any
# of them). FUZZ_SCALE multiplies every target's time: 1 on a push, more on the nightly run.
# FUZZ_SECONDS, when set, gives every target that many seconds instead (a quick local check).
#
#   tools/ci_fuzz.sh build-fuzz          # from the repository root, after the seed step has run
#
# Each target's log is printed when it ends; the script fails if any target failed. Crash, OOM and timeout
# reproducers land in the working directory (crash-*, oom-*, timeout-*), as when the targets ran alone.
set -u
build=${1:-build-fuzz}
scale=${FUZZ_SCALE:-1}
jobs=${FUZZ_JOBS:-$(nproc)}
leaks="UBSAN_OPTIONS=halt_on_error=1 ASAN_OPTIONS=detect_leaks=1:abort_on_error=1"
no_leaks="UBSAN_OPTIONS=halt_on_error=1 ASAN_OPTIONS=detect_leaks=0:abort_on_error=1"

# name | seconds | sanitizer options | corpus directories (the first is written to) and extra flags
targets=(
  "decode|120|$no_leaks|corpus"
  "page_layout|120|$leaks|corpus-page-layout-found corpus-page-layout"
  "column_decode|180|$leaks|corpus-column-decode-found corpus-column-decode tests/fuzz/corpus/column_decode -rss_limit_mb=2048"
  "repdef|60|$leaks|corpus-repdef"
  "fsst|120|$leaks|corpus-fsst"
  "fsst_encode|90|$leaks|corpus-fsst-encode"
  "lz4|120|$leaks|corpus-lz4"
  "deletion_vector|120|$leaks|corpus-deletion-vector tests/fuzz/corpus/deletion_vector"
)

run_target() {
  local name=$1 secs=$2 opts=$3 args=$4
  local first=${args%% *}
  mkdir -p "$first"
  # shellcheck disable=SC2086 # opts and args are word lists on purpose
  env $opts "$build/nanolance_fuzz_$name" -max_total_time="${FUZZ_SECONDS:-$((secs * scale))}" -print_final_stats=1 $args \
    > "fuzz-$name.log" 2>&1
  local rc=$?
  echo "$rc" > "fuzz-$name.rc"
  echo "::group::fuzz $name (exit $rc)"
  tail -n 40 "fuzz-$name.log"
  echo "::endgroup::"
  return $rc
}

# Each target records its exit status in fuzz-<name>.rc: a status reaped by `wait -n` is not there to read
# later, and a target that never started leaves no file, which counts as a failure too.
rm -f fuzz-*.rc
for t in "${targets[@]}"; do
  IFS='|' read -r name secs opts args <<< "$t"
  while [ "$(jobs -rp | wc -l)" -ge "$jobs" ]; do wait -n || true; done
  run_target "$name" "$secs" "$opts" "$args" &
done
wait
failed=()
for t in "${targets[@]}"; do
  name=${t%%|*}
  [ "$(cat "fuzz-$name.rc" 2>/dev/null)" = 0 ] || failed+=("$name")
done
if [ ${#failed[@]} -gt 0 ]; then
  echo "::error::fuzz targets failed: ${failed[*]}"
  exit 1
fi
echo "all ${#targets[@]} fuzz targets passed (scale $scale, $jobs at a time)"
