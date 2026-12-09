#!/usr/bin/env python3
"""check_no_cjk_literals — enforce AGENTS.md rule 11.

User-facing text must live in the i18n vocabulary (`i18n/*.json`), never as a CJK
literal inside `src/**`. Comments are the place for Chinese prose, so this gate strips
`//` and `/* */` comments (including their content) before looking for CJK code points,
and only then reports hits.

Exit 0 when clean, 1 with the offending lines otherwise. Pure stdlib.
"""

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SCOPES = [ROOT / "src", ROOT / "include"]
SUFFIXES = {".cpp", ".h", ".hpp", ".cc", ".cxx", ".mm"}

CJK_RE = re.compile(r"[\u2e80-\u9fff\uf900-\ufaff\uff00-\uffef]")


def strip_comments(text: str) -> str:
    """Return `text` with comments blanked out, keeping line numbers stable.

    Handles `//`, `/* */`, `"..."`, `'...'` and raw strings `R"delim(...)delim"` well
    enough for this repository's C++ (no exotic literals).
    """
    out = []
    i = 0
    n = len(text)
    while i < n:
        ch = text[i]
        nxt = text[i + 1] if i + 1 < n else ""
        if ch == "/" and nxt == "/":
            while i < n and text[i] != "\n":
                i += 1
            continue
        if ch == "/" and nxt == "*":
            i += 2
            while i + 1 < n and not (text[i] == "*" and text[i + 1] == "/"):
                if text[i] == "\n":
                    out.append("\n")
                i += 1
            i += 2
            continue
        if ch == "R" and nxt == '"':
            open_paren = text.find("(", i + 2)
            delim = text[i + 2 : open_paren] if open_paren != -1 else ""
            close = f'){delim}"'
            end = text.find(close, open_paren + 1) if open_paren != -1 else -1
            if end == -1:
                out.append(ch)
                i += 1
                continue
            segment = text[i : end + len(close)]
            out.append(segment)
            i = end + len(close)
            continue
        if ch in {'"', "'"}:
            quote = ch
            out.append(ch)
            i += 1
            while i < n:
                ch2 = text[i]
                out.append(ch2)
                if ch2 == "\\" and i + 1 < n:
                    out.append(text[i + 1])
                    i += 2
                    continue
                i += 1
                if ch2 == quote:
                    break
            continue
        out.append(ch)
        i += 1
    return "".join(out)


def scan_file(path: Path):
    hits = []
    try:
        raw = path.read_text(encoding="utf-8", errors="replace")
    except OSError as exc:  # pragma: no cover - unreadable file is a real error
        return [f"{path}: cannot read ({exc})"]
    code = strip_comments(raw)
    for lineno, line in enumerate(code.splitlines(), 1):
        if CJK_RE.search(line):
            hits.append(f"{path}:{lineno}: {line.strip()}")
    return hits


def main() -> int:
    hits = []
    scanned = 0
    for scope in SCOPES:
        if not scope.exists():
            continue
        for path in sorted(scope.rglob("*")):
            if path.suffix not in SUFFIXES or not path.is_file():
                continue
            scanned += 1
            hits.extend(scan_file(path))
    if hits:
        print(f"check_no_cjk_literals: {len(hits)} CJK literal(s) outside the vocabulary")
        for hit in hits:
            print(" ", hit)
        print("Fix: move the text into i18n/messages_en.json + the translation files "
              "and call az::msg::ui::*() instead (AGENTS.md rule 11).")
        return 1
    print(f"check_no_cjk_literals: ok ({scanned} source files, no CJK literals)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
