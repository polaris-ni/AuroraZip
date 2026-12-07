#!/usr/bin/env python3
"""make_wide_corpus.py -- produce the read-only wide-format corpus (TASK.md T1.6).

The wide-format readers (cab / rpm / deb) have no writer in this product, so their
fixtures must come from somewhere else. This script plays the role the external
producers play elsewhere in the tree (``make_zip_corpus.py`` uses Python's zipfile):

* cab  -- hand-assembled CFHEADER/CFFOLDER/CFFILE/CFDATA records; the payload of a
  MSZIP folder is a sequence of ``CK`` + raw-deflate blocks, which is exactly what
  Microsoft's makecab emits. Two folders exist: one MSZIP (two CFDATA blocks, so the
  block boundary is exercised) and one stored.
* rpm  -- lead + signature header + main header (NAME/VERSION/PAYLOADCOMPRESSOR tags)
  + gzip/xz payload, where the payload is a ``newc`` cpio archive.
* deb  -- a ``!<arch>`` archive with the three members a real Debian package has,
  plus one fixture that uses the GNU ``//`` long-name table.

Everything is deterministic (fixed timestamps, fixed payloads), so the committed
files stay byte-stable and ``check_wide_interop.py`` can hold them against bsdtar.

Usage: make_wide_corpus.py <output-dir>   (default: tests/corpus)
"""

import gzip
import io
import lzma
import os
import struct
import sys
import zlib

ALPHA = b"AuroraZip wide-format cross-check line. " * 120
BETA = bytes(range(256)) * 12
GAMMA = b""

DOS_DATE = ((2024 - 1980) << 9) | (1 << 5) | 2   # 2024-01-02
DOS_TIME = (3 << 11) | (4 << 5) | 1              # 03:04:02


def align4(buffer: bytes) -> bytes:
    return buffer + b"\x00" * ((-len(buffer)) % 4)


def cab_header(files, folders, coff_files, total):
    out = bytearray()
    out += b"MSCF"
    out += struct.pack("<I", 0)          # reserved1
    out += struct.pack("<I", total)      # cbCabinet
    out += struct.pack("<I", 0)          # reserved2
    out += struct.pack("<I", coff_files)  # coffFiles
    out += struct.pack("<I", 0)          # reserved3
    out += struct.pack("<BBHHHH", 3, 1, len(folders), len(files), 0, 0x1234)
    out += struct.pack("<H", 0)          # iCabinet
    for start, blocks, kind in folders:
        out += struct.pack("<IHH", start, blocks, kind)
    return bytes(out)


def cab_file(name, size, offset, folder, attrs=0x20):
    encoded = name.encode("utf-8") + b"\x00"
    return struct.pack("<IIHHHH", size, offset, folder, DOS_DATE, DOS_TIME, attrs) + encoded


def msizip_block(data: bytes, zdict=None) -> bytes:
    """One CFDATA block: 'CK' plus a raw deflate stream.

    With ``zdict`` the stream is allowed to reference the previous 32 KiB of plaintext,
    which is how makecab uses MSZIP; a decoder without the preset dictionary cannot
    reproduce the bytes then.
    """
    if zdict is None:
        compressor = zlib.compressobj(9, zlib.DEFLATED, -15)
    else:
        compressor = zlib.compressobj(9, zlib.DEFLATED, -15, 8, zlib.Z_DEFAULT_STRATEGY, zdict=zdict)
    return b"CK" + compressor.compress(data) + compressor.flush()


