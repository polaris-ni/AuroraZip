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
import struct
import subprocess
import sys
import tempfile
import zlib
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


def walk_lzma2_chunks(stream: bytes):
    """Walk an LZMA2 chunk stream, returning (unpacked total, chunk count, end ok)."""
    position = 0
    unpacked = 0
    chunks = 0
    while position < len(stream):
        control = stream[position]
        if control == 0:
            return unpacked, chunks, True
        if control < 0x80:  # uncompressed chunk: control + 2-byte size + data
            size = ((stream[position + 1] << 8) | stream[position + 2]) + 1
            unpacked += size
            chunks += 1
            position += 3 + size
            continue
        size = (((control & 0x1F) << 16) | (stream[position + 1] << 8) | stream[position + 2]) + 1
        packed = ((stream[position + 3] << 8) | stream[position + 4]) + 1
        props = 1 if control & 0x40 else 0
        unpacked += size
        chunks += 1
        position += 5 + props + packed
    return unpacked, chunks, False


def verify_chunked(archive: Path) -> list:
    """Structural check of the parallel-chunked LZMA2 archive (01 §3.1 second level).

    utest_7z writes a sidecar "<archive>.crc32" with "<crc32> <size>" of the payload.
    This gate asserts the packed stream is a multi-chunk LZMA2 stream (proof the
    chunking actually engaged) and that libarchive extracts the exact payload.
    """
    problems = []
    sidecar = archive.with_suffix(".7z.crc32")
    if not archive.is_file() or not sidecar.is_file():
        return [f"missing chunked archive or sidecar (utest_7z did not run?)"]
    blob = archive.read_bytes()
    _crc, offset, _size, _hcrc = struct.unpack("<IQQI", blob[8:32])
    # Our writer emits signature (32 bytes), then the packet stream, then the header.
    stream = blob[32:32 + offset]
    unpacked, chunks, saw_end = walk_lzma2_chunks(stream)
    if chunks < 2:
        problems.append(f"{archive.name}: expected >= 2 LZMA2 chunks, saw {chunks} (chunking did not engage)")
    expected_crc, expected_size = (int(part) for part in sidecar.read_text().split())
    if unpacked != expected_size:
        problems.append(f"{archive.name}: chunk unpack sum {unpacked} != payload {expected_size}")
    if not saw_end:
        problems.append(f"{archive.name}: LZMA2 stream lacks the end-of-data marker")
    return problems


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

        # The chunked archive's payload is too large to inline as a constant; verify
        # it through its sidecar CRC plus the structural chunk walk.
        chunked = interop / "lzma2_chunked.7z"
        problems.extend(verify_chunked(chunked))
        if chunked.is_file() and tar is not None:
            target = work / "lzma2_chunked"
            target.mkdir(parents=True, exist_ok=True)
            proc = subprocess.run([tar, "-xf", str(chunked), "-C", str(target)],
                                  capture_output=True, text=True)
            if proc.returncode != 0:
                problems.append(f"libarchive cannot decode {chunked.name}: "
                                f"{(proc.stderr or proc.stdout).strip()}")
            else:
                payload = (target / "big.bin").read_bytes()
                expected_crc, expected_size = (int(part) for part in
                                               (interop / "lzma2_chunked.7z.crc32").read_text().split())
                if len(payload) != expected_size:
                    problems.append(f"{chunked.name}: extracted size {len(payload)} != {expected_size}")
                if zlib.crc32(payload) & 0xFFFFFFFF != expected_crc:
                    problems.append(f"{chunked.name}: extracted payload CRC differs")

    if problems:
        for problem in problems:
            print("FAIL: " + problem, file=sys.stderr)
        return 1
    print(f"check_7z_libarchive: {len(expected_archives())} archives decoded byte-exact via libarchive "
          "+ chunked-LZMA2 structural check")
    return 0


if __name__ == "__main__":
    sys.exit(main())
