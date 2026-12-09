#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Every header in include/nanolance/ has a row in docs/HEADERS.md (public / extension / internal),
and every public header is included by nanolance/nanolance.hpp.

  python3 tools/check_headers.py
"""
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
TIERS = {"public", "extension", "internal"}


def main() -> int:
    rows = dict(re.findall(r"^\| `([\w.]+)` \| (\w+) \|", (ROOT / "docs/HEADERS.md").read_text(), re.M))
    headers = {p.name for p in (ROOT / "include/nanolance").iterdir() if p.suffix in (".h", ".hpp")}
    umbrella = (ROOT / "include/nanolance/nanolance.hpp").read_text()
    problems = [f"docs/HEADERS.md: no row for include/nanolance/{h}" for h in sorted(headers - rows.keys())]
    problems += [f"docs/HEADERS.md: {h} is not in include/nanolance/" for h in sorted(rows.keys() - headers)]
    problems += [f"docs/HEADERS.md: {h}: unknown tier '{t}'" for h, t in rows.items() if t not in TIERS]
    problems += [f"nanolance.hpp does not include public header {h}" for h, t in sorted(rows.items())
                 if t == "public" and h != "nanolance.hpp" and f'"nanolance/{h}"' not in umbrella]
    for p in problems:
        print(p)
    count = {t: sum(1 for v in rows.values() if v == t) for t in sorted(TIERS)}
    print(f"header check: {len(headers)} headers {count}, {len(problems)} problem(s)")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
