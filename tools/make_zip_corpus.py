#!/usr/bin/env python3
"""make_zip_corpus.py -- regenerate the zip golden cross-decode fixture.

Writes tests/corpus/zip_py_5files.zip produced by an *external* implementation
(Python's stdlib zipfile, a third parser next to libarchive and Info-ZIP) so that
decoding it with the AuroraZip reader proves cross-implementation interoperability,
the FR-FMT-01 golden contract (01 §9).

Contents are deterministic and rebuilt by name+size+bytes inside utest_zip.cpp:
  alpha.txt      "AuroraZip 7z cross-check line. " repeated 400  -> 12400 bytes (deflate)
  beta.txt       "beta payload 0123456789 " repeated 300         ->  7200 bytes (deflate)
  sub/gamma.dat  'A'+(i%26) for i in 0..999                      ->  1000 bytes (store)
  zh-utf8.txt    utf-8 flagged name, 200 patterned bytes        ->   200 bytes (store)
  sub/           directory entry

python's zipfile emits the UTF-8 name flag for the non-ASCII member, exercising the
FR-FMT-07 read path. All date_time values are pinned, so the archive bytes are
reproducible run-to-run (unlike a bsdtar fixture, which encodes access times).
"""

import os
import sys
import zipfile
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
OUT = REPO / "tests" / "corpus" / "zip_py_5files.zip"

# 2023-11-14 22:13:20 UTC == Unix 1700000000, an even second the DOS field can hold.
FIXED_DATE = (2023, 11, 14, 22, 13, 20)


def build_inputs() -> dict:
    return {
        "alpha.txt": b"AuroraZip 7z cross-check line. " * 400,
        "beta.txt": b"beta payload 0123456789 " * 300,
        "sub/gamma.dat": bytes(65 + (i % 26) for i in range(1000)),
        # Non-ASCII name written via escape so the source file stays ASCII-only.
        "\u4e2d\u6587.txt": bytes(48 + (i % 10) for i in range(200)),
    }


def write_member(zf: zipfile.ZipFile, name: str, blob: bytes, compress: int):
    info = zipfile.ZipInfo(name, date_time=FIXED_DATE)
    info.compress_type = compress
    info.external_attr = 0o644 << 16
    zf.writestr(info, blob)


def main() -> int:
    files = build_inputs()
    os.makedirs(OUT.parent, exist_ok=True)
    with zipfile.ZipFile(OUT, "w") as zf:
        write_member(zf, "alpha.txt", files["alpha.txt"], zipfile.ZIP_DEFLATED)
        write_member(zf, "beta.txt", files["beta.txt"], zipfile.ZIP_DEFLATED)
        dir_info = zipfile.ZipInfo("sub/", date_time=FIXED_DATE)
        dir_info.compress_type = zipfile.ZIP_STORED
        dir_info.external_attr = (0o40755 << 16) | 0x10
        zf.writestr(dir_info, b"")
        write_member(zf, "sub/gamma.dat", files["sub/gamma.dat"], zipfile.ZIP_STORED)
        write_member(zf, "\u4e2d\u6587.txt", files["\u4e2d\u6587.txt"], zipfile.ZIP_STORED)

    # Verify with the same external implementation before shipping.
    with zipfile.ZipFile(OUT) as zf:
        names = zf.namelist()
        assert len(names) == 5, f"expected 5 members, got {names}"
        for name, blob in files.items():
            assert zf.read(name) == blob, f"{name} round-trip mismatch"
        assert zf.read("sub/") == b"", "directory member should carry no payload"

    print(f"wrote {OUT.relative_to(REPO)}: {OUT.stat().st_size} bytes, 5 members, verified via python zipfile")
    return 0


if __name__ == "__main__":
    sys.exit(main())
