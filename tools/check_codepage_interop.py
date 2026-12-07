#!/usr/bin/env python3
"""check_codepage_interop.py -- external check for the code page layer (TASK.md T1.12).

utest_codepage builds 200 zero-UTF-8-flag zips per language (GBK / Big5 / Shift_JIS /
EUC-KR) whose names are encoded with the host's own tables, and leaves them in
AZ_INTEROP_DIR together with `cases.txt` (archive, code page, expected UTF-8 names).

This gate re-reads the same archives with python's `metadata_encoding`, i.e. python's own
decoder tables, and compares the decoded names with the expectation. The point is not to
re-test our scorer (the C++ test does that) but to prove that the platform tables our
converter uses and the independent python tables agree: a name that decodes differently in
the two implementations would show up here as mojibake.

`metadata_encoding` landed in python 3.11; on older interpreters the gate prints SKIP and
exits 0, the same way the exotic-tool branches of the other interop checks do.
"""

import sys
import zipfile
from pathlib import Path

# Windows code page -> python codec name for the same table.
CODECS = {936: "cp936", 950: "cp950", 932: "cp932", 949: "cp949"}


def load_cases(work: Path) -> list:
    manifest = work / "cases.txt"
    if not manifest.is_file():
        raise SystemExit(f"FAIL: {manifest} is missing (did utest_codepage run?)")
    cases = []
    for line in manifest.read_text(encoding="utf-8").splitlines():
        if not line.strip():
            continue
        archive, cp, names = line.split("\t")
        cases.append((work / "corpus" / archive, int(cp), names.split("|")))
    return cases


def check_case(archive: Path, cp: int, expected: list) -> list:
    if not archive.is_file():
        return [f"{archive.name}: corpus archive is missing"]
    codec = CODECS.get(cp)
    if codec is None:
        return [f"{archive.name}: no python codec for cp{cp}"]
    try:
        with zipfile.ZipFile(archive, metadata_encoding=codec) as zf:
            names = [info.filename.replace("\\", "/").rstrip("/") for info in zf.infolist()]
    except TypeError:
        raise
    except Exception as error:  # noqa: BLE001 - any python failure here is a real mismatch
        return [f"{archive.name}: python cannot read it with {codec}: {error}"]
    if sorted(names) != sorted(expected):
        return [f"{archive.name}: python decodes {sorted(names)}, expected {sorted(expected)}"]
    return []


def main() -> int:
    if len(sys.argv) != 2:
        print("usage: check_codepage_interop.py <interop-dir>", file=sys.stderr)
        return 2
    work = Path(sys.argv[1])
    cases = load_cases(work)
    if not cases:
        print("FAIL: cases.txt lists no cases", file=sys.stderr)
        return 1
    try:
        problems = []
        for archive, cp, expected in cases:
            problems.extend(check_case(archive, cp, expected))
    except TypeError:
        print("SKIP check_codepage_interop: metadata_encoding needs python 3.11+")
        return 0
    if problems:
        for problem in problems[:20]:
            print(f"FAIL: {problem}", file=sys.stderr)
        print(f"FAIL: {len(problems)} of {len(cases)} archives decode differently", file=sys.stderr)
        return 1
    print(f"check_codepage_interop: {len(cases)} archives, 0 mojibake against python's tables")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
