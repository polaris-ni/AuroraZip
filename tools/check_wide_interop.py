#!/usr/bin/env python3
"""check_wide_interop.py -- reverse check for the read-only wide formats (T1.6).

The cab/rpm/deb/iso/cpio/ar readers have no writer in this product, so the fixture
direction is "independent producer -> our reader". `make_wide_corpus.py` is that producer,
and this gate holds the same files against a second independent decoder: bsdtar/libarchive
(which reads CAB, RPM-through-cpio, ar, cpio and ISO 9660 with Joliet/Rock Ridge).

Both sides are compared against the generator's ground truth, so a fixture that only our
reader agrees with cannot pass: the unit tests assert our reader's listing/payloads, and
this script asserts libarchive's listing/payloads for the same bytes.

Usage: check_wide_interop.py <repo-root>
Exit code 0 on success, 1 on any mismatch, and a skip (0) when bsdtar is unavailable.
"""

import pathlib
import shutil
import struct
import subprocess
import sys
import zlib

ALPHA = b"AuroraZip wide-format cross-check line. " * 120
BETA = bytes(range(256)) * 12
GAMMA = b""
DICT_BLOCK = (b"AuroraZip dictionary history line. " * 2048)[:32 * 1024]
MULTI_FIRST = (b"multi-extent first chunk. " * 128)[:2048]
MULTI = MULTI_FIRST + b"second chunk tail"


def lzx_payload(size: int) -> bytes:
    """Mirror of make_wide_corpus.lzx_payload: the LZX fixtures' plaintext."""
    phrase = b"AuroraZip LZX corpus: the quick brown fox jumps over the lazy dog.\n"
    data = bytearray()
    state = 0x2545F491
    while len(data) < size:
        if len(data) % 8192 < 4096:
            data += phrase
            continue
        state = (state * 1103515245 + 12345) & 0xFFFFFFFF
        byte = (state >> 16) & 0xFF
        data.append(0xB0 if byte == 0xE8 else byte)
    data = data[:size]
    for pos in range(1024, size - 16, 3072):
        value = (pos * 2654435761) & 0x3FFFF
        data[pos:pos + 5] = b"\xE8" + struct.pack("<I", value)
    return bytes(data)


def lzx_capable(tar: str, corpus: pathlib.Path) -> bool:
    """Probe whether this libarchive can decode LZX cabinets at all."""
    listing = subprocess.run([tar, "-tf", str(corpus / "cab_lzx_3files.cab")], capture_output=True)
    return b"code.bin" in (listing.stdout or b"")


def _tar_probe_ok(exe: str) -> bool:
    """Probe that a tar can actually read a PAX archive with a long path.

    Windows' built-in System32 tar.exe ships an old libarchive whose banner also
    says "libarchive" but which fails on PAX extended headers, so the version
    banner alone is not enough. Output is matched as bytes to stay independent
    of the console code page.
    """
    import io
    import os
    import tarfile
    import tempfile

    probe_name = "pax-probe-" + "f" * 120 + ".txt"
    fd, path = tempfile.mkstemp(suffix=".tar")
    os.close(fd)
    try:
        with tarfile.open(path, "w", format=tarfile.PAX_FORMAT, encoding="utf-8") as tf:
            info = tarfile.TarInfo(probe_name)
            info.size = 6
            tf.addfile(info, io.BytesIO(b"probe\n"))
        listing = subprocess.run([exe, "-tf", path], capture_output=True)
        return probe_name.encode("utf-8") in (listing.stdout or b"")
    except Exception:
        return False
    finally:
        try:
            os.remove(path)
        except OSError:
            pass


