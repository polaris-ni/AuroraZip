#!/usr/bin/env python3
"""check_codespec_xref.py -- codespec internal links must resolve (AGENTS.md 3.1).

Every relative markdown link inside `codespec/` is resolved against the file
that carries it. Anchors are checked for existence only at file level: a link
to a section that was renamed is caught by review, while a dangling file link
(a document that moved or never existed) is caught here and blocks the gate.
"""

import argparse
import re
import sys
from pathlib import Path

LINK = re.compile(r"\[[^\]]*\]\(([^)\s]+)\)")


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--root", type=Path,
                        default=Path(__file__).resolve().parent.parent)
    args = parser.parse_args()
    root = args.root.resolve()
    codespec = root / "codespec"
    if not codespec.is_dir():
        print("FAIL check_codespec_xref: codespec/ is missing")
        return 1

    failures = []
    checked = 0
    docs = sorted(codespec.rglob("*.md"))
    agents = root / "AGENTS.md"
    if agents.is_file():
        docs.insert(0, agents)
    for doc in docs:
        text = doc.read_text(encoding="utf-8", errors="replace")
        for target in LINK.findall(text):
            if target.startswith(("http://", "https://", "mailto:", "#", "aurora:")):
                continue
            path_part = target.split("#", 1)[0]
            if not path_part:
                continue
            checked += 1
            resolved = (doc.parent / path_part).resolve()
            if not resolved.exists():
                # 文档习惯写仓库相对路径（AGENTS.md 规则 12）；两种口径都接受。
                resolved = (root / path_part).resolve()
            if not resolved.exists():
                failures.append(f"{doc.relative_to(root)} -> {target}")

    for failure in failures:
        print(f"FAIL {failure}")
    if failures:
        print(f"FAIL check_codespec_xref: {len(failures)} dangling link(s) of {checked}")
        return 1
    print(f"PASS check_codespec_xref: {checked} relative links resolve")
    return 0


if __name__ == "__main__":
    sys.exit(main())
