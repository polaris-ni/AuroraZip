#!/usr/bin/env python3
"""make_7z_corpus.py -- regenerate the 7z golden cross-decode fixture.

Writes tests/corpus/sevenz_la_4files.7z produced by an *external* implementation
(libarchive / bsdtar, the same tar.exe shipped on Windows 11) so that decoding it
with the AuroraZip reader proves cross-implementation interoperability, the FR-FMT-01
golden contract (01 §9). Our own 7z writer does not exist yet, so a foreign producer
is the only honest source for this fixture.

Contents are deterministic and rebuilt by name+size+bytes inside utest_7z.cpp:
  alpha.txt      "AuroraZip 7z cross-check line. " repeated 400  -> 12400 bytes
  beta.txt       "beta payload 0123456789 " repeated 300         ->  7200 bytes
  sub/gamma.dat  'A'+(i%26) for i in 0..999                      ->  1000 bytes
  sub/           directory entry

If bsdtar is unavailable the script exits non-zero without touching tests/corpus/,
so a missing reference implementation fails loudly instead of shipping a fixture
that nobody verified.
"""

import hashlib
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
OUT = REPO / "tests" / "corpus" / "sevenz_la_4files.7z"
SIG = bytes([0x37, 0x7A, 0xBC, 0xAF, 0x27, 0x1C])  # 7z magic (01 §2 probe)


def build_inputs(root: Path) -> dict:
    (root / "sub").mkdir(parents=True)
    files = {
        "alpha.txt": (b"AuroraZip 7z cross-check line. " * 400),
        "beta.txt": b"beta payload 0123456789 " * 300,
        "sub/gamma.dat": bytes(65 + (i % 26) for i in range(1000)),
    }
    # libarchive also encodes creation/access time, which cannot be pinned portably;
    # the payload and decoded mtime stay stable even if the archive bytes differ.
    fixed_time = 1700000000
    for rel, blob in files.items():
        (root / rel).write_bytes(blob)
        os.utime(root / rel, (fixed_time, fixed_time))
    os.utime(root / "sub", (fixed_time, fixed_time))
    return files


def find_tar() -> str:
    # Windows 11 ships bsdtar as System32\tar.exe, but a Git Bash / MSYS tar on PATH
    # is GNU tar and cannot write 7zip. Probe by version and require libarchive: a
    # wrong implementation must fail loudly rather than produce a bogus fixture.
    candidates = []
    for name in ("bsdtar", r"C:\Windows\System32\tar.exe", "tar"):
        found = shutil.which(name)
        if found is not None and found not in candidates:
            candidates.append(found)

    seen = []
    for exe in candidates:
        probe = subprocess.run([exe, "--version"], capture_output=True, text=True)
        head = (probe.stdout or probe.stderr).strip().splitlines()
        banner = head[0] if head else "<no version banner>"
        seen.append(f"{exe}: {banner}")
        if "libarchive" in banner:
            return exe
    raise SystemExit("bsdtar (libarchive) not found; checked:\n  " + "\n  ".join(seen))


def main() -> int:
    tar = find_tar()
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        files = build_inputs(root)
        target = root / "golden.7z"
        subprocess.run(
            [tar, "-cf", str(target), "--format=7zip", "alpha.txt", "beta.txt", "sub"],
            cwd=root, check=True,
        )
        blob = target.read_bytes()
        if not blob.startswith(SIG):
            raise SystemExit("produced file lacks the 7z signature")

        # Verify with the same external implementation before shipping: list must show
        # all four members, and extraction must return byte-identical payloads.
        listing = subprocess.run([tar, "-tf", str(target)], cwd=root,
                                 capture_output=True, text=True, check=True).stdout.split()
        for name in ("alpha.txt", "beta.txt", "sub/gamma.dat", "sub/"):
            assert name in listing, f"{name} missing from archive listing {listing}"

        extract = root / "x"
        extract.mkdir()
        subprocess.run([tar, "-xf", str(target)], cwd=extract, check=True)
        for rel, blob_expect in files.items():
            got = (extract / rel).read_bytes()
            assert got == blob_expect, f"{rel} round-trip mismatch"

    OUT.parent.mkdir(parents=True, exist_ok=True)
    OUT.write_bytes(blob)
    print(f"wrote {OUT.relative_to(REPO)}: {len(blob)} bytes, "
          f"sha256 {hashlib.sha256(blob).hexdigest()[:16]}, verified via libarchive")
    return 0


if __name__ == "__main__":
    sys.exit(main())
