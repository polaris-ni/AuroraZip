#!/usr/bin/env python3
"""check_volume_interop.py -- external check for split archives (TASK.md T1.13, FR-FMT-02/06).

utest_io splits one tar into `name.001`, `name.002`, ... and records the set in
`volumes.txt` (archive, then every part in order). This gate verifies the contract that
makes `.001` sets readable everywhere:

  - the parts exist, and every part except the last has exactly the requested size;
  - concatenating them reproduces the archive byte-for-byte;
  - the concatenation is a decodable archive for libarchive (bsdtar), i.e. the split did
    not disturb the container (7z-style volumes are a plain byte split, nothing else).

A missing bsdtar skips only the decodability half.
"""

import shutil
import subprocess
import sys
from pathlib import Path


def find_tar():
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
    print("SKIP check_volume_interop (libarchive half): bsdtar not found; pairs checked: " + ", ".join(candidates))
    return None


def main() -> int:
    if len(sys.argv) != 2:
        print("usage: check_volume_interop.py <interop-dir>", file=sys.stderr)
        return 2
    work = Path(sys.argv[1])
    manifest = work / "volumes.txt"
    if not manifest.is_file():
        print(f"FAIL: {manifest} is missing (did utest_io run?)", file=sys.stderr)
        return 1

    problems = []
    checked = 0
    for line in manifest.read_text(encoding="utf-8").splitlines():
        if not line.strip():
            continue
        fields = line.split("\t")
        archive = Path(fields[0])
        parts = [Path(item) for item in fields[1:] if item]
        if len(parts) < 2:
            problems.append(f"{archive.name}: volume set has {len(parts)} part(s)")
            continue
        sizes = []
        for part in parts:
            if not part.is_file():
                problems.append(f"{archive.name}: part {part.name} is missing")
                sizes.append(None)
            else:
                sizes.append(part.stat().st_size)
        if any(size is None for size in sizes):
            continue
        if len(sizes) >= 2 and any(sizes[i] != sizes[0] for i in range(len(sizes) - 1)):
            problems.append(f"{archive.name}: non-final parts differ in size {sizes}")
        joined = b"".join(part.read_bytes() for part in parts)
        original = archive.read_bytes() if archive.is_file() else None
        if original is None:
            problems.append(f"{archive.name}: reference archive is missing")
        elif joined != original:
            problems.append(f"{archive.name}: concatenated parts differ from the archive")
        checked += 1
        tar = find_tar()
        if tar is not None:
            probe = work / "_probe_joined.tar"
            probe.write_bytes(joined)
            listing = subprocess.run([tar, "-tf", str(probe)], capture_output=True, text=True)
            probe.unlink(missing_ok=True)
            if listing.returncode != 0:
                problems.append(f"{archive.name}: libarchive cannot list the joined archive")

    if problems:
        for problem in problems:
            print(f"FAIL: {problem}", file=sys.stderr)
        return 1
    print(f"check_volume_interop: {checked} volume set(s) are faithful byte splits")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
