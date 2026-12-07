#!/usr/bin/env python3
"""check_extract_interop.py -- external check for the extraction side (TASK.md T1.11).

utest_extract leaves a small corpus in AZ_INTEROP_DIR: archives plus the tree our
extractor wrote for a given layout mode, described by `cases.txt` (mode, archive, out).

This gate re-derives the smart/here/named/flat mapping from specification 01 §4 with
python's own stdlib readers (zipfile / tarfile), then compares the resulting name set
and every payload byte against the tree on disk. Two independent implementations of the
same rule are the point: a matching pair of mistakes is very unlikely.

A missing archive or a missing output tree fails; nothing is skipped here, because the
corpus is produced by our own test binary rather than by an installed tool.
"""

import sys
import tarfile
import zipfile
from pathlib import Path


def load_cases(work: Path) -> list:
    manifest = work / "cases.txt"
    if not manifest.is_file():
        raise SystemExit(f"FAIL: {manifest} is missing (did utest_extract run?)")
    cases = []
    for line in manifest.read_text(encoding="utf-8").splitlines():
        if not line.strip():
            continue
        mode, archive, out = line.split("\t")
        cases.append((mode, work / archive, work / out))
    return cases


def archive_members(archive: Path):
    """Return (files, dirs) as posix relative names."""
    files = {}
    dirs = set()
    if archive.suffix == ".zip":
        with zipfile.ZipFile(archive) as zf:
            for info in zf.infolist():
                name = info.filename.rstrip("/")
                if not name:
                    continue
                if info.is_dir():
                    dirs.add(name)
                else:
                    files[name] = zf.read(info)
    elif archive.suffix == ".tar":
        with tarfile.open(archive) as tf:
            for member in tf.getmembers():
                name = member.name.rstrip("/")
                if not name:
                    continue
                if member.isdir():
                    dirs.add(name)
                elif member.isfile():
                    handle = tf.extractfile(member)
                    files[name] = handle.read() if handle is not None else b""
    else:
        raise SystemExit(f"FAIL: unsupported corpus format {archive.suffix}")
    return files, dirs


def plan_prefix(mode: str, files: dict, dirs: set, archive: Path) -> str:
    """Re-derive the wrapper prefix from specification 01 §4."""
    stem = archive.stem
    if mode in ("here", "flat"):
        return ""
    if mode == "named":
        return stem + "/"
    if mode != "smart":
        raise SystemExit(f"FAIL: unknown layout mode {mode!r}")
    roots = {}
    for name in list(files) + list(dirs):
        root, sep, _ = name.partition("/")
        is_dir = bool(sep) or name in dirs
        roots[root] = roots.get(root, False) or is_dir
    if len(roots) == 1 and next(iter(roots.values())):
        return ""
    return stem + "/"


def expected_target(mode: str, name: str, prefix: str) -> str:
    if mode == "flat":
        return name.rsplit("/", 1)[-1]
    return prefix + name


def check_case(mode: str, archive: Path, out: Path) -> list:
    problems = []
    if not archive.is_file():
        return [f"{archive.name}: corpus archive is missing"]
    if not out.is_dir():
        return [f"{out.name}: extraction output is missing"]
    files, dirs = archive_members(archive)
    prefix = plan_prefix(mode, files, dirs, archive)

    wanted_files = {expected_target(mode, name, prefix): payload for name, payload in files.items()}
    wanted_dirs = {expected_target(mode, name, prefix) for name in dirs} if mode != "flat" else set()

    actual_files = set()
    for path in out.rglob("*"):
        if path.is_file():
            actual_files.add(path.relative_to(out).as_posix())
    if actual_files != set(wanted_files):
        problems.append(f"{out.name}: file set {sorted(actual_files)} != expected {sorted(wanted_files)}")

    for name, payload in wanted_files.items():
        path = out / name
        if not path.is_file():
            continue  # already reported by the set comparison
        if path.read_bytes() != payload:
            problems.append(f"{out.name}: {name} payload differs from the archive")

    for name in sorted(wanted_dirs):
        if not (out / name).is_dir():
            problems.append(f"{out.name}: directory {name} was not created")

    return problems


def main() -> int:
    if len(sys.argv) != 2:
        print("usage: check_extract_interop.py <interop-dir>", file=sys.stderr)
        return 2
    work = Path(sys.argv[1])
    problems = []
    cases = load_cases(work)
    if not cases:
        problems.append("cases.txt lists no cases")
    for mode, archive, out in cases:
        problems.extend(check_case(mode, archive, out))
    if problems:
        for problem in problems:
            print(f"FAIL: {problem}", file=sys.stderr)
        return 1
    print(f"check_extract_interop: {len(cases)} layouts match an independent re-derivation")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