def make_cab(path, entries, msizip=True, dictionary=False):
    """Write one folder holding `entries` [(name, payload)], optionally split in blocks."""
    folder_start_placeholder = 0
    file_table_offsets = []
    file_records = bytearray()
    folder_bytes = b""
    offset = 0
    for name, payload in entries:
        file_records += cab_file(name, len(payload), offset, 0)
        offset += len(payload)
    header_size = 36 + 8 * 1
    coff_files = header_size
    data_start = coff_files + len(file_records)

    blocks = []
    cursor = 0
    history = b""
    stream_data = b"".join(payload for _, payload in entries)
    chunk = 32 * 1024  # MS-CAB caps one CFDATA block at 32 KiB uncompressed
    while cursor < len(stream_data) or not blocks:
        piece = stream_data[cursor:cursor + chunk]
        cursor += len(piece)
        if msizip:
            zdict = history[-32768:] if (dictionary and history) else None
            packed = msizip_block(piece, zdict)
            history += piece
        else:
            packed = piece
        # cbData counts the compressed bytes only; the 8-byte CFDATA header is separate.
        blocks.append(struct.pack("<IHH", 0, len(packed), len(piece)) + packed)

    folder_bytes = b"".join(blocks)
    total = data_start + len(folder_bytes)
    header = cab_header(entries, [(data_start, len(blocks), 1 if msizip else 0)], coff_files, total)
    with open(path, "wb") as handle:
        handle.write(header)
        handle.write(bytes(file_records))
        handle.write(folder_bytes)


def cpio_newc(entries):
    """entries: [(name, payload, mode)]. Directories and symlinks carry mode only."""
    out = bytearray()
    ino = 1
    for name, payload, mode in entries:
        raw_name = name.encode("utf-8") + b"\x00"
        header = b"070701"
        fields = [ino, mode, 0, 0, 1, 1700000000, len(payload), 0, 0, 0, 0, len(raw_name), 0]
        for value in fields:
            header += f"{value:08x}".encode("ascii")
        out += header
        out += raw_name
        out += b"\x00" * ((-len(out)) % 4)
        out += payload
        out += b"\x00" * ((-len(out)) % 4)
        ino += 1
    trailer = b"TRAILER!!!\x00"
    fields = [0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, len(trailer), 0]
    header = b"070701" + b"".join(f"{v:08x}".encode("ascii") for v in fields)
    out += header
    out += trailer
    out += b"\x00" * ((-len(out)) % 4)
    return bytes(out)


def rpm_header(tags):
    """tags: [(tag, type, value_bytes)] with STRING type 6 and INT32 type 4."""
    data = bytearray()
    indexes = bytearray()
    # RPM headers are big-endian on disk, which is what libarchive's rpm filter
    # reads (archive_be32dec on the count/size fields).
    for tag, kind, value in tags:
        indexes += struct.pack(">IIII", tag, kind, len(data), 1)
        data += value
    header = bytearray()
    header += b"\x8e\xad\xe8\x01"
    header += b"\x00\x00\x00\x00"
    header += struct.pack(">II", len(tags), len(data))
    header += indexes
    header += data
    header += b"\x00" * ((-len(header)) % 8)
    return bytes(header)


def make_rpm(path, entries, compressor="gzip"):
    payload = cpio_newc(entries)
    if compressor == "gzip":
        payload = gzip.compress(payload, mtime=0)
    elif compressor == "xz":
        payload = lzma.compress(payload, format=lzma.FORMAT_XZ, check=lzma.CHECK_CRC64)
    lead = bytearray(96)
    lead[0:4] = b"\xed\xab\xee\xdb"
    lead[4] = 3
    lead[5] = 0
    struct.pack_into("<H", lead, 6, 0)     # binary package
    struct.pack_into("<H", lead, 8, 1)     # x86_64 arch number placeholder
    lead[10:10 + 10] = b"aurorazip\x00"
    struct.pack_into("<H", lead, 76, 1)    # Linux
    struct.pack_into("<H", lead, 78, 5)    # signature type 5
    signature = rpm_header([])
    main = rpm_header([
        (1000, 6, b"aurora-wide\x00"),
        (1001, 6, b"1.0\x00"),
        (1125, 6, compressor.encode("ascii") + b"\x00"),
    ])
    with open(path, "wb") as handle:
        handle.write(bytes(lead))
        handle.write(signature)
        handle.write(main)
        handle.write(payload)


