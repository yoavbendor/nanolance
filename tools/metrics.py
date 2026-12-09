#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""nanolance size & simplicity metrics, with no dependencies.

Counts only the library: include/nanolance/ and src/. Tests, tools, benches, examples, bindings and
generated code are never counted. Functions are grouped by layer (docs/LAYERS.md): src/<layer>/,
plus the public headers.

  python3 tools/metrics.py              # per-layer table + longest/most complex functions
  python3 tools/metrics.py --json       # everything, machine-readable
  python3 tools/metrics.py --check      # CI gate: fail on any NEW over-limit function, or one that grew
  python3 tools/metrics.py --update-budget   # re-record the allow-list (only after shrinking it!)

The scanner is the one nanom uses (yoavbendor/nanom tools/metrics.py), a deliberate approximation
that is the same for every file and stable across runs. A "function" is a brace block whose header
looks like a signature (has `(...)` or `->`, is not a control statement) and is not nested inside
another function; lambdas inside a function count toward it. Complexity is 1 plus the number of
`if/for/while/case/catch` keywords plus ` && `, ` || ` and ` ? `.

Budget (the ratchet): tools/metrics_budget.json lists every function over the limits when the
ratchet started. --check fails if a function not on the list is over a limit, or a listed one grows.
When a listed function is fixed, --check asks you to drop it with --update-budget. The list can only
shrink. A function that is long on purpose (a table, a state machine) is argued for in review.
"""
from __future__ import annotations

import argparse
import json
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
BUDGET = ROOT / "tools" / "metrics_budget.json"
MAX_LINES = 60
MAX_CC = 15
SUFFIXES = {".hpp", ".h", ".cpp", ".cc"}
CTRL = re.compile(r"^\s*(?:}\s*)?(?:if|for|while|switch|else|do|try|catch)\b")
DECISION = re.compile(r"\b(?:if|for|while|case|catch)\b| && | \|\| | \? ")
NAME = re.compile(r"(~?[A-Za-z_]\w*)\s*(?:<[^()]*>)?\s*\(")
NOT_NAMES = {"if", "for", "while", "switch", "return", "requires", "decltype", "noexcept", "sizeof",
             "alignof", "static_assert", "constexpr", "consteval", "operator", "explicit", "catch",
             "template", "typename"}

# Layers, bottom up (docs/LAYERS.md), then the public headers.
LAYERS = ["base", "io", "arrow", "encoding", "file", "table", "expr", "scan", "index", "dataset", "api"]




def layer_of(rel: str) -> str:
    parts = rel.split("/")
    if parts[0] == "include":
        return "include"
    return parts[1] if len(parts) > 2 else "?"


def strip_code(lines):
    """Yield (code_without_comments_and_literals, kind) per line; kind in code/comment/blank."""
    in_block = False
    for ln in lines:
        s, out, i, had_comment = ln, [], 0, False
        while i < len(s):
            if in_block:
                j = s.find("*/", i)
                had_comment = True
                if j < 0:
                    i = len(s)
                    continue
                in_block, i = False, j + 2
            elif s.startswith("//", i):
                had_comment = True
                break
            elif s.startswith("/*", i):
                in_block, i = True, i + 2
            elif s[i] in "\"'":
                q, j = s[i], i + 1
                while j < len(s) and s[j] != q:
                    j += 2 if s[j] == "\\" else 1
                out.append(q + q)
                i = j + 1
            else:
                out.append(s[i])
                i += 1
        code = "".join(out)
        kind = "code" if code.strip() else ("comment" if had_comment else "blank")
        yield code, kind


def scan(path: pathlib.Path):
    lines = path.read_text(errors="replace").splitlines()
    stripped = list(strip_code(lines))
    counts = {"code": 0, "comment": 0, "blank": 0}
    for _, kind in stripped:
        counts[kind] += 1
    funcs, stack, seen = [], [], {}
    for i, (code, _) in enumerate(stripped):
        for ch in code:
            if ch == "{":
                in_fn = any(f for f, _, _ in stack)
                head = " ".join(c for c, _ in stripped[max(0, i - 3):i + 1])
                head = head[head.rfind(";") + 1:]
                is_fn = (not in_fn and ("(" in head and ")" in head or "->" in head)
                         and not CTRL.search(code) and not re.search(r"\b(struct|class|union|enum|namespace)\b[^(]*$", code))
                name = "?"
                if is_fn:
                    names = [n for n in NAME.findall(head) if n not in NOT_NAMES]
                    name = names[-1] if names else "?"
                    if re.search(r"\]\s*\(", head) and not names:
                        name = "lambda"
                stack.append((is_fn, i, name))
            elif ch == "}" and stack:
                is_fn, start, name = stack.pop()
                if is_fn:
                    body = [c for c, _ in stripped[start:i + 1]]
                    cc = 1 + sum(len(DECISION.findall(b)) for b in body)
                    k = seen.get(name, 0)
                    seen[name] = k + 1
                    funcs.append({"name": name, "key": f"{name}#{k}" if k else name,
                                  "line": start + 1, "lines": i - start + 1, "cc": cc})
    return counts, funcs


def collect():
    files = []
    for top in ("include", "src"):
        for p in sorted((ROOT / top).rglob("*")):
            if p.suffix not in SUFFIXES or "generated" in p.parts:
                continue
            rel = p.relative_to(ROOT).as_posix()
            counts, funcs = scan(p)
            for f in funcs:
                f["file"] = rel
            files.append({"file": rel, "layer": layer_of(rel), **counts, "functions": funcs})
    return files


def over(f):
    return f["lines"] > MAX_LINES or f["cc"] > MAX_CC


def report(files, top):
    print(f"{'layer':<10}{'files':>7}{'code':>8}{'comment':>9}{'fns':>7}{'over':>6}{'over%':>7}")
    for name in LAYERS + ["include"]:
        fs = [f for f in files if f["layer"] == name]
        fns = [x for f in fs for x in f["functions"]]
        n_over = sum(over(x) for x in fns)
        pct = 100 * n_over / len(fns) if fns else 0
        print(f"{name:<10}{len(fs):>7}{sum(f['code'] for f in fs):>8}{sum(f['comment'] for f in fs):>9}"
              f"{len(fns):>7}{n_over:>6}{pct:>6.1f}%")
    fns = [x for f in files for x in f["functions"]]
    print(f"{'total':<10}{len(files):>7}{sum(f['code'] for f in files):>8}")
    print(f"\n{len(fns)} functions; over {MAX_LINES} lines: {sum(x['lines'] > MAX_LINES for x in fns)}; "
          f"complexity over {MAX_CC}: {sum(x['cc'] > MAX_CC for x in fns)}; "
          f"over either: {sum(over(x) for x in fns)}")
    print(f"\nlongest {top}:")
    for x in sorted(fns, key=lambda x: -x["lines"])[:top]:
        print(f"  {x['lines']:5d} lines  cc {x['cc']:4d}  {x['file']}:{x['line']}  {x['name']}")
    print(f"most complex {top}:")
    for x in sorted(fns, key=lambda x: -x["cc"])[:top]:
        print(f"  cc {x['cc']:4d}  {x['lines']:5d} lines  {x['file']}:{x['line']}  {x['name']}")
    unknown = sorted({f["file"] for f in files if f["layer"] not in LAYERS + ["include"]})
    if unknown:
        print("\nfiles outside a known layer (add the layer to LAYERS):", ", ".join(unknown))


def budget_entries(files):
    return {f"{x['file']}::{x['key']}": {"lines": x["lines"], "cc": x["cc"]}
            for f in files for x in f["functions"] if over(x)}


def check(files) -> int:
    budget = json.loads(BUDGET.read_text()) if BUDGET.exists() else {"functions": {}}
    allowed = budget["functions"]
    now = budget_entries(files)
    bad, fixed = [], [k for k in allowed if k not in now]
    for k, v in now.items():
        a = allowed.get(k)
        if a is None:
            bad.append(f"NEW  {k}: {v['lines']} lines, cc {v['cc']} (limits {MAX_LINES} lines, cc {MAX_CC})")
        elif v["lines"] > max(a["lines"], MAX_LINES) or v["cc"] > max(a["cc"], MAX_CC):
            bad.append(f"GREW {k}: {a['lines']}->{v['lines']} lines, cc {a['cc']}->{v['cc']}")
    for u in sorted({f["file"] for f in files if f["layer"] not in LAYERS + ["include"]}):
        bad.append(f"LAYER {u}: file is outside a known layer (tools/metrics.py LAYERS)")
    for b in bad:
        print(b)
    for k in fixed:
        print(f"note: {k} is now within limits; run --update-budget to drop it from the list")
    print(f"metrics check: {len(now)} over-limit functions on the budget list, {len(bad)} problem(s)")
    if bad:
        print("A new function over the limits: split it into named steps. A listed one that grew: "
              "make it smaller again. See AGENTS.md.")
    return 1 if bad else 0


def main(argv) -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    g = ap.add_mutually_exclusive_group()
    g.add_argument("--json", action="store_true")
    g.add_argument("--check", action="store_true")
    g.add_argument("--update-budget", action="store_true")
    ap.add_argument("--top", type=int, default=10)
    a = ap.parse_args(argv[1:])
    files = collect()
    if a.json:
        print(json.dumps({"limits": {"lines": MAX_LINES, "cc": MAX_CC}, "files": files}, indent=1))
    elif a.check:
        return check(files)
    elif a.update_budget:
        old = json.loads(BUDGET.read_text())["functions"] if BUDGET.exists() else None
        new = budget_entries(files)
        if old is not None and [k for k in new if k not in old]:
            print("refusing: new over-limit functions would be added; fix them first:")
            for k in new:
                if k not in old:
                    print("  ", k, new[k])
            return 1
        BUDGET.write_text(json.dumps({
            "comment": "Functions over the limits in tools/metrics.py. This list may only shrink.",
            "limits": {"lines": MAX_LINES, "cc": MAX_CC},
            "functions": dict(sorted(new.items()))}, indent=1) + "\n")
        print(f"wrote {BUDGET.relative_to(ROOT)}: {len(new)} entries")
    else:
        report(files, a.top)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
