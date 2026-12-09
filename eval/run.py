#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Score solutions to the AI first-try benchmark (see eval/README.md).

  python3 eval/run.py                                  # check the reference solutions
  python3 eval/run.py --solutions eval/runs/<run>      # score a model run
  python3 eval/run.py --solutions DIR --json out.json --markdown

A solutions directory has one sub-directory per task (named as in eval/tasks/) holding
`attempt1.hpp`, `attempt2.hpp`, ... (or a single `solution.hpp`). Each attempt is compiled as
`solution.hpp` into the task's checker, linked with nanolance, and run. The score per task: did
attempt 1 compile, did it pass, and which attempt first passed.

The first run builds nanolance once into --work (a few minutes); later runs reuse it.
"""
from __future__ import annotations

import argparse
import json
import os
import pathlib
import re
import shutil
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
TASKS = ROOT / "eval" / "tasks"
OFF = ["NANOLANCE_BUILD_TESTS", "NANOLANCE_BUILD_TOOLS", "NANOLANCE_BUILD_LANCE_C", "NANOLANCE_BUILD_EXAMPLES",
       "NANOLANCE_BUILD_FUSE_EXAMPLE", "NANOLANCE_WITH_JIEBA", "NANOLANCE_BUILD_NDJSON2LANCE"]


def attempts(task_dir: pathlib.Path) -> list[pathlib.Path]:
    found = sorted(task_dir.glob("attempt*.hpp"), key=lambda p: int(re.sub(r"\D", "", p.stem) or 0))
    return found or ([task_dir / "solution.hpp"] if (task_dir / "solution.hpp").exists() else [])


def target_name(task: str, attempt: pathlib.Path) -> str:
    return re.sub(r"\W", "_", f"t_{task}_{attempt.stem}")


def write_project(work: pathlib.Path, plan: list[tuple[pathlib.Path, pathlib.Path]]) -> None:
    proj = work / "proj"
    shutil.rmtree(proj, ignore_errors=True)
    proj.mkdir(parents=True)
    lines = ["cmake_minimum_required(VERSION 3.22)", "project(nanolance_eval C CXX)",
             "set(CMAKE_CXX_STANDARD 23)", "set(CMAKE_CXX_STANDARD_REQUIRED ON)"]
    lines += [f'set({o} OFF CACHE BOOL "" FORCE)' for o in OFF]
    lines.append('set(NANOLANCE_FETCH_DEPS ON CACHE BOOL "" FORCE)')
    lines.append(f'add_subdirectory("{ROOT.as_posix()}" nanolance EXCLUDE_FROM_ALL)')
    for task, sol in plan:
        name = target_name(task.name, sol)
        inc = proj / "attempts" / name
        inc.mkdir(parents=True)
        shutil.copy(sol, inc / "solution.hpp")
        lines += [f'add_executable({name} EXCLUDE_FROM_ALL "{(task / "check.cpp").as_posix()}")',
                  f'target_include_directories({name} PRIVATE "{inc.as_posix()}" "{(ROOT / "eval").as_posix()}")',
                  f"target_link_libraries({name} PRIVATE nanolance::nanolance)"]
    (proj / "CMakeLists.txt").write_text("\n".join(lines) + "\n")


def configure(work: pathlib.Path, deps: pathlib.Path | None) -> None:
    cmd = ["cmake", "-S", str(work / "proj"), "-B", str(work / "build"), "-G", "Ninja",
           "-DCMAKE_BUILD_TYPE=Release"]
    if deps:
        cmd.append(f"-DFETCHCONTENT_BASE_DIR={deps}")
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode:
        sys.exit("configure failed:\n" + r.stdout[-3000:] + r.stderr[-3000:])
    r = subprocess.run(["cmake", "--build", str(work / "build"), "--target", "nanolance"],
                       capture_output=True, text=True)
    if r.returncode:
        sys.exit("building nanolance failed:\n" + r.stdout[-3000:])


def run_one(work: pathlib.Path, task: pathlib.Path, sol: pathlib.Path) -> dict:
    name = target_name(task.name, sol)
    text = sol.read_text(errors="replace")
    res = {"attempt": sol.name, "uses_nanolance": '"nanolance/' in text or "<nanolance/" in text}
    c = subprocess.run(["cmake", "--build", str(work / "build"), "--target", name], capture_output=True, text=True)
    out = c.stdout + c.stderr
    res["compiled"] = c.returncode == 0
    res["warnings"] = out.count("warning:")
    if c.returncode:
        first = next((ln for ln in out.splitlines() if "error" in ln and "solution.hpp" in ln),
                     next((ln for ln in out.splitlines() if "error" in ln), out[:200]))
        res.update(passed=False, errors=out.count("error:"), first_error=first.strip()[:300])
        return res
    exe = work / "build" / name
    try:
        r = subprocess.run([str(exe)], capture_output=True, text=True, timeout=120, cwd=work)
        lines = r.stdout.strip().splitlines()
        res.update(passed=r.returncode == 0, output=lines[-1] if lines else f"exit {r.returncode}",
                   failed_checks=[ln for ln in lines if ln.startswith("FAIL")][:5])
    except subprocess.TimeoutExpired:
        res.update(passed=False, output="timeout")
    return res


def score(work: pathlib.Path, task: pathlib.Path, sol_dir: pathlib.Path) -> dict:
    tries = attempts(sol_dir / task.name)
    runs = [run_one(work, task, s) for s in tries]
    first_pass = next((i + 1 for i, r in enumerate(runs) if r["passed"]), None)
    return {"task": task.name, "attempts": runs,
            "first_compiled": bool(runs) and runs[0]["compiled"],
            "first_passed": bool(runs) and runs[0]["passed"], "passed_at": first_pass}


def markdown(results: list[dict]) -> str:
    out = ["| task | attempt 1 compiles | attempt 1 passes | first passing attempt | first error |",
           "|---|---|---|---|---|"]
    for r in results:
        first = r["attempts"][0] if r["attempts"] else {}
        err = first.get("first_error") or "; ".join(first.get("failed_checks", [])) or ""
        err = err.replace("|", "\\|")[:140]
        out.append(f"| {r['task']} | {'yes' if r['first_compiled'] else 'no'} | "
                   f"{'yes' if r['first_passed'] else 'no'} | {r['passed_at'] or '-'} | {err} |")
    n = len(results)
    out.append(f"\n**attempt 1 compiled {sum(r['first_compiled'] for r in results)}/{n}, "
               f"passed {sum(r['first_passed'] for r in results)}/{n}; "
               f"solved by any attempt {sum(bool(r['passed_at']) for r in results)}/{n}**")
    return "\n".join(out)


def main(argv) -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--solutions", type=pathlib.Path, default=ROOT / "eval" / "reference")
    ap.add_argument("--work", type=pathlib.Path,
                    default=pathlib.Path(os.environ.get("TMPDIR", "/tmp")) / "nanolance_eval")
    ap.add_argument("--deps", type=pathlib.Path, default=None,
                    help="FETCHCONTENT_BASE_DIR to reuse already fetched dependencies")
    ap.add_argument("--tasks", default="", help="comma-separated task names (default: all)")
    ap.add_argument("--json", type=pathlib.Path)
    ap.add_argument("--markdown", action="store_true")
    a = ap.parse_args(argv[1:])
    tasks = sorted(p for p in TASKS.iterdir() if (p / "check.cpp").exists())
    if a.tasks:
        keep = set(a.tasks.split(","))
        tasks = [t for t in tasks if t.name in keep]
    plan = [(t, s) for t in tasks for s in attempts(a.solutions / t.name)]
    a.work.mkdir(parents=True, exist_ok=True)
    write_project(a.work, plan)
    configure(a.work, a.deps)
    results = [score(a.work, t, a.solutions) for t in tasks]
    for r in results:
        first = r["attempts"][0] if r["attempts"] else {"output": "no solution"}
        status = "PASS" if r["first_passed"] else "FAIL"
        print(f"{status} {r['task']}: {first.get('output') or first.get('first_error', '')}")
    if a.markdown:
        print(markdown(results))
    if a.json:
        a.json.write_text(json.dumps(results, indent=1) + "\n")
    return 0 if all(r["first_passed"] for r in results) else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv))
