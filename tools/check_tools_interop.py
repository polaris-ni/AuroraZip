#!/usr/bin/env python3
"""Cross-check the tool layer against independent implementations.

Two sections, both driven by fixtures the C++ tests leave behind:

* digests -- the manifest written by `utest_hash` is compared with Python's own hashlib
  (md5 / sha1 / sha256) and zlib.crc32. BLAKE3 has no stdlib implementation; when the
  optional `blake3` module is importable the digest is verified too, otherwise the section
  reports it as skipped rather than pretending it matched.
* zip comment -- `utest_tools` leaves a zip whose comment was patched in place; Python's
  zipfile must read the same bytes and still consider the archive intact.

Usage: check_tools_interop.py <interop-root>
Exit code 0 on success, 1 on any mismatch.
"""

import hashlib
import pathlib
import sys
import zlib


def fail(message: str) -> None:
    print(f"FAIL: {message}")


def check_digests(root: pathlib.Path) -> int:
    manifest = root / "digests.txt"
    fixture = root / "hash_input.bin"
    if not manifest.is_file() or not fixture.is_file():
        fail(f"missing hash fixture under {root}")
        return 1
    payload = fixture.read_bytes()
    expected = {}
    for line in manifest.read_text(encoding="ascii").splitlines():
        name, _, value = line.partition(" ")
        if name:
            expected[name] = value.strip()

    computed = {
        "crc32": format(zlib.crc32(payload) & 0xFFFFFFFF, "08x"),
        "md5": hashlib.md5(payload).hexdigest(),
        "sha1": hashlib.sha1(payload).hexdigest(),
        "sha256": hashlib.sha256(payload).hexdigest(),
    }
    try:  # optional: the CI image may not ship a BLAKE3 reference
        import blake3  # type: ignore

        computed["blake3"] = blake3.blake3(payload).hexdigest()
    except Exception:
        print("[skip] blake3: no reference module available (unit vectors still cover it)")

    problems = 0
    for name, value in computed.items():
        if name not in expected:
            fail(f"{name} missing from the manifest")
            problems += 1
            continue
        if expected[name] != value:
            fail(f"{name}: engine {expected[name]} != python {value}")
            problems += 1
    if "crc64" not in expected:
        fail("crc64 missing from the manifest")
        problems += 1
    return problems


def check_zip_comment(root: pathlib.Path) -> int:
    archive = root / "comment.zip"
    if not archive.is_file():
        fail(f"missing comment fixture {archive}")
        return 1
    import zipfile

    with zipfile.ZipFile(archive) as zf:
        comment = zf.comment
        broken = zf.testzip()
        names = zf.namelist()
    problems = 0
    # `utest_tools` leaves the UTF-8 bytes of 注释 as the final comment.
    if comment != "\u6ce8\u91ca".encode("utf-8"):
        fail(f"comment bytes differ: {comment!r}")
        problems += 1
    if broken is not None:
        fail(f"entry {broken} fails the CRC check after the comment patch")
        problems += 1
    if "a.txt" not in names:
        fail("the listing changed after the comment patch")
        problems += 1
    return problems


def main() -> int:
    if len(sys.argv) != 2:
        print(__doc__)
        return 2
    root = pathlib.Path(sys.argv[1])
    if not root.is_dir():
        print(f"FAIL: interop root {root} does not exist")
        return 1
    problems = check_digests(root / "hash")
    problems += check_zip_comment(root / "tools")
    if problems:
        return 1
    print("[OK] tool interop: digests and zip comment agree with independent implementations")
    return 0


if __name__ == "__main__":
    sys.exit(main())