def ar_member(name, payload, mode=0o644, mtime=1700000000):
    header = name.encode("ascii").ljust(16) if len(name) <= 15 else b""
    if not header:
        raise ValueError("long names go through the '//' table")
    header += f"{mtime}".encode("ascii").ljust(12)
    header += b"0".ljust(6)
    header += b"0".ljust(6)
    header += f"{mode:o}".encode("ascii").ljust(8)
    header += f"{len(payload)}".encode("ascii").ljust(10)
    header += b"`\n"
    assert len(header) == 60
    out = header + payload
    if len(payload) % 2:
        out += b"\n"
    return out


def make_deb(path, members):
    out = bytearray(b"!<arch>\n")
    for name, payload in members:
        out += ar_member(name, payload)
    with open(path, "wb") as handle:
        handle.write(bytes(out))


def ar_member_bsd(name, payload, mode=0o644, mtime=1700000000):
    """BSD ar long name: the name is the leading bytes of the data (#1/<len>)."""
    raw_name = name.encode("ascii")
    body = raw_name + payload
    header = f"#1/{len(raw_name)}".encode("ascii").ljust(16)
    header += f"{mtime}".encode("ascii").ljust(12)
    header += b"0".ljust(6)
    header += b"0".ljust(6)
    header += f"{mode:o}".encode("ascii").ljust(8)
    header += f"{len(body)}".encode("ascii").ljust(10)
    header += b"`\n"
    assert len(header) == 60
    out = header + body
    if len(body) % 2:
        out += b"\n"
    return out


def make_deb_bsd_longname(path):
    out = bytearray(b"!<arch>\n")
    out += ar_member_bsd("a-bsd-long-member-name.txt", b"bsd payload")
    with open(path, "wb") as handle:
        handle.write(bytes(out))


def make_deb_gnu_longname(path):
    """GNU ar long-name table: '//' member holds names, members reference '/<offset>'."""
    names = b"control.tar.gz/\n" + b"data.tar.xz/\n" + b"a-really-long-member-name.txt/\n"
    out = bytearray(b"!<arch>\n")
    out += ar_member("//", names)
    out += ar_member("/0", b"control tar placeholder")
    out += ar_member("/16", b"data tar placeholder")
    out += ar_member("/29", b"long member payload")
    with open(path, "wb") as handle:
        handle.write(bytes(out))


def main() -> int:
    out_dir = sys.argv[1] if len(sys.argv) > 1 else "tests/corpus"
    os.makedirs(out_dir, exist_ok=True)

    make_cab(os.path.join(out_dir, "cab_mszip_3files.cab"),
             [("alpha.txt", ALPHA), ("sub/beta.bin", BETA), ("gamma.txt", GAMMA)], msizip=True)
    make_cab(os.path.join(out_dir, "cab_stored_2files.cab"),
             [("plain.txt", ALPHA), ("nested/beta.bin", BETA)], msizip=False)
    dictionary_block = (b"AuroraZip dictionary history line. " * 2048)[:32 * 1024]
    make_cab(os.path.join(out_dir, "cab_mszip_dict.cab"),
             [("dict-a.bin", dictionary_block), ("dict-b.bin", dictionary_block)],
             msizip=True, dictionary=True)

    rpm_entries = [
        (".", b"", 0o040755),
        ("./alpha.txt", ALPHA, 0o100644),
        ("./sub", b"", 0o040755),
        ("./sub/beta.bin", BETA, 0o100644),
        ("./link.txt", b"alpha.txt", 0o120777),
    ]
    make_rpm(os.path.join(out_dir, "rpm_gzip_3files.rpm"), rpm_entries, "gzip")
    make_rpm(os.path.join(out_dir, "rpm_xz_1file.rpm"), [("./only.txt", ALPHA, 0o100644)], "xz")

    make_deb(os.path.join(out_dir, "deb_3members.deb"), [
        ("debian-binary", b"2.0\n"),
        ("control.tar.gz", gzip.compress(b"control payload", mtime=0)),
        ("data.tar.xz", lzma.compress(b"data payload", format=lzma.FORMAT_XZ)),
    ])
    make_deb_gnu_longname(os.path.join(out_dir, "deb_gnu_longnames.deb"))
    make_deb_bsd_longname(os.path.join(out_dir, "deb_bsd_longname.deb"))
    print(f"wide corpus written to {out_dir}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
