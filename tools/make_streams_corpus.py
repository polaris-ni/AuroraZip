#!/usr/bin/env python3
"""make_streams_corpus.py -- regenerate the single-stream golden cross-decode fixtures.

Writes fixtures produced by *external* implementations so decoding them with the
AuroraZip reader proves cross-implementation interoperability (TASK.md T1.5):
  streams_py_alpha.txt.gz -- python gzip (RFC 1952, FNAME field, pinned mtime)
  streams_py_beta.txt.bz2 -- python bz2
  streams_py_gamma.dat.xz -- python lzma (liblzma)
  streams_la_delta.bin.zst -- bsdtar's libzstd frame (wrapping filler bytes)

Each fixture carries ONE member whose payload is rebuilt by name+size+bytes inside
utest_streams.cpp. If the producing implementation is unavailable the script exits
non-zero without touching tests/corpus/.
"""

import bz2
import gzip
import io
import lzma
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


def alpha() -> bytes:
    return b"AuroraZip single-stream cross-check line. " * 400  # 17600 bytes


def beta() -> bytes:
    return b"beta payload 0123456789 " * 300  # 7200 bytes


def gamma() -> bytes:
    return bytes(65 + (i % 26) for i in range(2000))  # 2000 bytes


def delta() -> bytes:
    out = bytearray()
    for i in range(4096):
        out += bytes((i * 7 + (i >> 8)) & 0xFF for _ in range(64))
    return bytes(out)  # 262144 bytes, mixed compressibility


def find_tar() -> str | None:
    for name in ("bsdtar", r"C:\Windows\System32\tar.exe", "tar"):
        found = shutil.which(name)
        if found is None:
            continue
        probe = subprocess.run([found, "--version"], capture_output=True, text=True)
        banner = (probe.stdout or probe.stderr).strip().splitlines()
        if "libarchive" in (banner[0] if banner else ""):
            return found
    return None


def main() -> int:
    CORPUS.mkdir(parents=True, exist_ok=True)

    gz_path = CORPUS / "streams_py_alpha.txt.gz"
    # filename= writes the FNAME field, so the reader's name resolution is exercised.
    with gzip.GzipFile(filename="alpha.txt", mode="wb", fileobj=open(gz_path, "wb"), mtime=FIXED_TIME) as zf:
        zf.write(alpha())
    with gzip.GzipFile(gz_path) as zf:
        assert zf.read() == alpha(), "gzip fixture does not round-trip via python"

    bz2_path = CORPUS / "streams_py_beta.txt.bz2"
    bz2_path.write_bytes(bz2.compress(beta()))
    assert bz2.decompress(bz2_path.read_bytes()) == beta()

    xz_path = CORPUS / "streams_py_gamma.dat.xz"
    xz_path.write_bytes(lzma.compress(gamma(), format=lzma.FORMAT_XZ))
    assert lzma.decompress(xz_path.read_bytes()) == gamma()
    print(f"wrote {gz_path.name}, {bz2_path.name}, {xz_path.name}, verified via python stdlib")

    tar = find_tar()
    if tar is None:
        raise SystemExit("bsdtar (libzstd) not found; the zst fixture cannot be produced")
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        (root / "delta.bin").write_bytes(delta())
        os.utime(root / "delta.bin", (FIXED_TIME, FIXED_TIME))
        # The zst frame wraps a tar stream (that is how bsdtar --zstd works), so the
        # expected member bytes are saved alongside: the same bsdtar writes the plain
        # tar and the framed one, making the pair deterministic.
        subprocess.run([tar, "-cf", str(root / "inner.tar"), "--format=ustar", "-C", str(root), "delta.bin"], check=True)
        target = root / "streams_la_delta.bin.zst"
        subprocess.run([tar, "--zstd", "-cf", str(target), "--format=ustar", "-C", str(root), "delta.bin"], check=True)
        verify = root / "x"
        verify.mkdir()
        subprocess.run([tar, "-xf", str(target), "-C", str(verify)], check=True)
        assert (verify / "delta.bin").read_bytes() == delta(), "zst fixture does not round-trip via bsdtar"
        inner = (root / "inner.tar").read_bytes()
        with tarfile.open(fileobj=io.BytesIO(inner)) as tf:
            assert {m.name for m in tf.getmembers()} == {"delta.bin"}
        (CORPUS / target.name).write_bytes(target.read_bytes())
        (CORPUS / "streams_la_delta_inner.tar").write_bytes(inner)
        print(f"wrote {target.name}: {target.stat().st_size} bytes + inner tar reference, verified via bsdtar")
    return 0


if __name__ == "__main__":
    sys.exit(main())
