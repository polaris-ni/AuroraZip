#!/usr/bin/env python3
"""check_7z_libarchive.py -- reverse golden check for the 7z writer.

utest_7z writes every codec/solidity combination into AZ_INTEROP_DIR. This gate
extracts those exact archives with libarchive (bsdtar / Windows System32 tar)
and compares the payloads byte-for-byte. Together with utest_7z reading the
libarchive-produced tests/corpus/sevenz_la_4files.7z, this covers both
directions of the FR-FMT-01 cross-decode contract (01 §9).

An absent libarchive implementation is reported as a skip, not a pass of the
comparison itself; a present implementation that cannot decode an archive or
returns different bytes fails the gate.
"""

import shutil
import subprocess
import sys
import tempfile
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
    print("SKIP check_7z_libarchive: bsdtar (libarchive) not found; checked: " + ", ".join(candidates))
    return None


def expected_archives():
    names = []
    for codec in ("copy", "lzma", "lzma2", "ppmd", "bcj2"):
        for mode in ("plain", "solid"):
            names.append((f"{codec}_{mode}.7z", STANDARD))
    names.append(("empty-file_solid.7z", EMPTY_FILE))
    return names


def verify(tar: str, archive: Path, files: dict, work: Path) -> list:
    """Extract one archive and return a list of human-readable mismatches."""
    problems = []
    if not archive.is_file():
        return [f"missing writer output {archive.name} (utest_7z did not run?)"]

    target = work / archive.stem
    target.mkdir(parents=True, exist_ok=True)
    proc = subprocess.run(
        [tar, "-xf", str(archive), "-C", str(target)],
        capture_output=True,
        text=True,
    )
    if proc.returncode != 0:
        return [f"libarchive cannot decode {archive.name}: {(proc.stderr or proc.stdout).strip()}"]

    for rel, want in files.items():
        got_path = target / rel
        if not got_path.is_file():
            problems.append(f"{archive.name}: {rel} absent after extraction")
        elif got_path.read_bytes() != want:
            problems.append(f"{archive.name}: {rel} payload differs ({got_path.stat().st_size} vs {len(want)} bytes)")
    if "sub/gamma.dat" in files and not (target / "sub").is_dir():
        problems.append(f"{archive.name}: directory entry sub/ was not created")
    return problems


def main() -> int:
    interop = Path(sys.argv[1]) if len(sys.argv) > 1 else Path("build/interop/7z")
    tar = find_tar()
    if tar is None:
        return 0

    problems = []
    with tempfile.TemporaryDirectory(prefix="az-7z-interop-") as tmp:
        work = Path(tmp)
        for name, files in expected_archives():
            problems.extend(verify(tar, interop / name, files, work))

    if problems:
        for problem in problems:
            print("FAIL: " + problem, file=sys.stderr)
        return 1
    print(f"check_7z_libarchive: {len(expected_archives())} archives decoded byte-exact via libarchive")
    return 0


if __name__ == "__main__":
    sys.exit(main())
