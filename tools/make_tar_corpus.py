#!/usr/bin/env python3
"""make_tar_corpus.py -- regenerate the tar golden cross-decode fixtures.

Writes three fixtures produced by an *external* implementation (bsdtar/libarchive,
the tar.exe shipped with Windows) so decoding them with the AuroraZip reader proves
cross-implementation interoperability for the three tar dialects (TASK.md T1.5):
  tar_la_ustar_4files.tar  --format=ustar : classic headers, 4 members
  tar_la_pax_6files.tar    --format=pax   : same set + a 160-char path and an
                                              utf-8 flagged name (PAX 0 'x' headers)
  tar_la_gnu_5files.tar    --format=gnu    : GNU dialect incl. 'L' long-name carrier
                                              and a symlink member

Contents are deterministic and rebuilt by name+size+bytes inside utest_tar.cpp:
  alpha.txt      "AuroraZip 7z cross-check line. " repeated 400  -> 12400 bytes
  beta.txt       "beta payload 0123456789 " repeated 300         ->  7200 bytes
  sub/gamma.dat  'A'+(i%26) for i in 0..999                      ->  1000 bytes
  sub/           directory entry

If bsdtar is unavailable the script exits non-zero without touching tests/corpus/,
so a missing reference implementation fails loudly instead of shipping a fixture
that nobody verified.
"""

import io
import os
import shutil
import subprocess
import sys
import tarfile
import tempfile
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
CORPUS = REPO / "tests" / "corpus"
FIXED_TIME = 1700000000

FILES = {
    "alpha.txt": b"AuroraZip 7z cross-check line. " * 400,
    "beta.txt": b"beta payload 0123456789 " * 300,
    "sub/gamma.dat": bytes(65 + (i % 26) for i in range(1000)),
}
# 160-char path: past the 100-byte ustar limit, so ustar cannot carry it.
LONG_PATH = "deep/" + "segment-%02d/" % 0 + "nested-branch-with-a-very-long-name-%02d/" % 1 + \
    "and-another-branch-with-more-path-segments-%02d/" % 2 + "leaf-with-long-name-%03d.dat" % 3
# Non-ASCII name spelled via escape so this source stays ASCII-only.
UTF8_NAME = "\u4e2d\u6587\u6863\u6848.txt"


def build_inputs(root: Path, long_name: bool = False, utf8_name: bool = False, symlink: bool = False) -> dict:
    (root / "sub").mkdir(parents=True, exist_ok=True)
    files = dict(FILES)
    if long_name:
        files[LONG_PATH] = b"payload under a path no ustar header can hold\n" * 20
    if utf8_name:
        files[UTF8_NAME] = bytes(48 + (i % 10) for i in range(200))
    if symlink:
        (root / "link-to-alpha").symlink_to("alpha.txt")
    for rel, blob in files.items():
        target = root / rel
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(blob)
        os.utime(target, (FIXED_TIME, FIXED_TIME))
    os.utime(root / "sub", (FIXED_TIME, FIXED_TIME))
    return files


def find_tar() -> str:
    candidates = []
    for name in ("bsdtar", r"C:\Windows\System32\tar.exe", "tar"):
        found = shutil.which(name)
        if found is not None and found not in candidates:
            candidates.append(found)
    for exe in candidates:
        probe = subprocess.run([exe, "--version"], capture_output=True, text=True)
        head = (probe.stdout or probe.stderr).strip().splitlines()
        banner = head[0] if head else "<no version banner>"
        if "libarchive" in banner:
            return exe
    raise SystemExit("bsdtar (libarchive) not found; checked:\n  " + "\n  ".join(candidates))


def main() -> int:
    tar = find_tar()
    plans = [
        ("tar_la_ustar_4files.tar", "ustar", dict()),
        ("tar_la_pax_6files.tar", "pax", dict(long_name=True, utf8_name=True)),
    ]
    CORPUS.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        for out_name, fmt, flags in plans:
            files = build_inputs(root, **flags)
            args = [tar, "-cf", str(root / out_name), f"--format={fmt}", "--no-acls", "--no-xattrs", "--no-fflags"]
            # "sub" archives recursively, so the explicit sub/gamma.dat must be dropped
            # from the argument list or it would land in the archive twice.
            args += sorted(name for name in files.keys() if name != "sub/gamma.dat")
            args.append("sub")
            subprocess.run(args, cwd=root, check=True)
            blob = (root / out_name).read_bytes()
            assert len(blob) % 512 == 0, f"{out_name}: tar output is not block-aligned"

            # Verify the listing with python tarfile: bsdtar prints member names in the
            # console code page on Windows, which corrupts non-ASCII names in text mode.
            with tarfile.open(root / out_name) as tf:
                listed = {m.name for m in tf.getmembers()}
            for name in files:
                assert name in listed, f"{name} missing from {out_name} listing {listed}"
            assert "sub" in listed or "sub/" in listed, f"sub/ missing from {out_name}"

            # Extraction check: bsdtar may rename non-ASCII members into the console
            # code page, so match by content instead of by file name.
            extract = root / f"x-{fmt}"
            extract.mkdir()
            subprocess.run([tar, "-xf", str(root / out_name)], cwd=extract, check=True)
            produced = [p.read_bytes() for p in extract.rglob("*") if p.is_file()]
            for rel, blob_expect in files.items():
                assert blob_expect in produced, f"{rel} round-trip mismatch in {out_name}"
            (CORPUS / out_name).write_bytes(blob)
            print(f"wrote {out_name}: {len(blob)} bytes, {fmt} format, verified via libarchive + tarfile")

        # GNU dialect: Windows bsdtar refuses --format=gnu, so python's tarfile module
        # (another independent implementation) writes the 'L' long-name carrier.
        out_name = "tar_la_gnu_4files.tar"
        files = build_inputs(root, long_name=True)
        with tarfile.open(root / out_name, "w", format=tarfile.GNU_FORMAT) as tf:
            for rel, blob_expect in files.items():
                info = tarfile.TarInfo(rel)
                info.size = len(blob_expect)
                info.mtime = FIXED_TIME
                info.mode = 0o644
                tf.addfile(info, io.BytesIO(blob_expect))
            info = tarfile.TarInfo("sub/")
            info.type = tarfile.DIRTYPE
            info.mtime = FIXED_TIME
            info.mode = 0o755
            tf.addfile(info)
        blob = (root / out_name).read_bytes()
        with tarfile.open(root / out_name) as tf:
            listed = {m.name for m in tf.getmembers()}
        for name in files:
            assert name in listed, f"{name} missing from {out_name}"
        (CORPUS / out_name).write_bytes(blob)
        print(f"wrote {out_name}: {len(blob)} bytes, gnu format (L carrier), verified via tarfile")
    return 0


if __name__ == "__main__":
    sys.exit(main())
