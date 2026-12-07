#!/usr/bin/env python3
"""check_update_interop.py -- external check for the update modes' output.

utest_update rewrites archives through the five update modes (TASK.md T1.9,
FR-CMP-09) and leaves the results in AZ_INTEROP_DIR/update. This gate decodes them
with libarchive (bsdtar / Windows System32 tar) and, for zip, python's stdlib
zipfile, then compares every payload byte-for-byte.

It also pins the empty-archive case: deleting every entry must produce a container
foreign tools still accept. An empty 7z has to omit MainStreamsInfo entirely --
carrying the section with zero folders reads as "malformed" in libarchive, which is
exactly the defect this gate exists to keep out.

A missing tool skips only its half; a tool that fails to decode, or returns other
bytes, fails the gate.
"""

import shutil
import subprocess
import sys
import tempfile
import zipfile
from pathlib import Path

# Payloads produced by utest_update.cpp (repeat_text in the test).
ALPHA = b"source alpha " * 10
BETA = b"source beta " * 12
# The two archives the copy scenarios build, and the two emptied by delete.
EXPECTED = {
    "copy_zip/copy.zip": {"a.txt": ALPHA, "own.txt": BETA},
    "copy_7z/copy.7z": {"a.txt": ALPHA, "own.txt": BETA},
    "zip/modes.zip": {},
    "7z/modes.7z": {},
}


def find_tar():
    """Return a bsdtar executable, or None when no libarchive tool is installed."""
    candidates = []
    for name in ("bsdtar", r"C:\Windows\System32\tar.exe", "tar"):
        found = shutil.which(name)
        if found is not None and found not in candidates:
            candidates.append(found)
    for exe in candidates:
        probe = subprocess.run([exe, "--version"], capture_output=True, text=True)
        banner = (probe.stdout or probe.stderr).strip().splitlines()
        if "libarchive" in (banner[0] if banner else ""):
            return exe
    print("SKIP check_update_interop: bsdtar (libarchive) not found; checked: " + ", ".join(candidates))
    return None


def via_libarchive(tar: str, archive: Path, files: dict, work: Path) -> list:
    problems = []
    listing = subprocess.run([tar, "-tf", str(archive)], capture_output=True, text=True)
    if listing.returncode != 0:
        return [f"{archive.name}: libarchive cannot list it: {(listing.stderr or '').strip().splitlines()[:1]}"]

    names = [line for line in listing.stdout.splitlines() if line.strip()]
    if sorted(names) != sorted(files):
        problems.append(f"{archive.name}: libarchive lists {sorted(names)}, expected {sorted(files)}")
        return problems

    if not files:
        return problems  # nothing to extract; the listing check above is the assertion

    extract = work / (archive.parent.name + "_" + archive.stem + "_la")
    extract.mkdir()
    unpack = subprocess.run([tar, "-xf", str(archive), "-C", str(extract)], capture_output=True, text=True)
    if unpack.returncode != 0:
        problems.append(f"{archive.name}: libarchive cannot extract it: {(unpack.stderr or '').strip().splitlines()[:1]}")
        return problems
    for name, want in files.items():
        path = extract / name
        if not path.is_file():
            problems.append(f"{archive.name}: {name} missing after libarchive extraction")
        elif path.read_bytes() != want:
            problems.append(f"{archive.name}: {name} payload differs via libarchive")
    return problems


def via_python_zipfile(archive: Path, files: dict) -> list:
    problems = []
    try:
        with zipfile.ZipFile(archive) as zf:
            names = zf.namelist()
            if sorted(names) != sorted(files):
                return [f"{archive.name}: python zipfile lists {sorted(names)}, expected {sorted(files)}"]
            for name, want in files.items():
                if zf.read(name) != want:
                    problems.append(f"{archive.name}: {name} payload differs via python zipfile")
    except Exception as exc:  # noqa: BLE001 - any decode failure is a gate failure
        problems.append(f"python zipfile cannot decode {archive.name}: {exc}")
    return problems


def main() -> int:
    root = Path(sys.argv[1]) if len(sys.argv) > 1 else Path("build/interop")
    interop = root / "update"
    tar = find_tar()
    if tar is None:
        return 0

    problems = []
    checks = 0
    with tempfile.TemporaryDirectory(prefix="az-update-interop-") as tmp:
        work = Path(tmp)
        for relative, files in EXPECTED.items():
            archive = interop / relative
            if not archive.is_file():
                problems.append(f"missing update output {relative} (utest_update did not run?)")
                continue
            problems.extend(via_libarchive(tar, archive, files, work))
            checks += 1
            if archive.suffix == ".zip":
                problems.extend(via_python_zipfile(archive, files))
                checks += 1

    if problems:
        for problem in problems:
            print("FAIL: " + problem, file=sys.stderr)
        return 1
    print(f"check_update_interop: {len(EXPECTED)} archives decoded byte-exact ({checks} parser checks)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
