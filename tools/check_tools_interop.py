#!/usr/bin/env python3
"""Cross-check the tool layer against independent implementations.

Four sections, all driven by fixtures the C++ tests leave behind:

* digests -- the manifest written by `utest_hash` is compared with Python's own hashlib
  (md5 / sha1 / sha256) and zlib.crc32. BLAKE3 has no stdlib implementation; when the
  optional `blake3` module is importable the digest is verified too, otherwise the section
  reports it as skipped rather than pretending it matched.
* zip comment -- `utest_tools` leaves a zip whose comment was patched in place; Python's
  zipfile must read the same bytes and still consider the archive intact.
* benchmark export -- the JSON/CSV written by `utest_benchmark` are parsed with the
  stdlib parsers, and the ratios inside are re-derived from the byte counts, so a
  hand-formatted report that disagrees with itself is caught.
* repair -- the truncated archive Python must refuse and the repaired one it must read
  entry by entry, with `testzip()` proving the CRCs.

Usage: check_tools_interop.py <interop-root>
Exit code 0 on success, 1 on any mismatch.
"""

import csv
import hashlib
import json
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


def check_benchmark_export(root: pathlib.Path) -> int:
    json_path = root / "benchmark.json"
    csv_path = root / "benchmark.csv"
    if not json_path.is_file() or not csv_path.is_file():
        fail(f"missing benchmark fixtures under {root}")
        return 1
    problems = 0
    try:
        data = json.loads(json_path.read_text(encoding="ascii"))
    except ValueError as error:
        fail(f"benchmark.json is not valid JSON: {error}")
        return 1

    if data.get("codec") != "deflate":
        fail(f"benchmark codec is {data.get('codec')!r}, expected deflate")
        problems += 1
    if data.get("chunk_bytes") != 1 << 20:
        fail("benchmark chunk size is not the fixed 1 MiB")
        problems += 1
    blocks = data.get("blocks", [])
    names = [block.get("block") for block in blocks]
    if names != ["compressible", "incompressible", "mixed"]:
        fail(f"benchmark block order is {names!r}")
        problems += 1
    total_input = data.get("input_bytes", 0)
    summed = 0
    for block in blocks:
        packed = block.get("packed_bytes", 0)
        source = block.get("input_bytes", 0)
        summed += source
        if source <= 0 or packed <= 0:
            fail(f"{block.get('block')}: empty measurement")
            problems += 1
            continue
        if abs(block.get("ratio", 0) - packed / source) > 0.01:
            fail(f"{block.get('block')}: ratio {block.get('ratio')} does not match {packed}/{source}")
            problems += 1
        for key in ("compress_mbps", "decompress_mbps"):
            if block.get(key, 0) <= 0:
                fail(f"{block.get('block')}: {key} is not positive")
                problems += 1
    if total_input != summed:
        fail(f"benchmark total input {total_input} != sum of blocks {summed}")
        problems += 1
    if blocks and blocks[0].get("ratio", 1) >= blocks[1].get("ratio", 0):
        fail("the compressible block does not compress better than the random one")
        problems += 1

    with csv_path.open(encoding="ascii", newline="") as handle:
        rows = list(csv.DictReader(handle))
    if len(rows) != 4:
        fail(f"benchmark.csv has {len(rows)} rows, expected header + 3 blocks + total")
        problems += 1
    elif rows[-1].get("block") != "total":
        fail("benchmark.csv has no total row")
        problems += 1
    elif int(rows[-1]["input_bytes"]) != summed:
        fail("benchmark.csv total row disagrees with the JSON total")
        problems += 1
    return problems


def check_repair(root: pathlib.Path) -> int:
    import zipfile

    truncated = root / "truncated.zip"
    repaired = root / "repaired.zip"
    damaged = root / "damaged-repaired.zip"
    for path in (truncated, repaired, damaged):
        if not path.is_file():
            fail(f"missing repair fixture {path}")
            return 1

    problems = 0
    # The "damage" has to be real from Python's point of view, or the case proves nothing.
    try:
        with zipfile.ZipFile(truncated):
            pass
        fail("python could open the truncated archive, so the fixture is not damaged")
        problems += 1
    except (zipfile.BadZipFile, OSError):
        pass

    try:
        with zipfile.ZipFile(repaired) as archive:
            broken = archive.testzip()
            names = sorted(archive.namelist())
            first = archive.read("keep-a.txt")
            second = archive.read("keep-b.txt")
    except (zipfile.BadZipFile, KeyError, OSError) as error:
        fail(f"python cannot read the repaired archive: {error}")
        return problems + 1
    if broken is not None:
        fail(f"entry {broken} fails the CRC check in the repaired archive")
        problems += 1
    if names != ["keep-a.txt", "keep-b.txt"]:
        fail(f"repaired listing is {names!r}")
        problems += 1
    if first != b"alpha payload":
        fail("the repaired content differs from the original payload")
        problems += 1
    if second != b"b" * 3000:
        fail("the repaired large entry differs byte-wise")
        problems += 1

    try:
        with zipfile.ZipFile(damaged) as archive:
            broken = archive.testzip()
            names = sorted(archive.namelist())
    except (zipfile.BadZipFile, OSError) as error:
        fail(f"python cannot read the lossy repair: {error}")
        return problems + 1
    if broken is not None:
        fail(f"entry {broken} is damaged in the lossy repair")
        problems += 1
    if names != ["first.txt", "last.txt"]:
        fail(f"lossy repair kept {names!r}, expected the two healthy entries")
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
    problems += check_benchmark_export(root / "benchmark")
    problems += check_repair(root / "repair")
    if problems:
        return 1
    print("[OK] tool interop: digests, zip comment, benchmark export and repair agree with independent tools")
    return 0


if __name__ == "__main__":
    sys.exit(main())