def find_tar():
    """Return a PAX-capable bsdtar, or None when no usable libarchive tool is installed."""
    candidates = []
    for name in ("bsdtar", r"C:\Windows\System32\tar.exe", "tar"):
        found = shutil.which(name)
        if found is not None and found not in candidates:
            candidates.append(found)
    for exe in candidates:
        probe = subprocess.run([exe, "--version"], capture_output=True, text=True)
        banner = (probe.stdout or probe.stderr).strip().splitlines()
        if "libarchive" in (banner[0] if banner else "") and _tar_probe_ok(exe):
            return exe
    print("SKIP check_wide_interop: PAX-capable bsdtar (libarchive) not found; checked: "
          + ", ".join(candidates))
    return None


def normalize(name: str) -> str:
    text = name.rstrip("\n")
    while text.startswith("./"):
        text = text[2:]
    if text.endswith("/") and len(text) > 1:
        text = text[:-1]
    return text


def member_key(name: str) -> str:
    """Normalized name; ar's "//" name table and "/" symbol table are not members."""
    return "" if name in ("/", "//") else name


def listing(tar: str, archive: pathlib.Path) -> tuple[dict, int]:
    result = subprocess.run([tar, "-tf", str(archive)], capture_output=True)
    if result.returncode != 0:
        print(f"FAIL: {archive.name}: libarchive cannot list it: {result.stderr.decode(errors='replace').strip()}")
        return {}, 1
    raw = {}
    for line in result.stdout.decode(errors="replace").splitlines():
        key = member_key(normalize(line))
        if key and key != ".":
            raw[key] = line
    return raw, 0


def payload(tar: str, archive: pathlib.Path, raw_name: str) -> bytes:
    result = subprocess.run([tar, "-xOf", str(archive), raw_name], capture_output=True)
    if result.returncode != 0:
        print(f"FAIL: {archive.name}: cannot extract {raw_name!r}: "
              f"{result.stderr.decode(errors='replace').strip()}")
        return b"__extract_failed__"
    return result.stdout


def cab_blocks(archive: pathlib.Path):
    """Return [(compressed, uncompressed)] CFDATA payloads of the first folder."""
    data = archive.read_bytes()
    folders = struct.unpack_from("<H", data, 26)[0]
    assert folders == 1, f"{archive.name}: expected one folder"
    start, count, _ = struct.unpack_from("<IHH", data, 36)
    blocks = []
    offset = start
    for _ in range(count):
        _csum, cb_data, cb_uncomp = struct.unpack_from("<IHH", data, offset)
        payload = data[offset + 8: offset + 8 + cb_data]
        blocks.append((payload, cb_uncomp))
        offset += 8 + cb_data
    return blocks


def check_cab_dictionary(archive: pathlib.Path) -> int:
    """The second MSZIP block must really need the first block's 32 KiB as a dictionary."""
    problems = 0
    try:
        blocks = cab_blocks(archive)
    except (OSError, struct.error, AssertionError) as error:
        print(f"FAIL: {archive.name}: cannot walk CFDATA blocks: {error}")
        return 1
    if len(blocks) != 2:
        print(f"FAIL: {archive.name}: expected two CFDATA blocks, got {len(blocks)}")
        return 1
    first = b""
    for compressed, uncompressed in blocks:
        if not compressed.startswith(b"CK"):
            print(f"FAIL: {archive.name}: MSZIP block lacks CK")
            return 1
        payload = compressed[2:]
        decoder = zlib.decompressobj(-15, zdict=first) if first else zlib.decompressobj(-15)
        first = decoder.decompress(payload) + decoder.flush()
        if len(first) != uncompressed:
            print(f"FAIL: {archive.name}: block decoded to {len(first)} bytes, expected {uncompressed}")
            return 1
    second = blocks[1][0][2:]
    try:
        zlib.decompressobj(-15).decompress(second)
        print(f"FAIL: {archive.name}: the second block decodes without the preset dictionary, "
              "so the dictionary path is not exercised")
        problems += 1
    except zlib.error:
        pass  # exactly what a decoder without the 32 KiB history sees
    if first != DICT_BLOCK:
        print(f"FAIL: {archive.name}: decoded history differs from the generator's block")
        problems += 1
    return problems


