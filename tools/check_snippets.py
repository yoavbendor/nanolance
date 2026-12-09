#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Keep documentation code blocks identical to compiled, tested source.

In a Markdown file, put a marker line right before a fenced code block:

    <!-- snippet: tests/recipes.cpp#tlv -->
    ```cpp
    ...
    ```

The block must equal the region between `// [snippet:tlv]` and `// [/snippet:tlv]` in that source
file, dedented (the source is built and run by ctest).

  python3 tools/check_snippets.py           # check: exit 1 if any block differs or is missing
  python3 tools/check_snippets.py --write   # rewrite the blocks from the source
"""
from __future__ import annotations

import pathlib
import re
import sys
import textwrap

ROOT = pathlib.Path(__file__).resolve().parent.parent
DOCS = ["README.md", *sorted(p.relative_to(ROOT).as_posix() for p in (ROOT / "docs").glob("*.md"))]
MARKER = re.compile(r"^<!-- snippet: (\S+)#(\w+) -->\s*$")


def region(src: pathlib.Path, name: str) -> str:
    text = src.read_text()
    m = re.search(rf"^[ \t]*// \[snippet:{name}\]\n(.*?)^[ \t]*// \[/snippet:{name}\]",
                  text, re.S | re.M)
    if not m:
        raise KeyError(f"{src.relative_to(ROOT)} has no [snippet:{name}] region")
    return textwrap.dedent(m.group(1)).rstrip("\n")


def process(md: pathlib.Path, write: bool) -> list[str]:
    lines = md.read_text().split("\n")
    out, problems, i, n_markers = [], [], 0, 0
    while i < len(lines):
        out.append(lines[i])
        m = MARKER.match(lines[i])
        if not m:
            i += 1
            continue
        n_markers += 1
        where = f"{md.relative_to(ROOT)}:{i + 1}"
        try:
            want = region(ROOT / m.group(1), m.group(2))
        except (KeyError, FileNotFoundError) as e:
            problems.append(f"{where}: {e}")
            i += 1
            continue
        if i + 1 >= len(lines) or not lines[i + 1].startswith("```"):
            problems.append(f"{where}: marker must be followed by a ``` code block")
            i += 1
            continue
        end = i + 2
        while end < len(lines) and not lines[end].startswith("```"):
            end += 1
        have = "\n".join(lines[i + 2:end])
        if have != want:
            problems.append(f"{where}: block differs from {m.group(1)}#{m.group(2)}")
        out.append(lines[i + 1])
        out.extend((want if write else have).split("\n"))
        out.append(lines[end] if end < len(lines) else "```")
        i = end + 1
    if write and out != lines:
        md.write_text("\n".join(out))
    return problems


def main(argv) -> int:
    write = "--write" in argv
    problems = []
    for rel in DOCS:
        problems += process(ROOT / rel, write)
    if write:
        bad = [p for p in problems if "differs" not in p]
        for p in bad:
            print(p)
        print(f"snippets rewritten; {len(bad)} problem(s)")
        return 1 if bad else 0
    for p in problems:
        print(p)
    print(f"snippet check: {len(problems)} problem(s)"
          + ("  (run: python3 tools/check_snippets.py --write)" if problems else ""))
    return 1 if problems else 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))
