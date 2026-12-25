#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# linux-bench.yml's scope step: does this run include the index benchmarks and their gate against Rust Lance?
# Writes perf=true|false to $GITHUB_OUTPUT and says why. Yes on main (every push and the nightly run), on a
# manual run, and on a branch push that changes what the gate measures, carries [full-ci] in its message,
# or whose open pull request has the full-ci label. skip_perf or [skip perf] always turns it off.
#
# Environment: EVENT, MESSAGE, SKIP (the skip_perf input), REPO, GITHUB_SHA, GITHUB_REF; GH_TOKEN for gh.
set -u
# What the gate measures: the index code, the two drivers' index paths and the gate itself.
paths='^(src/index/|include/nanolance/(index_|scalar_index)|tools/(bench_scalar_index|bench_vector_index|bench_fts|index_bench_common|perf_gate)\.py|tools/lance_rs_bench/|tools/nlbench_index|bench/results/perf/|\.github/workflows/linux-bench\.yml|tools/ci_perf_scope\.sh)'

decide() {
  if [ "${SKIP:-false}" = true ] || [[ "${MESSAGE:-}" == *"[skip perf]"* ]]; then
    echo "false|skip_perf or [skip perf]"; return
  fi
  case "${EVENT:-}" in
    schedule|workflow_dispatch) echo "true|$EVENT run"; return ;;
  esac
  if [ "${GITHUB_REF:-}" = refs/heads/main ]; then echo "true|push to main"; return; fi
  if [[ "${MESSAGE:-}" == *"[full-ci]"* ]]; then echo "true|[full-ci] in the commit message"; return; fi
  local labels
  labels=$(gh api "repos/$REPO/commits/$GITHUB_SHA/pulls" --jq '[.[] | select(.state == "open") | .labels[].name] | join(" ")' 2>/dev/null || true)
  if [[ " $labels " == *" full-ci "* ]]; then echo "true|the pull request has the full-ci label"; return; fi
  # Files this branch changes against main (the compare API lists up to 300; more counts as a change).
  local files count
  files=$(gh api "repos/$REPO/compare/main...$GITHUB_SHA" --jq '.files[].filename' 2>/dev/null) \
    || { echo "true|could not list the changed files"; return; }
  count=$(printf '%s\n' "$files" | grep -c . || true)
  if [ "$count" -ge 300 ]; then echo "true|300 or more files changed"; return; fi
  local hit
  hit=$(printf '%s\n' "$files" | grep -E "$paths" | head -3 | tr '\n' ' ')
  if [ -n "$hit" ]; then echo "true|changes what the gate measures: $hit"; return; fi
  echo "false|no change to the index code, drivers or gate ($count files changed)"
}

result=$(decide)
perf=${result%%|*}
why=${result#*|}
echo "perf=$perf" >> "${GITHUB_OUTPUT:-/dev/stdout}"
if [ "$perf" = true ]; then
  echo "Index performance gate: on ($why)"
else
  echo "::notice::Index performance gate: off ($why). It runs on main and nightly; add the full-ci label or [full-ci] to run it here."
fi