def check_archive(tar: str, path: pathlib.Path, want_names, want_payloads) -> int:
    problems = 0
    raw, listing_problems = listing(tar, path)
    problems += listing_problems
    if sorted(raw) != sorted(want_names):
        print(f"FAIL: {path.name}: listing {sorted(raw)!r} != expected {sorted(want_names)!r}")
        problems += 1
    for name, expected in want_payloads.items():
        if name not in raw:
            problems += 1
            continue
        actual = payload(tar, path, raw[name])
        if actual != expected:
            print(f"FAIL: {path.name}: payload of {name!r} differs "
                  f"(got {len(actual)} bytes, expected {len(expected)})")
            problems += 1
    return problems


def check_msi_olefile(corpus: pathlib.Path) -> int:
    """The CFB fixtures are held against the `olefile` module: a second independent
    CFB parser. MSI/CFB is outside libarchive's format set, so this is the reverse
    gate for the msi reader instead of bsdtar."""
    try:
        import olefile
    except ImportError:
        print("SKIP check_wide_interop: olefile not installed (pip install olefile)")
        return 0
    problems = 0
    for name, wanted in (
        ("msi_v3_streams.msi", {
            "SummaryInformation": b"\x05\x01\x02\x03",
            "Property/storage table": b"storage payload",
            "big.bin": bytes(range(256)) * 24,
            "small.txt": b"mini-stream payload\n",
            "empty.bin": b"",
        }),
        ("msi_v4_mini.msi", {"only.txt": b"v4 mini payload\n"}),
    ):
        path = corpus / name
        try:
            ole = olefile.OleFileIO(str(path))
        except Exception as error:  # noqa: BLE001 -- any parse failure is a gate failure
            print(f"FAIL: {name}: olefile cannot parse it: {error}")
            problems += 1
            continue
        with ole:
            got = {"/".join(parts): ole.openstream(parts).read()
                   for parts in ole.listdir(streams=True, storages=False)}
        for stream, expected in wanted.items():
            if got.get(stream) != expected:
                print(f"FAIL: {name}: olefile sees {stream!r} as "
                      f"{(got.get(stream) or b'')[:40]!r}, expected {expected[:40]!r}")
                problems += 1
        extra = set(got) - set(wanted)
        if extra:
            print(f"FAIL: {name}: olefile lists streams we do not expect: {sorted(extra)!r}")
            problems += 1
    return problems


