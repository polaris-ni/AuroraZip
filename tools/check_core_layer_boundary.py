#!/usr/bin/env python3
"""check_core_layer_boundary — enforce AGENTS.md rule 1 / invariant I-1.

The AuroraZip compression engine must be self-contained: `src/core/**`, `src/api/**`
and `include/az/**` may not include any aurora header. The engine carries its own
container + codec stack (codespec/DESIGN.md AZ-DES-03), so this is a hard gate.

Exit 0 when clean, 1 with the offending lines otherwise. Pure stdlib, runs on every
platform the repository targets.
"""

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

# Directories that must stay aurora-free. GUI/CLI may touch the framework; these may not.
ENGINE_SCOPES = [
    ROOT / "src" / "core",
    ROOT / "src" / "api",
    ROOT / "src" / "pa",
    ROOT / "include" / "az",
]

INCLUDE_RE = re.compile(r'^\s*#\s*include\s*[<"]([^>"]+)[>"]')
AURORA_RE = re.compile(r"(^|/)aurora(/|\.h$)|\baudk/|\bAURORA_[A-Z]")

# Whitelist: nothing today; kept explicit so an accidental broad match is visible.
ALLOWED = set()


def scan_file(path: Path):
    hits = []
    try:
        text = path.read_text(encoding="utf-8", errors="replace")
    except OSError as exc:  # pragma: no cover - unreadable file is a real error
        return [f"{path}: cannot read ({exc})"]
    for lineno, line in enumerate(text.splitlines(), 1):
        match = INCLUDE_RE.match(line)
        if not match:
            continue
        header = match.group(1)
        if header in ALLOWED:
            continue
        if AURORA_RE.search(header):
            hits.append(f"{path.relative_to(ROOT)}:{lineno}: {line.strip()}")
    return hits


def main() -> int:
    problems = []
    checked = 0
    for scope in ENGINE_SCOPES:
        if not scope.exists():
            continue
        for path in sorted(scope.rglob("*")):
            if path.suffix not in {".h", ".hpp", ".cpp", ".cc", ".inl"}:
                continue
            checked += 1
            problems.extend(scan_file(path))

    if problems:
        print("check_core_layer_boundary: engine scopes must not include aurora headers")
        for line in problems:
            print("  " + line)
        print(f"  ({len(problems)} violation(s) across {checked} file(s))")
        return 1

    print(f"check_core_layer_boundary: OK ({checked} engine files, zero aurora includes)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
