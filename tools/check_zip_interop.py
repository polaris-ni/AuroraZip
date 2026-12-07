#!/usr/bin/env python3
"""check_zip_interop.py -- reverse golden check for the zip writer.

utest_zip writes every codec/solidity combination into AZ_INTEROP_DIR. This gate
decodes those exact archives with TWO independent parsers -- libarchive (bsdtar /
Windows System32 tar) and python's stdlib zipfile -- and compares the payloads
byte-for-byte. Together with utest_zip reading the python-zipfile-produced
tests/corpus/zip_py_5files.zip, this covers both directions of the FR-FMT-01
cross-decode contract (01 §9).

A missing implementation downgrades its half to a skip message, never a silent
pass; a present implementation that cannot decode an archive, or returns
different bytes, fails the gate.
"""

import shutil
import subprocess
import sys
import tempfile
import zipfile
from pathlib import Path

ALPHA = b"AuroraZip 7z cross-check line. " * 400
BETA = b"beta payload 0123456789 " * 300
GAMMA = bytes(65 + (i % 26) for i in range(1000))
STANDARD = {"alpha.txt": ALPHA, "beta.txt": BETA, "sub/gamma.dat": GAMMA}
EMPTY_FILE = {"empty.txt": b"", "data.txt": BETA}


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
    print("SKIP check_zip_interop: bsdtar (libarchive) not found; checked: " + ", ".join(candidates))
    return None


def expected_archives():
    """(name, expected files, libarchive-applicable) per writer output."""
    names = []
    for codec in ("store", "deflate", "bzip2"):
        for mode in ("plain", "solid"):
            names.append((f"{codec}_{mode}.zip", STANDARD, True))
    # specials.zip carries a symlink member: foreign tools materialise symlinks
    # inconsistently on Windows (bsdtar refuses outright), so only the zipfile
    # parser verifies it; the self-roundtrip in utest_zip covers the rest.
    names.append(("specials.zip", EMPTY_FILE, False))
    return names


def via_libarchive(tar: str, archive: Path, files: dict, work: Path) -> list:
    problems = []
    target = work / ("la-" + archive.stem)
    target.mkdir(parents=True, exist_ok=True)
    proc = subprocess.run([tar, "-xf", str(archive), "-C", str(target)], capture_output=True, text=True)
    if proc.returncode != 0:
        return [f"libarchive cannot decode {archive.name}: {(proc.stderr or proc.stdout).strip()}"]
    for rel, want in files.items():
        got_path = target / rel
        if not got_path.is_file():
            problems.append(f"{archive.name}: {rel} absent after libarchive extraction")
        elif got_path.read_bytes() != want:
            problems.append(f"{archive.name}: {rel} payload differs via libarchive")
    return problems


def via_python_zipfile(archive: Path, files: dict, expect_link: bool) -> list:
    problems = []
    try:
        with zipfile.ZipFile(archive) as zf:
            names = set(zf.namelist())
            if expect_link and "link" not in names:
                problems.append(f"{archive.name}: symlink member absent from the listing")
            for rel, want in files.items():
                if rel not in names:
                    problems.append(f"{archive.name}: {rel} absent from the python zipfile listing")
                    continue
                if zf.read(rel) != want:
                    problems.append(f"{archive.name}: {rel} payload differs via python zipfile")
    except Exception as exc:  # noqa: BLE001 - any decode failure is a gate failure
        problems.append(f"python zipfile cannot decode {archive.name}: {exc}")
    return problems


def main() -> int:
    interop = Path(sys.argv[1]) if len(sys.argv) > 1 else Path("build/interop/zip")
    tar = find_tar()

    problems = []
    checks = 0
    for name, files, libarchive_ok in expected_archives():
        archive = interop / name
        if not archive.is_file():
            problems.append(f"missing writer output {name} (utest_zip did not run?)")
            continue
        if tar is not None and libarchive_ok:
            with tempfile.TemporaryDirectory(prefix="az-zip-la-") as tmp:
                problems.extend(via_libarchive(tar, archive, files, Path(tmp)))
            checks += 1
        problems.extend(via_python_zipfile(archive, files, expect_link=not libarchive_ok))
        checks += 1

    if problems:
        for problem in problems:
            print("FAIL: " + problem, file=sys.stderr)
        return 1
    print(f"check_zip_interop: {len(expected_archives())} archives decoded byte-exact "
          f"({checks} independent parser passes)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
