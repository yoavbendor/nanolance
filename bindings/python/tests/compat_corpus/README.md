# Backward-compatibility corpus

One directory per writer and version (`pylance-12.0.0`, `pylance-15.0.0`, `nanolance-0.2.0`, ...), each with
small datasets of the shapes in `tools/compat_corpus.py` and `expected.json`: the rows (as a digest), the
indices and the row count its writer read back.

`../test_compat_corpus.py` checks every directory on every build: nanolance reads each dataset as recorded,
changes a copy, and the installed pylance reopens that copy and agrees (CI runs it under pylance 12.0.0 and
the newest stable pylance).

**A directory is never rewritten**: it stands for what that writer wrote, bugs included (nanolance 0.2.0's
fragment reuse index is labelled index_version 3, for example, and must stay readable). Add a new one for each
Lance release nanolance catches up with and for each nanolance release:

    python3 tools/compat_corpus.py --engine lance     --out bindings/python/tests/compat_corpus
    python3 tools/compat_corpus.py --engine nanolance --out bindings/python/tests/compat_corpus

A nanolance directory is written with the released nanolance (the one in the directory's name), before the
change that the new release makes.
