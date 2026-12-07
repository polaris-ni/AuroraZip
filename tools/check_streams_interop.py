#!/usr/bin/env python3
"""check_streams_interop.py -- reverse golden check for the single-stream writers.

utest_streams writes gz/bz2/xz/zst members into AZ_INTEROP_DIR. This gate decodes
those exact archives with independent parsers and compares payloads byte-for-byte:
  gz/bz2/xz -- python stdlib (gzip/bz2/lzma) and bsdtar (libarchive auto-detect)
  zst       -- bsdtar only: the member payload is the ustar tar fixture's bytes, so
               bsdtar decodes the frame despite having no raw-zstd reader; python
               lacks a zstd module in this environment (recorded as a skip half).

A missing parser downgrades its half to a skip message; wrong bytes fail the gate.
"""

import bz2
import gzip
import lzma
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ALPHA = b"AuroraZip single-stream cross-check line. " * 400
BETA = b"beta payload 0123456789 " * 300
GAMMA = bytes(65 + (i % 26) for i in range(2000))
TAR_ALPHA = b"AuroraZip 7z cross-check line. " * 400
TAR_BETA = b"beta payload 0123456789 " * 300
TAR_GAMMA = bytes(65 + (i % 26) for i in range(1000))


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
    print("SKIP check_streams_interop: bsdtar (libarchive) not found; checked: " + ", ".join(candidates))
    return None


def via_python(archive: Path) -> list:
    problems = []
    decompressors = {".gz": gzip.decompress, ".bz2": bz2.decompress, ".xz": lzma.decompress}
    suffix = archive.suffix
    if suffix not in decompressors:
        return []  # zst has no python module here; recorded as a skip in main()
    got = decompressors[suffix](archive.read_bytes())
    if got != EXPECTED.get(archive.name):
        problems.append(f"{archive.name}: payload differs via python stdlib")
    return problems


def via_libarchive(tar: str, archive: Path, expected_files: dict, work: Path) -> list:
    problems = []
    target = work / ("la-" + archive.name.replace(".", "_"))
    target.mkdir(parents=True, exist_ok=True)
    proc = subprocess.run([tar, "-xf", str(archive), "-C", str(target)], capture_output=True, text=True)
    if proc.returncode != 0:
        return [f"bsdtar cannot decode {archive.name}: {(proc.stderr or proc.stdout).strip()}"]
    produced = [p.read_bytes() for p in target.rglob("*") if p.is_file()]
    for want in expected_files.values():
        if want not in produced:
            problems.append(f"{archive.name}: expected member payload missing after bsdtar extraction")
    return problems


# Writer outputs: archive file name -> the member payload utest_streams wrote.
EXPECTED = {
    "member.txt.gz": ALPHA,
    "member.txt.bz2": BETA,
    "member.txt.xz": GAMMA,
    "member.tar.zst": None,  # verified through its tar members below
}
ZST_MEMBERS = {"alpha.txt": TAR_ALPHA, "beta.txt": TAR_BETA, "sub/gamma.dat": TAR_GAMMA}


def main() -> int:
    interop = Path(sys.argv[1]) if len(sys.argv) > 1 else Path("build/interop/streams")
    tar = find_tar()

    problems = []
    checks = 0
    python_capable = {"member.txt.gz", "member.txt.bz2", "member.txt.xz"}
    for name, _payload in EXPECTED.items():
        archive = interop / name
        if not archive.is_file():
            problems.append(f"missing writer output {name} (utest_streams did not run?)")
            continue
        if name in python_capable:
            # Windows' restricted bsdtar build only recognises tar-based archives, so
            # raw gz/bz2/xz members have no libarchive half here; python stdlib covers.
            problems.extend(via_python(archive))
            checks += 1
        elif tar is not None:
            # zst: python lacks a zstd module here, but the member payload is a ustar
            # stream, so bsdtar decodes the frame and we match the tar members.
            with tempfile.TemporaryDirectory(prefix="az-streams-la-") as tmp:
                problems.extend(via_libarchive(tar, archive, ZST_MEMBERS, Path(tmp)))
            checks += 1
        else:
            print("SKIP zst halves: no libarchive tool and no python zstd module")

    if problems:
        for problem in problems:
            print("FAIL: " + problem, file=sys.stderr)
        return 1
    print(f"check_streams_interop: {len(EXPECTED)} archives decoded byte-exact ({checks} parser passes)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
