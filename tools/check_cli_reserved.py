#!/usr/bin/env python3
"""FR-CLI / SPEC 6.1 rule six gate: the short-letter reservation table is a mirror
of the declaration table.

`docs/cli-reserved.md` freezes the meaning of every published short letter.  When a
new short letter appears in `src/cli/spec.cpp`, or an old one changes category, this
gate fails until the document and the code are updated in the same batch.
"""

from __future__ import annotations

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SPEC = ROOT / "src" / "cli" / "spec.cpp"
DOC = ROOT / "docs" / "cli-reserved.md"

CALL = re.compile(r'(action_option|flag_option|value_option|enum_option|int_option)\(\s*"([^"]+)"\s*,\s*([^,]+),')
ROW = re.compile(r"\| `-([^`])` \| `--([^`]+)` \| (动作|选项) \|")


def fail(message: str) -> int:
    print(f"check_cli_reserved: {message}", file=sys.stderr)
    return 1


def spec_letters() -> dict[str, tuple[str, str]]:
    letters: dict[str, tuple[str, str]] = {}
    for kind, long_name, short in CALL.findall(SPEC.read_text(encoding="utf-8")):
        text = short.strip()
        if text == r"'\0'":
            continue
        if len(text) != 3 or not (text.startswith("'") and text.endswith("'")):
            raise ValueError(f"unrecognized short name {text!r} for --{long_name}")
        letter = text[1]
        if letter in letters:
            raise ValueError(f"short -{letter} declared twice: --{letters[letter][1]} and --{long_name}")
        letters[letter] = ("动作" if kind == "action_option" else "选项", long_name)
    return letters


def doc_letters() -> dict[str, tuple[str, str]]:
    letters: dict[str, tuple[str, str]] = {}
    for line in DOC.read_text(encoding="utf-8").splitlines():
        matched = ROW.match(line)
        if matched:
            letter, long_name, category = matched.groups()
            if letter in letters:
                raise ValueError(f"short -{letter} documented twice")
            letters[letter] = (category, long_name)
    return letters


def main() -> int:
    try:
        spec = spec_letters()
        doc = doc_letters()
    except ValueError as error:
        return fail(str(error))

    # `-V/--version` is provided by the parser framework, not declared in spec.cpp.
    spec.setdefault("V", ("选项", "version"))

    missing = sorted(set(spec) - set(doc))
    stale = sorted(set(doc) - set(spec))
    if missing:
        return fail(f"short letters missing from docs/cli-reserved.md: {missing}")
    if stale:
        return fail(f"docs/cli-reserved.md lists short letters absent from spec.cpp: {stale}")
    for letter in sorted(spec):
        if spec[letter] != doc[letter]:
            return fail(f"-{letter}: spec says {spec[letter]}, doc says {doc[letter]}")

    print(f"check_cli_reserved: {len(spec)} short letters match the declaration table")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
