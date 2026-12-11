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
* iso  -- hand-assembled volumes: a PVD+Joliet pair, a plain ISO 9660 image, a
  multi-extent file and a Rock Ridge image (NM/PX/SL, SP/RR in the root record).
* cpio -- ``newc`` and ``odc`` record streams with a directory and a symlink.
* ar   -- a static-library style archive with a GNU symbol table and long names.

Everything is deterministic (fixed timestamps, fixed payloads), so the committed
files stay byte-stable and ``check_wide_interop.py`` can hold them against bsdtar.

Usage: make_wide_corpus.py <output-dir>   (default: tests/corpus)
"""

import gzip
import io
import lzma
import os
import shutil
import struct
import subprocess
import sys
import tempfile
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


def lzx_payload(size: int) -> bytes:
    """Deterministic mixed content for LZX fixtures.

    Alternating compressible phrases and LCG noise gives the encoder both long matches
    and literal runs; the periodic ``E8`` runs give the x86 CALL transform something to
    rewrite. Every other 0xE8 is remapped, because the transform is not information
    preserving outside those runs (the decoder rewrites every occurrence it sees).
    """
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


class LzxBitWriter:
    """Writes an LZX bitstream: 16-bit little-endian words, bits filled MSB first."""

    def __init__(self) -> None:
        self.out = bytearray()
        self.acc = 0
        self.count = 0

    def bits(self, value: int, count: int) -> None:
        for shift in range(count - 1, -1, -1):
            self.acc = (self.acc << 1) | ((value >> shift) & 1)
            self.count += 1
            if self.count == 16:
                self.out += struct.pack("<H", self.acc)
                self.acc = 0
                self.count = 0

    def align16(self) -> None:
        if self.count:
            self.out += struct.pack("<H", self.acc << (16 - self.count))
            self.acc = 0
            self.count = 0

    def raw(self, data: bytes) -> None:
        assert self.count == 0, "raw bytes need a 16-bit boundary"
        self.out += data


def lzx_uncompressed_stream(data: bytes) -> bytes:
    """A whole LZX stream that is one uncompressed block (type 3).

    The stream opens with the LZX header bit: 0 means "no E8 size in this stream", which
    also switches the E8 reversal off for the payload.
    """
    writer = LzxBitWriter()
    writer.bits(0, 1)                        # stream header: E8 size absent
    writer.bits(3, 3)                        # block type: uncompressed
    writer.bits(len(data) >> 8, 16)          # 24-bit length, high half first
    writer.bits(len(data) & 0xFF, 8)
    writer.align16()
    writer.raw(struct.pack("<III", 1, 1, 1))  # R0/R1/R2 reset values
    writer.raw(data)
    if len(data) % 2:
        writer.raw(b"\x00")                  # pad to the next 16-bit boundary
    return bytes(writer.out)


def make_cab_lzx(path, entries, window_bits=21):
    """Build a real LZX cabinet with Microsoft's makecab.

    Hand-assembling LZX would need a full encoder, so the corpus uses the system
    makecab (the reference producer) and keeps the plaintext deterministic, which lets
    the test recompute the expected bytes instead of storing them.
    """
    makecab = shutil.which("makecab")
    if makecab is None:
        print(f"SKIP {os.path.basename(path)}: makecab is not available")
        return False
    with tempfile.TemporaryDirectory() as folder:
        for name, payload in entries:
            target = os.path.join(folder, os.path.basename(name))
            with open(target, "wb") as handle:
                handle.write(payload)
            os.utime(target, (1704153600, 1704153600))  # 2024-01-02T00:00:00Z
        directive = os.path.join(folder, "corpus.ddf")
        with open(directive, "w", encoding="ascii", newline="\n") as handle:
            handle.write(".Set CabinetNameTemplate=corpus.cab\n")
            handle.write(".Set DiskDirectoryTemplate=.\n")
            handle.write(".Set Cabinet=on\n")
            handle.write(".Set Compress=on\n")
            handle.write(f".Set CompressionType=LZX\n")
            handle.write(f".Set CompressionMemory={window_bits}\n")
            handle.write(".Set ReservePerCabinetSize=0\n")
            handle.write(".Set MaxDiskSize=0\n")
            handle.write(".Set RptFileName=nul\n")
            handle.write(".Set InfFileName=nul\n")
            for name, _ in entries:
                handle.write(f'"{os.path.basename(name)}"\n')
        result = subprocess.run([makecab, "/F", directive], cwd=folder, capture_output=True, text=True)
        produced = os.path.join(folder, "corpus.cab")
        if result.returncode != 0 or not os.path.exists(produced):
            print(f"SKIP {os.path.basename(path)}: makecab failed: {result.stdout.strip()} {result.stderr.strip()}")
            return False
        shutil.copyfile(produced, path)
        return True


def make_cab_lzx_raw(path, entries, window_bits=21):
    """Assemble a cabinet whose single folder holds one uncompressed LZX block."""
    stream = b"".join(payload for _, payload in entries)
    packed = lzx_uncompressed_stream(stream)
    if len(packed) > 0xFFFF:
        raise SystemExit("raw LZX probe does not fit one CFDATA block")
    file_records = bytearray()
    offset = 0
    for name, payload in entries:
        file_records += cab_file(name, len(payload), offset, 0)
        offset += len(payload)
    header_size = 36 + 8 * 1
    coff_files = header_size
    data_start = coff_files + len(file_records)
    block = struct.pack("<IHH", 0, len(packed), len(stream)) + packed
    total = data_start + len(block)
    kind = (window_bits << 8) | 3
    header = cab_header(entries, [(data_start, 1, kind)], coff_files, total)
    with open(path, "wb") as handle:
        handle.write(header)
        handle.write(bytes(file_records))
        handle.write(block)


def chm_payload(size: int, tag: bytes) -> bytes:
    """Deterministic CHM payload: `tag` repeated, one LCG byte between repeats."""
    out = bytearray()
    state = 0x13579BDF
    while len(out) < size:
        out += tag
        state = (state * 1103515245 + 12345) & 0xFFFFFFFF
        out.append((state >> 16) & 0xFF)
    return bytes(out[:size])


def chm_cword(value: int) -> bytes:
    """ITSS directory integer: 7-bit groups, most significant first, high bit continues."""
    if value < 0:
        raise ValueError("cword cannot be negative")
    groups = [value & 0x7F]
    value >>= 7
    while value:
        groups.append(value & 0x7F)
        value >>= 7
    ordered = list(reversed(groups))
    out = bytearray()
    for index, group in enumerate(ordered):
        out.append(group | 0x80 if index + 1 < len(ordered) else group)
    return bytes(out)


def chm_lzx_stream(data: bytes, reset_frames: int):
    """Pack `data` as an LZX stream of uncompressed blocks, one block per reset segment.

    The CHM LZXC transform restarts the decoder every ``reset_frames`` 32 KiB frames, and
    a reset only happens at a block boundary, so each segment is written as its own
    uncompressed block. Returns ``(stream, frame_offsets)`` where ``frame_offsets[k]`` is
    the stream byte offset at which frame *k*'s data starts -- exactly what a reset table
    stores (the reader only needs the segment entries, but the table must look real).
    """
    frame = 32768
    frames = max(1, (len(data) + frame - 1) // frame)
    stream = bytearray()
    offsets = [0] * frames
    for first in range(0, frames, reset_frames):
        last = min(first + reset_frames, frames)
        chunk = data[first * frame:min(last * frame, len(data))]
        segment_start = len(stream)
        writer = LzxBitWriter()
        writer.bits(0, 1)                        # E8 size absent
        writer.bits(3, 3)                        # block type: uncompressed
        writer.bits(len(chunk) >> 8, 16)         # 24-bit length, high half first
        writer.bits(len(chunk) & 0xFF, 8)
        writer.align16()
        writer.raw(struct.pack("<III", 1, 1, 1))  # R0/R1/R2
        data_start = len(stream) + len(writer.out)
        writer.raw(chunk)
        if len(chunk) % 2:
            writer.raw(b"\x00")                  # pad to the next 16-bit boundary
        stream += writer.out
        # A reset point is looked up by the byte offset where its block header starts;
        # frames inside the segment are only reachable by decoding from there, so their
        # entries just record where their data sits.
        offsets[first] = segment_start
        for index in range(first + 1, last):
            offsets[index] = data_start + (index - first) * frame
    return bytes(stream), offsets


CHM_DIR_GUID = bytes.fromhex("10fd017caa7bd0119e0c00a0c922e6ec")
CHM_STREAM_GUID = bytes.fromhex("11fd017caa7bd0119e0c00a0c922e6ec")
CHM_RESET_UNIT = ("::DataSpace/Storage/MSCompressed/Transform/"
                  "{7FC28940-9D31-11D0-9B27-00A0C91E9C7C}/InstanceData/ResetTable")


def _lzx_position_tables():
    """The LZX position slot tables: extra bit counts and the offset each slot starts at."""
    extra = [0, 0, 0, 0] + [max(0, (i // 2) - 1) for i in range(4, 36)] + [17] * 15
    base = [0, 1, 2, 3]
    for index in range(4, len(extra)):
        base.append(base[-1] + (1 << extra[index - 1]))
    return extra, base


def lzx_verbatim_match_stream():
    """A hand-built LZX stream with one verbatim (Huffman) block.

    The uncompressed-block fixtures cannot reach the repeated-offset cache, so this one
    spells out real Huffman-coded literals and matches. Every symbol of the main tree gets
    code length 9 -- 512 codes of 9 bits fill the code space exactly, which keeps the
    encoder to nine bits per symbol. The token list walks the LRU slots: two fresh
    offsets, then R2 (slot 2), R1 (slot 1), R0 (slot 0) and R2 again, so a decoder that
    rotates the cache differently from the reference decoders produces different bytes.
    Returns ``(stream, plaintext)``.
    """
    extra, base = _lzx_position_tables()
    plain = bytearray()
    plan = []
    r0 = r1 = r2 = 1

    def copy_match(offset, length):
        for _ in range(length):
            plain.append(plain[len(plain) - offset])

    def emit_literal(value):
        plan.append(("lit", value, 0, 0))
        plain.append(value)

    def emit_fresh(offset, length):
        nonlocal r0, r1, r2
        slot = len(base) - 1
        while base[slot] > offset + 2:
            slot -= 1
        plan.append(("match", slot, length, offset + 2 - base[slot]))
        r2, r1, r0 = r1, r0, offset
        copy_match(offset, length)

    def emit_repeat(slot, length):
        nonlocal r0, r1, r2
        offset = (r0, r1, r2)[slot]
        if slot == 1:
            r1, r0 = r0, offset
        elif slot == 2:
            # The reference decoders refill R0 and leave R1 alone for the R2 slot.
            r2, r0 = r0, offset
        plan.append(("match", slot, length, 0))
        copy_match(offset, length)

    for value in range(96):
        emit_literal(value)
    emit_fresh(48, 8)
    emit_fresh(37, 8)
    emit_repeat(2, 5)
    emit_repeat(1, 8)
    emit_repeat(0, 4)
    emit_repeat(2, 6)
    for value in (250, 251, 252):
        emit_literal(value)

    writer = LzxBitWriter()
    writer.bits(0, 1)                              # stream header: E8 size absent
    writer.bits(1, 3)                              # block type: verbatim
    writer.bits(len(plain) >> 8, 16)               # 24-bit block length, high half first
    writer.bits(len(plain) & 0xFF, 8)

    # Pretree with four 2-bit codes: symbol 0 -> 00, 1 -> 01, 8 -> 10, 16 -> 11.
    pretree_lens = [0] * 20
    for symbol in (0, 1, 8, 16):
        pretree_lens[symbol] = 2
    pretree_codes = {0: 0b00, 8: 0b10, 16: 0b11}

    def write_pretree_lens():
        for length in pretree_lens:
            writer.bits(length, 4)

    def write_lens(targets):
        for value in targets:
            writer.bits(pretree_codes[value], 2)

    write_pretree_lens()
    write_lens([8] * 256)                          # main tree 0..255: delta 0-8 -> length 9
    write_pretree_lens()
    write_lens([8] * 256)                          # main tree 256..511: same
    write_pretree_lens()
    write_lens([16, 16] + [0] * 247)               # length tree: two symbols of length 1

    for kind, value, length, extra_value in plan:
        if kind == "lit":
            writer.bits(value, 9)
        else:
            writer.bits(256 + (value << 3) + (length - 2), 9)
            if extra[value]:
                writer.bits(extra_value, extra[value])
    writer.align16()
    return bytes(writer.out), bytes(plain)


def build_chm(entries, reset_frames=2, stream_builder=None) -> bytes:
    """Assemble an ITSF v3 help file.

    ``entries`` is a list of ``(name, payload, compressed)``: names carry the ITSS leading
    slash, ``compressed`` picks the MSCompressed content stream over the data section. The
    compressed payloads are concatenated in order, which is how a real content stream
    lays them out; each entry then records its offset inside that stream.
    """
    frame = 32768
    compressed = [(name, payload) for name, payload, is_compressed in entries if is_compressed]
    stored = [(name, payload) for name, payload, is_compressed in entries if not is_compressed]

    content = b"".join(payload for _, payload in compressed)
    stream = b""
    offsets = []
    if content:
        builder = stream_builder or (lambda payload: chm_lzx_stream(payload, reset_frames))
        stream, offsets = builder(content)
    content_offsets = {}
    cursor = 0
    for name, payload in compressed:
        content_offsets[name] = cursor
        cursor += len(payload)

    blocks = len(offsets)
    span_info = struct.pack("<Q", len(content))
    reset_bytes = reset_frames * frame
    control = struct.pack("<I4sIIII", 0x1C, b"LZXC", 2, reset_bytes // 0x8000, 65536 // 0x8000, 1)
    reset_table = struct.pack("<IIIIQQQ", 2, blocks, 8, 0x28, len(content), len(stream), frame)
    reset_table += b"".join(struct.pack("<Q", value) for value in offsets)

    data = bytearray()
    spans_at = len(data)
    data += span_info
    control_at = len(data)
    data += control
    reset_at = len(data)
    data += reset_table
    if len(data) % 2:
        data.append(0)
    content_at = len(data)
    data += stream
    if len(data) % 2:
        data.append(0)
    stored_offsets = {}
    for name, payload in stored:
        stored_offsets[name] = len(data)
        data += payload

    records = [("/", 0, 0, 0)]
    for name, payload, is_compressed in entries:
        if is_compressed:
            records.append((name, 1, content_offsets[name], len(payload)))
        else:
            records.append((name, 0, stored_offsets[name], len(payload)))
    if content:
        records.append(("::DataSpace/Storage/MSCompressed/SpanInfo", 0, spans_at, len(span_info)))
        records.append(("::DataSpace/Storage/MSCompressed/ControlData", 0, control_at, len(control)))
        records.append((CHM_RESET_UNIT, 0, reset_at, len(reset_table)))
        records.append(("::DataSpace/Storage/MSCompressed/Content", 0, content_at, len(stream)))

    chunk = bytearray(struct.pack("<4sIIii", b"PMGL", 0, 0, -1, -1))
    for name, space, start, length in records:
        chunk += chm_cword(len(name.encode("utf-8")))
        chunk += name.encode("utf-8")
        chunk += chm_cword(space) + chm_cword(start) + chm_cword(length)
    free_space = 0x1000 - len(chunk)
    if free_space < 0:
        raise SystemExit("chm probe directory does not fit one 0x1000 chunk")
    struct.pack_into("<I", chunk, 4, free_space)
    chunk += bytes(free_space)

    itsp = bytearray(0x54)
    itsp[0:4] = b"ITSP"
    struct.pack_into("<III", itsp, 4, 1, 0x54, 0)
    struct.pack_into("<I", itsp, 0x10, 0x1000)   # block_len
    struct.pack_into("<i", itsp, 0x1C, -1)       # index_root: no PMGI tree
    struct.pack_into("<i", itsp, 0x20, 0)        # index_head: chunk 0
    struct.pack_into("<I", itsp, 0x28, 1)        # num_blocks
    struct.pack_into("<I", itsp, 0x30, 0x409)    # lang_id

    itsf = bytearray(0x60)
    itsf[0:4] = b"ITSF"
    struct.pack_into("<IIIII", itsf, 4, 3, 0x60, 1, 1704153600, 0x409)
    itsf[0x18:0x28] = CHM_DIR_GUID
    itsf[0x28:0x38] = CHM_STREAM_GUID
    dir_offset = 0x60
    dir_len = 0x54 + 0x1000
    struct.pack_into("<QQQ", itsf, 0x38, 0, 0, dir_offset)
    struct.pack_into("<QQ", itsf, 0x50, dir_len, dir_offset + dir_len)

    return bytes(itsf) + bytes(itsp) + bytes(chunk) + bytes(data)


def make_chm(path, reset_frames=2, with_transform=True):
    """Write the CHM corpus: one compressed+stored mix, or a stored-only help file."""
    if with_transform:
        entries = [
            ("/index.htm", chm_payload(3000, b"<html><body>chm index</body></html>\n"), True),
            ("/data.bin", chm_payload(70000, b"AuroraZip CHM content stream line.\n"), True),
            ("/tail.txt", chm_payload(200, b"tail\n"), True),
            ("/empty.bin", b"", True),
            ("/stored.txt", chm_payload(500, b"stored section line\n"), False),
        ]
    else:
        entries = [
            ("/only.txt", chm_payload(777, b"stored only line\n"), False),
            ("/empty.bin", b"", False),
        ]
    with open(path, "wb") as handle:
        handle.write(build_chm(entries, reset_frames))


def make_chm_verbatim(path, reset_frames=2):
    """A help file whose compressed stream is a Huffman-coded verbatim block.

    The plaintext is stored a second time in the data section, so the test compares the
    decoded stream against the archive's own copy instead of hard-coding bytes.
    """
    stream, plain = lzx_verbatim_match_stream()
    entries = [
        ("/text.bin", plain, True),
        ("/expected.bin", plain, False),
    ]
    with open(path, "wb") as handle:
        handle.write(build_chm(entries, reset_frames, stream_builder=lambda payload: (stream, [0])))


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


ISO_BLOCK = 2048
ISO_DATE = bytes([124, 1, 2, 3, 4, 5, 0])  # 2024-01-02 03:04:05 UTC (year since 1900)


def iso_both32(value: int) -> bytes:
    return struct.pack("<I", value) + struct.pack(">I", value)


def iso_both16(value: int) -> bytes:
    return struct.pack("<H", value) + struct.pack(">H", value)


def rr_entry(signature: bytes, payload: bytes) -> bytes:
    return signature + bytes([4 + len(payload)]) + b"\x01" + payload


def rr_sp() -> bytes:
    return rr_entry(b"SP", b"\xbe\xef\x00")


def rr_rr() -> bytes:
    return b"RR" + bytes([5]) + b"\x01"


def rr_both32(value: int) -> bytes:
    return struct.pack("<I", value) + struct.pack(">I", value)


def rr_px(mode: int, ino: int) -> bytes:
    return rr_entry(b"PX", rr_both32(mode) + rr_both32(1) + rr_both32(0) + rr_both32(0) + rr_both32(ino))


def rr_nm(name: str) -> bytes:
    return rr_entry(b"NM", b"\x00" + name.encode("ascii"))


def rr_sl(target: str) -> bytes:
    # SL: one flag byte, then components of (flags, length, text).
    component = b"\x00" + bytes([len(target)]) + target.encode("ascii")
    return rr_entry(b"SL", b"\x00" + component)


def iso_record(name: bytes, extent: int, size: int, flags: int, su: bytes = b"") -> bytes:
    """One 33+N directory record; `su` is the Rock Ridge system use area."""
    out = bytearray(33)
    out[0] = 0  # length, patched at the end
    out[1] = 0  # extended attribute length
    out[2:10] = iso_both32(extent)
    out[10:18] = iso_both32(size)
    out[18:25] = ISO_DATE
    out[25] = flags
    out[26] = 0
    out[27] = 0
    out[28:32] = iso_both16(1)
    out[32] = len(name)
    out += name
    # The system-use area starts at an even offset: 33 is odd, so an even name length
    # needs one pad byte (ISO 9660 9.1 and SUSP both read it this way).
    if len(name) % 2 == 0:
        out += b"\x00"
    out += su
    if len(out) % 2:
        out += b"\x00"
    out[0] = len(out)
    return bytes(out)


def iso_root_field(extent: int, size: int) -> bytes:
    """The 34-byte root record the volume descriptor carries (no padding byte)."""
    out = bytearray(34)
    out[0] = 34
    out[2:10] = iso_both32(extent)
    out[10:18] = iso_both32(size)
    out[18:25] = ISO_DATE
    out[25] = 0x02
    out[28:32] = iso_both16(1)
    out[32] = 1
    out[33] = 0
    return bytes(out)


def iso_path_table(root_extent: int, big_endian: bool) -> bytes:
    """One-entry path table for the root directory (L or M flavour)."""
    order = ">" if big_endian else "<"
    entry = bytes([1, 0]) + struct.pack(order + "I", root_extent) + struct.pack(order + "H", 1) + b"\x00"
    return entry + b"\x00" * ((-len(entry)) % 2)


def iso_descriptor(kind: int, volume_blocks: int, root_field: bytes, joliet_level: int = 0,
                   path_table_size: int = 0, path_l: int = 0, path_m: int = 0) -> bytes:
    out = bytearray(2048)
    out[0] = kind
    out[1:6] = b"CD001"
    out[6] = 1
    out[7] = 0  # unused, must be zero
    out[8:40] = b" " * 32
    out[40:72] = b"AURORAZIP".ljust(32)
    out[80:88] = iso_both32(volume_blocks)
    if joliet_level:
        out[88:91] = {1: b"%/@", 2: b"%/C", 3: b"%/E"}[joliet_level]
    out[120:124] = iso_both16(1)
    out[124:128] = iso_both16(1)
    out[128:132] = iso_both16(ISO_BLOCK)
    out[132:140] = iso_both32(path_table_size)
    out[140:144] = struct.pack("<I", path_l)
    out[148:152] = struct.pack(">I", path_m)
    out[156:190] = root_field
    out[881] = 1                              # file structure version
    return bytes(out)


def iso_terminator() -> bytes:
    out = bytearray(2048)
    out[0] = 255
    out[1:6] = b"CD001"
    out[6] = 1
    return bytes(out)


def build_iso(entries, joliet: bool, rock_ridge: bool) -> bytes:
    """Assemble an ISO 9660 image with optional Joliet and Rock Ridge.

    entries: {path: {"kind": "file"|"dir"|"symlink", "data": bytes or [bytes},
                       "rr": name override, "is": ISO name override}}
    A ``data`` list marks a multi-extent file (one record per chunk).
    """
    dirs = {""}
    for path in entries:
        parts = path.split("/")
        for depth in range(1, len(parts)):
            dirs.add("/".join(parts[:depth]))
    dirs.discard("")

    def component(path: str) -> str:
        return path.split("/")[-1]

    def iso_name(path: str) -> str:
        node = entries.get(path, {})
        if "is" in node:
            return node["is"]
        name = component(path).upper()
        return name if node.get("kind") == "dir" else name + ";1"

    def joliet_name(path: str) -> str:
        return component(path)

    def rr_name(path: str) -> str:
        return entries.get(path, {}).get("rr", joliet_name(path))

    def record_su(path: str, ino: int) -> bytes:
        if not rock_ridge:
            return b""
        node = entries[path]
        out = rr_nm(rr_name(path))
        if node["kind"] == "dir":
            out += rr_px(0o040755, ino)
        elif node["kind"] == "symlink":
            out += rr_px(0o120777, ino)
            out += rr_sl(node["target"])
        else:
            out += rr_px(0o100644, ino)
        return out

    def inode_of(path: str) -> int:
        return 1000 + sum(rr_name(path).encode("utf-8"))

    # Children per directory, in ISO byte order.
    children = {}
    for path in sorted(set(entries) | dirs):
        parent = path.rsplit("/", 1)[0] if "/" in path else ""
        children.setdefault(parent, []).append(path)
    for parent in children:
        children[parent].sort(key=lambda p: (iso_name(p) if not joliet else rr_name(p)).encode("utf-16-be" if joliet else "ascii"))

    def dir_name(path: str) -> bytes:
        if not path:
            return b"\x00"
        return rr_name(path).encode("utf-16-be") if joliet else iso_name(path).encode("ascii")

    # Directory sizes depend only on the names, so they are known before extents are.
    def dir_bytes(path: str, extents, sizes) -> bytes:
        parent = path.rsplit("/", 1)[0] if "/" in path else ""
        root_su = (rr_sp() + rr_rr()) if (rock_ridge and path == "") else b""
        records = [
            iso_record(b"\x00", extents[path], sizes[path], 0x02, root_su),
            iso_record(b"\x01", extents[parent] if parent or path == "" else 0, sizes[parent] if parent or path == "" else 0, 0x02),
        ]
        for child in children.get(path, []):
            node = entries[child]
            chunks = node.get("data") if node["kind"] == "file" else None
            if node["kind"] == "file" and isinstance(chunks, list):
                for index, chunk in enumerate(chunks):
                    flags = 0x80 if index + 1 < len(chunks) else 0
                    records.append(iso_record(dir_name(child), extents[child][index], len(chunk), flags,
                                              record_su(child, inode_of(child) + index)))
            else:
                flags = 0x02 if node["kind"] == "dir" else 0
                size = sizes[child] if node["kind"] == "dir" else (
                    0 if node["kind"] == "symlink" else len(node.get("data", b"")))
                records.append(iso_record(dir_name(child), extents[child], size, flags, record_su(child, inode_of(child))))
        data = b"".join(records)
        return data + b"\x00" * ((-len(data)) % ISO_BLOCK)

    descriptor_count = 3 if joliet else 2
    path_l = 16 + descriptor_count
    path_m = path_l + 1
    cursor = path_m + 1
    extents = {}
    sizes = {}
    for path in [""] + sorted(dirs):
        extents[path] = cursor
        sizes[path] = ISO_BLOCK
        cursor += 1
    for path in sorted(entries):
        node = entries[path]
        if node["kind"] == "dir":
            continue
        chunks = node.get("data") if node["kind"] == "file" else b""
        if node["kind"] == "symlink":
            extents[path] = 0
            continue
        if isinstance(chunks, list):
            positions = []
            for chunk in chunks:
                positions.append(cursor)
                cursor += (len(chunk) + ISO_BLOCK - 1) // ISO_BLOCK
            extents[path] = positions
        else:
            extents[path] = cursor
            cursor += (len(chunks) + ISO_BLOCK - 1) // ISO_BLOCK

    # Real images are rarely filled to the last block; two spare blocks also keep strict
    # readers (libarchive) from treating a perfectly packed volume as truncated.
    cursor += 2
    image = bytearray(cursor * ISO_BLOCK)
    image[16 * ISO_BLOCK:(17 * ISO_BLOCK)] = iso_descriptor(1, cursor, iso_root_field(extents[""], sizes[""]),
                                                             path_table_size=10, path_l=path_l, path_m=path_m)
    if joliet:
        image[17 * ISO_BLOCK:(18 * ISO_BLOCK)] = iso_descriptor(2, cursor, iso_root_field(extents[""], sizes[""]), 3,
                                                                 path_table_size=10, path_l=path_l, path_m=path_m)
        image[18 * ISO_BLOCK:(19 * ISO_BLOCK)] = iso_terminator()
    else:
        image[17 * ISO_BLOCK:(18 * ISO_BLOCK)] = iso_terminator()
    image[path_l * ISO_BLOCK:path_l * ISO_BLOCK + 10] = iso_path_table(extents[""], False)
    image[path_m * ISO_BLOCK:path_m * ISO_BLOCK + 10] = iso_path_table(extents[""], True)

    for path in [""] + sorted(dirs):
        data = dir_bytes(path, extents, sizes)
        image[extents[path] * ISO_BLOCK:extents[path] * ISO_BLOCK + len(data)] = data
    for path in sorted(entries):
        node = entries[path]
        if node["kind"] != "file":
            continue
        chunks = node["data"] if isinstance(node["data"], list) else [node["data"]]
        places = extents[path] if isinstance(node["data"], list) else [extents[path]]
        for chunk, place in zip(chunks, places):
            image[place * ISO_BLOCK:place * ISO_BLOCK + len(chunk)] = chunk
    return bytes(image)


def make_iso_joliet(path):
    """PVD + Joliet: the reader must report the Joliet names, not the uppercase aliases."""
    entries = {
        "alpha.txt": {"kind": "file", "data": ALPHA},
        "gamma.txt": {"kind": "file", "data": GAMMA},
        "sub": {"kind": "dir"},
        "sub/beta.bin": {"kind": "file", "data": BETA},
    }
    with open(path, "wb") as handle:
        handle.write(build_iso(entries, joliet=True, rock_ridge=False))


def make_iso_pvd(path):
    """ISO 9660 only: names stay uppercase and the `;1` version suffix is stripped."""
    entries = {
        "alpha.txt": {"kind": "file", "data": ALPHA},
        "sub": {"kind": "dir"},
        "sub/beta.bin": {"kind": "file", "data": BETA},
    }
    with open(path, "wb") as handle:
        handle.write(build_iso(entries, joliet=False, rock_ridge=False))


def make_iso_multiextent(path):
    """One file split over two directory records (multi-extent, flag 0x80)."""
    first = (b"multi-extent first chunk. " * 128)[:ISO_BLOCK]
    second = b"second chunk tail"
    entries = {"big.bin": {"kind": "file", "data": [first, second]}}
    with open(path, "wb") as handle:
        handle.write(build_iso(entries, joliet=False, rock_ridge=False))


def make_iso_rockridge(path):
    """Rock Ridge: POSIX names, a directory and a symlink written as NM/PX/SL."""
    entries = {
        "readme.txt": {"kind": "file", "data": b"rock ridge payload\n", "rr": "readme.txt", "is": "README.TXT;1"},
        "link.txt": {"kind": "symlink", "target": "readme.txt", "rr": "link.txt", "is": "LINK.TXT;1"},
        "sub": {"kind": "dir", "rr": "sub", "is": "SUB"},
        "sub/deep.txt": {"kind": "file", "data": b"deep\n", "rr": "deep.txt", "is": "DEEP.TXT;1"},
    }
    with open(path, "wb") as handle:
        handle.write(build_iso(entries, joliet=False, rock_ridge=True))


def cpio_odc(entries):
    """entries: [(name, payload, mode)] in the old ASCII-octal cpio grammar."""
    out = bytearray()
    ino = 1
    for name, payload, mode in entries:
        raw_name = name.encode("utf-8") + b"\x00"
        header = b"070707"
        header += f"{0:06o}".encode()
        header += f"{ino:06o}".encode()
        header += f"{mode:06o}".encode()
        header += f"{0:06o}".encode()
        header += f"{0:06o}".encode()
        header += f"{1:06o}".encode()
        header += f"{0:06o}".encode()
        header += f"{1700000000:011o}".encode()
        header += f"{len(raw_name):06o}".encode()
        header += f"{len(payload):011o}".encode()
        out += header
        out += raw_name
        out += b"\x00" * ((-len(out)) % 2)
        out += payload
        out += b"\x00" * ((-len(out)) % 2)
        ino += 1
    trailer = b"TRAILER!!!\x00"
    header = b"070707" + f"{0:06o}{0:06o}{0:06o}{0:06o}{0:06o}{1:06o}{0:06o}{0:011o}{len(trailer):06o}{0:011o}".encode()
    out += header + trailer
    out += b"\x00" * ((-len(out)) % 2)
    return bytes(out)


def make_cpio_newc(path):
    entries = [
        (".", b"", 0o040755),
        ("./alpha.txt", ALPHA, 0o100644),
        ("./sub", b"", 0o040755),
        ("./sub/beta.bin", BETA, 0o100644),
        ("./link.txt", b"alpha.txt", 0o120777),
    ]
    with open(path, "wb") as handle:
        handle.write(cpio_newc(entries))


def make_cpio_odc(path):
    entries = [
        (".", b"", 0o040755),
        ("./odc.txt", b"old ascii cpio\n", 0o100644),
    ]
    with open(path, "wb") as handle:
        handle.write(cpio_odc(entries))


def make_ar_with_symbol_table(path):
    """A static-library style archive: GNU symbol table plus two long-named members."""
    names = b"first-object-file-name.o/\n" + b"second-object-file-name.o/\n"
    out = bytearray(b"!<arch>\n")
    out += ar_member("//", names)
    out += ar_member("/", b"\x00\x00\x00\x00")
    out += ar_member("/0", b"first object payload")
    out += ar_member("/26", b"second object payload")
    with open(path, "wb") as handle:
        handle.write(bytes(out))


# ---------------------------------------------------------------------------
# msi -- Compound File Binary (OLE2): storages become directories, streams become
# files, and stream bytes are stored uncompressed (which is why the reader has no
# codec dependency). The builder lays out v3 (512-byte sectors) and v4 (4096).
# ---------------------------------------------------------------------------

class CfbBuilder:
    SECTOR_SHIFTS = {3: 9, 4: 12}  # major version -> sector shift
    MINI_SHIFT = 6
    CUTOFF = 4096
    END_OF_CHAIN = 0xFFFFFFFE
    FREE_SECT = 0xFFFFFFFF
    FAT_SECT = 0xFFFFFFFD

    def __init__(self, major=3):
        self.major = major
        self.sector = 1 << self.SECTOR_SHIFTS[major]
        self.mini = 1 << self.MINI_SHIFT
        self.nodes = {0: {"name": "Root Entry", "type": 5, "children": [],
                          "start": self.END_OF_CHAIN, "size": 0, "mtime": 0, "data": None}}
        self.next_id = 1         # 0 is reserved for the root
        self.storages = {}       # path (list of names) -> id

    def _ensure_storage(self, parts):
        if not parts:
            return 0
        key = "/".join(parts)
        if key in self.storages:
            return self.storages[key]
        parent = self._ensure_storage(parts[:-1])
        node = {"name": parts[-1], "type": 1, "children": [], "start": self.END_OF_CHAIN,
                "size": 0, "mtime": 0, "data": None}
        sid = self.next_id
        self.next_id += 1
        self.nodes[sid] = node
        self.storages[key] = sid
        self.nodes[parent]["children"].append(sid)
        return sid

    def add_stream(self, path, data, mtime=0):
        parts = path.split("/")
        parent = self._ensure_storage(parts[:-1])
        node = {"name": parts[-1], "type": 2, "children": [], "start": self.END_OF_CHAIN,
                "size": len(data), "mtime": mtime, "data": data}
        sid = self.next_id
        self.next_id += 1
        self.nodes[sid] = node
        self.nodes[parent]["children"].append(sid)
        return sid

    def _alloc_chain(self, data):
        """Append a whole-sector chain carrying `data` (zero padded); return start id."""
        padded = data + b"\x00" * ((-len(data)) % self.sector)
        count = max(1, len(padded) // self.sector)
        start = self.highest + 1
        self.highest += count
        ids = [start + i for i in range(count)]
        for i, sid in enumerate(ids):
            self.fat[sid] = ids[i + 1] if i + 1 < count else self.END_OF_CHAIN
            self.sector_bytes[sid] = padded[i * self.sector:(i + 1) * self.sector]
        return start

    def _alloc_sectors(self, count):
        """Reserve `count` consecutive sectors whose content is supplied later."""
        start = self.highest + 1
        self.highest += count
        ids = [start + i for i in range(count)]
        for i, sid in enumerate(ids):
            self.fat[sid] = ids[i + 1] if i + 1 < count else self.END_OF_CHAIN
            self.sector_bytes.setdefault(sid, b"\x00" * self.sector)
        return ids

    def _mini_chain(self, data):
        """Split `data` into 64-byte mini sectors and append its mini-FAT chain."""
        if not data:
            return self.END_OF_CHAIN
        padded = data + b"\x00" * ((-len(data)) % self.mini)
        start = len(self.minifat)
        count = len(padded) // self.mini
        for i in range(count):
            self.minifat.append(start + i + 1 if i + 1 < count else self.END_OF_CHAIN)
        self.mini_stream += padded
        return start

    def build(self, root_mtime=0):
        self.fat = {}           # sector id -> next id
        self.sector_bytes = {}  # sector id -> content (<= sector bytes)
        self.highest = -1       # last allocated sector id
        self.minifat = []
        self.mini_stream = b""

        # Layout order: directory, mini FAT, mini stream, then large streams. The
        # mini stream content must exist before _alloc_chain of it is written, so
        # collect small streams first.
        small = {sid: n for sid, n in self.nodes.items() if n["type"] == 2 and n["size"] < self.CUTOFF}
        large = {sid: n for sid, n in self.nodes.items() if n["type"] == 2 and n["size"] >= self.CUTOFF}
        for sid, node in small.items():
            node["start"] = self._mini_chain(node["data"] or b"")
        mini_stream_bytes = self.mini_stream

        entry_count = len(self.nodes) + 1
        dir_sectors = self._alloc_sectors((entry_count * 128 + self.sector - 1) // self.sector)
        minifat_count = (len(self.minifat) * 4 + self.sector - 1) // self.sector
        minifat_ids = self._alloc_sectors(minifat_count) if minifat_count else []
        self.root_start = self._alloc_chain(mini_stream_bytes) if mini_stream_bytes else self.END_OF_CHAIN
        for sid, node in large.items():
            node["start"] = self._alloc_chain(node["data"])

        # FAT sectors themselves live in the FAT: iterate until the count converges.
        fat_count = 0
        while True:
            need = (self.highest + 1 + 127) // 128  # 4-byte entries per sector
            if need <= fat_count:
                break
            for _ in range(need - fat_count):
                sid = self.highest + 1
                self.highest += 1
                self.fat[sid] = self.FAT_SECT
                self.sector_bytes[sid] = None  # filled below
            fat_count = need
        fat_ids = list(range(self.highest - fat_count + 1, self.highest + 1))

        # Root node carries the mini stream facts; its children were collected
        # during add_stream and must not be rebuilt here.
        self.nodes[0]["start"] = self.root_start
        self.nodes[0]["size"] = len(mini_stream_bytes)
        self.nodes[0]["mtime"] = root_mtime
        # Sibling chains: each storage's children become a right-linked list.
        for sid, node in self.nodes.items():
            kids = node.get("children", [])
            for i, kid in enumerate(kids):
                self.nodes[kid]["left"] = self.FREE_SECT
                self.nodes[kid]["right"] = kids[i + 1] if i + 1 < len(kids) else self.FREE_SECT
        for sid, node in self.nodes.items():
            node["child"] = node["children"][0] if node.get("children") else self.FREE_SECT

        # Serialize directory sectors.
        dir_bytes = bytearray()
        for sid in [0] + list(range(1, self.next_id)):
            node = self.nodes[sid]
            name = node["name"].encode("utf-16-le") + b"\x00\x00"
            dir_bytes += name.ljust(64, b"\x00")
            dir_bytes += struct.pack("<H", len(name))
            dir_bytes += struct.pack("<BB", node["type"], 1)
            dir_bytes += struct.pack("<III", node.get("left", self.FREE_SECT),
                                     node.get("right", self.FREE_SECT), node["child"])
            dir_bytes += b"\x00" * 16          # CLSID
            dir_bytes += struct.pack("<I", 0)  # state
            dir_bytes += struct.pack("<Q", 0)  # creation time
            dir_bytes += struct.pack("<Q", node["mtime"])
            dir_bytes += struct.pack("<I", node["start"])
            dir_bytes += struct.pack("<Q", node["size"])
        for i, sid in enumerate(dir_sectors):
            self.sector_bytes[sid] = dir_bytes[i * self.sector:(i + 1) * self.sector].ljust(self.sector, b"\x00")
        # Unused directory entry slots stay zero (type 0): the tree walk never reaches them.

        for i, sid in enumerate(minifat_ids):
            chunk = b"".join(struct.pack("<I", v)
                             for v in self.minifat[i * (self.sector // 4):(i + 1) * (self.sector // 4)])
            self.sector_bytes[sid] = chunk.ljust(self.sector, b"\x00")

        # Serialize FAT sectors (their own ids point at FAT_SECT).
        fat_bytes = bytearray()
        for sid in range(0, self.highest + 1):
            fat_bytes += struct.pack("<I", self.fat.get(sid, self.FREE_SECT))
        fat_bytes += b"\x00" * ((-len(fat_bytes)) % 4)
        for i, sid in enumerate(fat_ids):
            self.sector_bytes[sid] = fat_bytes[i * self.sector:(i + 1) * self.sector].ljust(self.sector, b"\x00")

        # Assemble the file: header + sectors 0..highest.
        image = bytearray(b"\x00" * ((self.highest + 2) * self.sector))
        image[0:8] = b"\xD0\xCF\x11\xE0\xA1\xB1\x1A\xE1"
        image[8:24] = b"\x00" * 16
        image[24:26] = struct.pack("<H", 0x003E)
        image[26:28] = struct.pack("<H", self.major)
        image[28:30] = struct.pack("<H", 0xFFFE)
        image[30:32] = struct.pack("<H", self.SECTOR_SHIFTS[self.major])
        image[32:34] = struct.pack("<H", self.MINI_SHIFT)
        image[40:44] = struct.pack("<I", 0 if self.major == 3 else len(dir_sectors))
        image[44:48] = struct.pack("<I", fat_count)
        image[48:52] = struct.pack("<I", dir_sectors[0])
        image[56:60] = struct.pack("<I", self.CUTOFF)
        image[60:64] = struct.pack("<I", minifat_ids[0] if minifat_ids else self.END_OF_CHAIN)
        image[64:68] = struct.pack("<I", len(minifat_ids))
        image[68:72] = struct.pack("<I", self.END_OF_CHAIN)  # first DIFAT sector
        image[72:76] = struct.pack("<I", 0)                  # DIFAT sector count
        for i in range(109):
            sect = fat_ids[i] if i < len(fat_ids) else self.FREE_SECT
            image[76 + i * 4:80 + i * 4] = struct.pack("<I", sect)
        for sid in range(0, self.highest + 1):
            off = (sid + 1) * self.sector
            image[off:off + self.sector] = self.sector_bytes.get(sid) or b"\x00" * self.sector
        return bytes(image)


def make_msi_v3(path):
    """v3 layout: nested storage, a large stream (normal chain), small streams
    (mini-FAT chain), an empty stream, and one FILETIME timestamp."""
    big = bytes(range(256)) * 24  # 6144 bytes >= cutoff: ordinary sector chain
    builder = CfbBuilder(major=3)
    builder.add_stream("SummaryInformation", b"\x05\x01\x02\x03")
    builder.add_stream("Property/storage table", b"storage payload")
    builder.add_stream("big.bin", big)
    builder.add_stream("small.txt", b"mini-stream payload\n")
    builder.add_stream("empty.bin", b"")
    # Give one stream a real FILETIME (2024-01-02T00:00:00Z in 100 ns ticks).
    filetime = (1704153600 + 11644473600) * 10_000_000
    for node in builder.nodes.values():
        if node.get("name") == "small.txt":
            node["mtime"] = filetime
    with open(path, "wb") as handle:
        handle.write(builder.build())


def make_msi_v4(path):
    """v4 layout (4096-byte sectors) with a single small stream in the mini stream."""
    builder = CfbBuilder(major=4)
    builder.add_stream("only.txt", b"v4 mini payload\n")
    with open(path, "wb") as handle:
        handle.write(builder.build())


def wim_pack_bits(bits: list[int]) -> bytes:
    """Pack bits the way the decoder reads them.

    wimlib pulls 16-bit little-endian coding units into a left-justified buffer and peeks
    from the top, so the first bit of a unit is the most significant bit of its *second*
    byte; bits 0..7 land in byte 1 and bits 8..15 in byte 0.
    """
    while len(bits) % 16:
        bits.append(0)
    body = bytearray()
    for i in range(0, len(bits), 16):
        unit = bits[i:i + 16]
        high = 0
        for bit in unit[0:8]:
            high = (high << 1) | bit
        low = 0
        for bit in unit[8:16]:
            low = (low << 1) | bit
        body += bytes([low, high])
    return bytes(body)


def wim_xpress_stream(data: bytes) -> bytes:
    """One XPRESS (LZ77 + Huffman) chunk that stores `data` as literals only.

    Every one of the 512 symbols gets a 9-bit code (512 * 2**-9 fills the code space),
    so the Huffman code degenerates to "9 bits = symbol value" and the chunk is just the
    literals. That exercises the decoder's table walk and coding units; matches are
    covered by `wim_xpress_run` and by the real Windows WIM.
    """
    code_lengths = bytes([0x99] * 256)  # 512 nibbles of 9
    bits = []

    def put(value: int, width: int) -> None:
        for shift in range(width - 1, -1, -1):
            bits.append((value >> shift) & 1)

    for byte in data:
        put(byte, 9)
    return code_lengths + wim_pack_bits(bits)


def wim_xpress_run(chunk: bytes) -> bytes:
    """One XPRESS chunk of repeated 'A' bytes, encoded as literals plus matches.

    The code table holds two symbols of one bit each: 'A' (code 0) and symbol 256
    (code 1), which means "copy 3 bytes from distance 1". The chunk therefore compresses
    at roughly 1/24 of its plaintext and drives the decoder's match path, including the
    overlapping copy and a second chunk after the first.
    """
    size = len(chunk)
    code_lengths = bytearray(256)
    code_lengths[65 // 2] |= 0x10  # 'A', odd symbol -> high nibble
    code_lengths[256 // 2] |= 0x01  # symbol 256, even -> low nibble
    bits = []

    def put(bit_value: int) -> None:
        bits.append(bit_value)

    produced = 0
    if size > 0:
        put(0)  # literal 'A'
        produced = 1
    while produced < size:
        if size - produced >= 3:
            put(1)  # match: length 3, offset 1
            produced += 3
        else:
            put(0)  # a short tail is another literal, one bit each
            produced += 1
    return bytes(code_lengths) + wim_pack_bits(bits)


def wim_resource(payload: bytes, compress: bool, chunk_size: int = 32768,
                 stream_builder=None) -> tuple[bytes, dict]:
    """Encode one WIM resource; returns its bytes and the resource header facts."""
    if not compress:
        return payload, {"size": len(payload), "flags": 0, "usize": len(payload)}
    chunks = [payload[i:i + chunk_size] for i in range(0, len(payload), chunk_size)] or [b""]
    stored = []
    for chunk in chunks:
        stream = stream_builder(chunk) if stream_builder else wim_xpress_stream(chunk)
        stored.append(stream if len(stream) < len(chunk) else chunk)
    entry_bytes = 8 if len(payload) >= (1 << 32) else 4
    offsets = [0]
    for stream in stored[:-1]:
        offsets.append(offsets[-1] + len(stream))
    # The table stores the offsets of chunks 1..n-1 only; chunk 0 starts right after it.
    table = b"".join(struct.pack("<Q" if entry_bytes == 8 else "<I", value)
                     for value in offsets[1:])
    body = table + b"".join(stored)
    return body, {"size": len(body), "flags": 0x04, "usize": len(payload)}


def wim_reshdr(size: int, flags: int, offset: int, usize: int) -> bytes:
    return size.to_bytes(7, "little") + bytes([flags]) + struct.pack("<QQ", offset, usize)


def wim_metadata(entries) -> bytes:
    """Build one image's metadata resource: security data then the dentry tree.

    `entries` is a list of dicts: {"path": "dir/file", "data": bytes or None,
    "dir": bool, "mtime": FILETIME, "sha1": digest for files}.
    """
    security = struct.pack("<II", 8, 0)  # 8-byte header, no descriptors
    nodes = {}
    for entry in entries:
        parts = [part for part in entry["path"].split("/") if part]
        parent = "/".join(parts[:-1])
        nodes.setdefault(parent, []).append((parts[-1], entry))
    for key in nodes:
        nodes[key].sort(key=lambda item: item[0].lower())

    def dentry_bytes(name: str, entry: dict, subdir_offset: int) -> bytes:
        encoded = name.encode("utf-16le")
        length = 102 + (len(encoded) + 2 if encoded else 0)
        length = (length + 7) & ~7
        body = bytearray()
        body += struct.pack("<Q", length)
        body += struct.pack("<I", 0x10 if entry.get("dir") else 0x20)   # attributes
        body += struct.pack("<I", 0)                                   # security id
        body += struct.pack("<Q", subdir_offset)
        body += struct.pack("<QQ", 0, 0)                               # unused
        body += struct.pack("<QQQ", entry.get("mtime", 0), entry.get("mtime", 0), entry.get("mtime", 0))
        body += entry.get("sha1", b"\x00" * 20)
        body += struct.pack("<I", 0)                                   # unknown padding field
        body += struct.pack("<Q", entry.get("hardlink", 0))
        body += struct.pack("<H", entry.get("streams", 0))
        body += struct.pack("<H", 0)                                   # short name length
        body += struct.pack("<H", len(encoded))
        if encoded:
            body += encoded + b"\x00\x00"
        body += b"\x00" * (length - len(body))
        return bytes(body)

    # subdir_offset is an absolute offset into the metadata resource, so the dentry area is
    # laid out after the security data and every offset counts from there.
    layout = bytearray(security)

    def emit(directory: str) -> int:
        """Append `directory`'s child block, then its subdirectories' blocks.

        A directory's children must be contiguous and terminated by an 8-byte zero record;
        subdirectory blocks live after that terminator and are addressed by subdir_offset.
        """
        offset = len(layout)
        pending = []
        for name, entry in nodes.get(directory, []):
            if entry.get("dir"):
                start = len(layout)
                layout.extend(dentry_bytes(name, entry, 0))
                pending.append((start, name, entry))
            else:
                layout.extend(dentry_bytes(name, entry, 0))
        layout.extend(b"\x00" * 8)
        for start, name, entry in pending:
            child = f"{directory}/{name}" if directory else name
            subdir = emit(child)
            patched = dentry_bytes(name, entry, subdir)
            layout[start:start + len(patched)] = patched
        return offset

    root_start = len(layout)
    root = dentry_bytes("", {"dir": True, "mtime": 0}, 0)
    layout.extend(root)
    root_subdir = emit("")
    layout[root_start:root_start + len(root)] = dentry_bytes("", {"dir": True, "mtime": 0}, root_subdir)
    return bytes(layout)


def build_wim(images, compress=True, chunk_size=32768, image_names=None, stream_builder=None) -> bytes:
    """Assemble a standalone WIM.

    `images` is a list of entry lists (see wim_metadata). Every distinct payload becomes
    one blob; the blob table and the metadata resources are laid out after the header.
    """
    import hashlib

    blobs = []          # (payload, digest, is_metadata)
    blob_index = {}

    def blob_for(payload: bytes) -> int:
        digest = hashlib.sha1(payload).digest()
        if digest not in blob_index:
            blob_index[digest] = len(blobs)
            blobs.append((payload, digest, False))
        return blob_index[digest]

    metadata_payloads = []
    for image in images:
        for entry in image:
            if entry.get("dir") or not entry.get("data"):
                entry.setdefault("sha1", b"\x00" * 20)
                continue
            entry["sha1"] = blobs[blob_for(entry["data"])][1]
        metadata_payloads.append(wim_metadata(image))

    meta_indices = []
    for payload in metadata_payloads:
        digest = hashlib.sha1(payload).digest()
        if digest not in blob_index:
            blob_index[digest] = len(blobs)
            blobs.append((payload, digest, True))
        meta_indices.append(blob_index[digest])

    names = image_names or [f"Image {i + 1}" for i in range(len(images))]
    rows = "".join(f'<IMAGE INDEX="{i + 1}"><NAME>{name}</NAME></IMAGE>' for i, name in enumerate(names))
    xml = ('<?xml version="1.0" encoding="UTF-8"?><WIM><VERSION>1.0</VERSION>'
           f"{rows}</WIM>").encode("utf-16le")

    header_size = 208
    xml_body, xml_hdr = wim_resource(xml, compress, chunk_size)
    blob_bodies = []
    for payload, _digest, is_meta in blobs:
        body, hdr = wim_resource(payload, compress, chunk_size,
                                 stream_builder=None if is_meta else stream_builder)
        if is_meta:
            hdr["flags"] |= 0x02
        blob_bodies.append((body, hdr))

    table_size = 50 * (len(blobs) + 1)
    table_offset = header_size
    xml_offset = table_offset + table_size
    offset = xml_offset + len(xml_body)
    body_offsets = []
    for body, _hdr in blob_bodies:
        body_offsets.append(offset)
        offset += len(body)

    table = bytearray()
    for (body, hdr), at, (_payload, digest, _is_meta) in zip(blob_bodies, body_offsets, blobs):
        table += wim_reshdr(hdr["size"], hdr["flags"], at, hdr["usize"])
        table += struct.pack("<HI", 1, 1)
        table += digest
    table += wim_reshdr(table_size, 0x02, table_offset, table_size)
    table += struct.pack("<HI", 1, 1)
    table += b"\x00" * 20   # the table does not hash itself
    assert len(table) == table_size, (len(table), table_size)

    header = bytearray(header_size)
    header[0:8] = b"MSWIM\x00\x00\x00"
    struct.pack_into("<I", header, 8, header_size)
    struct.pack_into("<I", header, 0x0C, 0x010D00)
    struct.pack_into("<I", header, 0x10, 0x00000002 | 0x00020000 if compress else 0)
    struct.pack_into("<I", header, 0x14, chunk_size if compress else 0)
    struct.pack_into("<HHI", header, 0x28, 1, 1, len(images))
    header[0x30:0x48] = wim_reshdr(table_size, 0x02, table_offset, table_size)
    header[0x48:0x60] = wim_reshdr(xml_hdr["size"], xml_hdr["flags"] | 0x02, xml_offset, xml_hdr["usize"])
    boot_body, boot_hdr = blob_bodies[meta_indices[0]]
    header[0x60:0x78] = wim_reshdr(boot_hdr["size"], boot_hdr["flags"], body_offsets[meta_indices[0]],
                                   boot_hdr["usize"])
    struct.pack_into("<I", header, 0x78, 1)
    out = bytearray(header)
    out += table
    out += xml_body
    for body, _hdr in blob_bodies:
        out += body
    return bytes(out)


def make_wim_stored(path):
    """Uncompressed resources: the plain header/blob-table/dentry path."""
    entries = [
        {"path": "alpha.txt", "data": ALPHA, "mtime": 132537600000000000},
        {"path": "docs", "dir": True, "mtime": 132537600000000000},
        {"path": "docs/beta.bin", "data": BETA, "mtime": 132537600000000000},
        {"path": "docs/empty.txt", "data": b"", "mtime": 132537600000000000},
    ]
    with open(path, "wb") as handle:
        handle.write(build_wim([entries], compress=False))


def make_wim_xpress_two_images(path):
    """XPRESS blobs across three chunks, two images: exercises chunk tables and prefixes."""
    big = (b"AuroraZip WIM chunk line. " * 4000)[:100000]
    first = [
        {"path": "big.bin", "data": big, "mtime": 132537600000000000},
        {"path": "sub", "dir": True, "mtime": 132537600000000000},
        {"path": "sub/small.txt", "data": ALPHA, "mtime": 132537600000000000},
    ]
    second = [
        {"path": "other.txt", "data": ALPHA, "mtime": 132537600000000000},  # same blob as image 1
        {"path": "empty.txt", "data": GAMMA, "mtime": 132537600000000000},
        {"path": "big.bin", "data": big, "mtime": 132537600000000000},  # single-instanced across images
    ]
    with open(path, "wb") as handle:
        handle.write(build_wim([first, second], compress=True, image_names=["first", "second"]))


def make_wim_raw_chunk(path):
    """One resource whose XPRESS chunk is larger than its plaintext (stored untouched)."""
    payload = bytes(range(256)) * 40
    with open(path, "wb") as handle:
        handle.write(build_wim([[{"path": "raw.bin", "data": payload, "mtime": 0}]], compress=True))


def make_wim_run(path):
    """A genuinely compressed chunk: 40000 'A' bytes over two 32 KiB chunks."""
    payload = b"A" * 40000
    with open(path, "wb") as handle:
        handle.write(build_wim([[{"path": "run.bin", "data": payload, "mtime": 0}]],
                               compress=True, stream_builder=wim_xpress_run))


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

    # LZX needs a real encoder, so these two come from makecab; the plaintext is
    # generated here so utest_cab can recompute it instead of storing expected bytes.
    make_cab_lzx(os.path.join(out_dir, "cab_lzx_3files.cab"),
                 [("code.bin", lzx_payload(90000)), ("notes.txt", lzx_payload(20000)),
                  ("empty.bin", b"")],
                 window_bits=21)
    make_cab_lzx(os.path.join(out_dir, "cab_lzx_w15.cab"),
                 [("wrap.bin", lzx_payload(70000))],
                 window_bits=15)
    # One folder whose stream is a single uncompressed LZX block: the type-3 path,
    # which makecab never chooses for data this compressible.
    make_cab_lzx_raw(os.path.join(out_dir, "cab_lzx_raw.cab"),
                     [("raw.bin", lzx_payload(5000).replace(b"\xE8", b"\xE9"))])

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

    make_iso_joliet(os.path.join(out_dir, "iso_joliet_3files.iso"))
    make_iso_pvd(os.path.join(out_dir, "iso_pvd_2files.iso"))
    make_iso_multiextent(os.path.join(out_dir, "iso_multiextent.iso"))
    make_iso_rockridge(os.path.join(out_dir, "iso_rockridge.iso"))

    make_cpio_newc(os.path.join(out_dir, "cpio_newc_4files.cpio"))
    make_cpio_odc(os.path.join(out_dir, "cpio_odc_1file.cpio"))

    make_ar_with_symbol_table(os.path.join(out_dir, "ar_gnu_longnames.a"))

    make_msi_v3(os.path.join(out_dir, "msi_v3_streams.msi"))
    make_msi_v4(os.path.join(out_dir, "msi_v4_mini.msi"))

    make_chm(os.path.join(out_dir, "chm_lzx_3files.chm"), reset_frames=2)
    make_chm(os.path.join(out_dir, "chm_lzx_reset1.chm"), reset_frames=1)
    make_chm(os.path.join(out_dir, "chm_stored_only.chm"), with_transform=False)
    make_chm_verbatim(os.path.join(out_dir, "chm_lzx_verbatim.chm"))

    make_wim_stored(os.path.join(out_dir, "wim_stored_dirs.wim"))
    make_wim_xpress_two_images(os.path.join(out_dir, "wim_xpress_2images.wim"))
    make_wim_raw_chunk(os.path.join(out_dir, "wim_xpress_rawchunk.wim"))
    make_wim_run(os.path.join(out_dir, "wim_xpress_run.wim"))

    print(f"wide corpus written to {out_dir}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