def main() -> int:
    if len(sys.argv) != 2:
        print(__doc__)
        return 2
    root = pathlib.Path(sys.argv[1])
    corpus = root / "tests" / "corpus"
    if not corpus.is_dir():
        print(f"FAIL: corpus directory {corpus} does not exist")
        return 1
    tar = find_tar()
    if tar is None:
        return 0

    problems = 0
    problems += check_archive(tar, corpus / "cab_mszip_3files.cab",
                              ["alpha.txt", "sub/beta.bin", "gamma.txt"],
                              {"alpha.txt": ALPHA, "sub/beta.bin": BETA, "gamma.txt": GAMMA})
    problems += check_archive(tar, corpus / "cab_stored_2files.cab",
                              ["plain.txt", "nested/beta.bin"],
                              {"plain.txt": ALPHA, "nested/beta.bin": BETA})
    problems += check_archive(tar, corpus / "cab_mszip_dict.cab",
                              ["dict-a.bin", "dict-b.bin"],
                              {"dict-a.bin": DICT_BLOCK, "dict-b.bin": DICT_BLOCK})
    problems += check_cab_dictionary(corpus / "cab_mszip_dict.cab")
    if lzx_capable(tar, corpus):
        problems += check_archive(tar, corpus / "cab_lzx_3files.cab",
                                  ["code.bin", "notes.txt", "empty.bin"],
                                  {"code.bin": lzx_payload(90000), "notes.txt": lzx_payload(20000)})
        problems += check_archive(tar, corpus / "cab_lzx_w15.cab",
                                  ["wrap.bin"], {"wrap.bin": lzx_payload(70000)})
        problems += check_archive(tar, corpus / "cab_lzx_raw.cab",
                                  ["raw.bin"], {"raw.bin": lzx_payload(5000).replace(b"\xE8", b"\xE9")})
    else:
        print("SKIP: this libarchive cannot read LZX cabinets")
    problems += check_archive(tar, corpus / "rpm_gzip_3files.rpm",
                              ["alpha.txt", "sub", "sub/beta.bin", "link.txt"],
                              {"alpha.txt": ALPHA, "sub/beta.bin": BETA})
    problems += check_archive(tar, corpus / "rpm_xz_1file.rpm",
                              ["only.txt"], {"only.txt": ALPHA})
    problems += check_archive(tar, corpus / "deb_3members.deb",
                              ["debian-binary", "control.tar.gz", "data.tar.xz"],
                              {"debian-binary": b"2.0\n"})
    problems += check_archive(tar, corpus / "deb_gnu_longnames.deb",
                              ["control.tar.gz", "data.tar.xz", "a-really-long-member-name.txt"],
                              {"a-really-long-member-name.txt": b"long member payload"})
    problems += check_archive(tar, corpus / "deb_bsd_longname.deb",
                              ["a-bsd-long-member-name.txt"],
                              {"a-bsd-long-member-name.txt": b"bsd payload"})
    problems += check_archive(tar, corpus / "iso_pvd_2files.iso",
                              ["ALPHA.TXT", "SUB", "SUB/BETA.BIN"],
                              {"ALPHA.TXT": ALPHA, "SUB/BETA.BIN": BETA})
    problems += check_archive(tar, corpus / "iso_joliet_3files.iso",
                              ["alpha.txt", "gamma.txt", "sub", "sub/beta.bin"],
                              {"alpha.txt": ALPHA, "gamma.txt": GAMMA, "sub/beta.bin": BETA})
    problems += check_archive(tar, corpus / "iso_multiextent.iso",
                              ["BIG.BIN"], {"BIG.BIN": MULTI})
    problems += check_archive(tar, corpus / "iso_rockridge.iso",
                              ["link.txt", "readme.txt", "sub", "sub/deep.txt"],
                              {"readme.txt": b"rock ridge payload\n", "sub/deep.txt": b"deep\n"})
    problems += check_archive(tar, corpus / "cpio_newc_4files.cpio",
                              ["alpha.txt", "link.txt", "sub", "sub/beta.bin"],
                              {"alpha.txt": ALPHA, "sub/beta.bin": BETA})
    problems += check_archive(tar, corpus / "cpio_odc_1file.cpio",
                              ["odc.txt"], {"odc.txt": b"old ascii cpio\n"})
    problems += check_archive(tar, corpus / "ar_gnu_longnames.a",
                              ["first-object-file-name.o", "second-object-file-name.o"],
                              {"first-object-file-name.o": b"first object payload",
                               "second-object-file-name.o": b"second object payload"})

    # The framing checks are cheap and catch a fixture that "reads" only because libarchive
    # fell back to a raw filter.
    control = payload(tar, corpus / "deb_3members.deb", "control.tar.gz")
    if not control.startswith(b"\x1f\x8b"):
        print("FAIL: control.tar.gz is not gzip-framed")
        problems += 1
    data = payload(tar, corpus / "deb_3members.deb", "data.tar.xz")
    if not data.startswith(b"\xfd7zXZ\x00"):
        print("FAIL: data.tar.xz is not xz-framed")
        problems += 1

    problems += check_msi_olefile(corpus)

    if problems:
        return 1
    print("[OK] wide interop: cab/rpm/deb/iso/cpio/ar/msi fixtures agree with the independent decoders")
    return 0


if __name__ == "__main__":
    sys.exit(main())
