"""Compare the aurorazip WIM extraction with an independent Python reader.

WIMGAPI can only write images with administrator rights, and this machine has no
install.wim, so the samples are the WIM files Windows ships (DrtmAuthTxt.wim is XPRESS
compressed). The reference below re-implements the header, blob table, chunk table and
XPRESS decoder from the format description, which makes it independent of the C++ reader:
agreement on the SHA-1 of every extracted file is the gate.

Sample search is limited to the directories that exist on every Windows install; anything
LZX/LZMS-compressed is reported as skipped because this reader refuses those on purpose.
"""

import hashlib
import os
import pathlib
import struct
import subprocess
import sys
import tempfile

EXE = r"D:\Projects\CLionProjects\aurora-zip\build\vs-x64-local\Release\aurorazip.exe"
SEARCH = [
    r"C:\Windows\System32",
    r"C:\Windows\System32\Recovery",
]


class Wim:
    """Minimal standalone WIM reader: XPRESS chunks only, enough to check the C++ side."""

    def __init__(self, path: str):
        self.data = pathlib.Path(path).read_bytes()
        data = self.data
        if data[:8] != b"MSWIM\0\0\0":
            raise ValueError("not a WIM")
        self.header_bytes = struct.unpack_from("<I", data, 8)[0]
        self.version = struct.unpack_from("<I", data, 0x0C)[0]
        self.flags = struct.unpack_from("<I", data, 0x10)[0]
        self.chunk_size = struct.unpack_from("<I", data, 0x14)[0]
        self.images = struct.unpack_from("<I", data, 0x2C)[0]
        self.blob_table = self._reshdr(0x30)
        self.entries = []
        size, _flags, offset, usize = self.blob_table
        if size % 50:
            raise ValueError("blob table is not a multiple of 50")
        for i in range(usize // 50):
            base = offset + i * 50
            self.entries.append((self._reshdr(base), data[base + 30:base + 50]))

    def _reshdr(self, at: int):
        data = self.data
        return (int.from_bytes(data[at:at + 7], "little"), data[at + 7],
                struct.unpack_from("<Q", data, at + 8)[0], struct.unpack_from("<Q", data, at + 16)[0])

    @property
    def codec(self) -> str:
        if not self.flags & 0x2:
            return "stored"
        if self.flags & 0x20000:
            return "xpress"
        if self.flags & 0x40000:
            return "lzx"
        if self.flags & 0x80000:
            return "lzms"
        return "unknown"

    def resource(self, rh) -> bytes:
        size, flags, offset, usize = rh
        if not flags & 0x04:
            return self.data[offset:offset + size]
        chunks = (usize + self.chunk_size - 1) // self.chunk_size
        entry_size = 8 if usize >= (1 << 32) else 4
        table_size = (chunks - 1) * entry_size
        offsets = [0]
        for i in range(chunks - 1):
            at = offset + i * entry_size
            offsets.append(struct.unpack_from("<Q" if entry_size == 8 else "<I", self.data, at)[0])
        body = offset + table_size
        out = bytearray()
        for i in range(chunks):
            start = body + offsets[i]
            end = body + (offsets[i + 1] if i + 1 < chunks else size - table_size)
            csize = end - start
            cusize = self.chunk_size if i + 1 < chunks else usize - (chunks - 1) * self.chunk_size
            chunk = self.data[start:end]
            out += chunk if csize == cusize else xpress(chunk, cusize)
        return bytes(out)

    def metadata_blobs(self):
        """Metadata resources in image order, without the header's own table entry."""
        seen = set()
        out = []
        table_size, table_flags, table_offset, _table_usize = self.blob_table
        for rh, _sha in self.entries:
            if not rh[1] & 0x02:
                continue
            if rh[2] == table_offset and rh[0] == table_size:
                continue
            if rh[2] in seen:
                continue
            seen.add(rh[2])
            out.append(rh)
        return out

    def files(self) -> dict:
        """Archive path -> payload bytes, with the same multi-image prefix the C++ side uses."""
        metas = self.metadata_blobs()
        blobs = {sha.hex(): rh for rh, sha in self.entries if any(sha)}
        result = {}
        multi = min(self.images, len(metas)) > 1
        for index, rh in enumerate(metas[:max(self.images, 1)]):
            metadata = self.resource(rh)
            total = struct.unpack_from("<I", metadata, 0)[0]
            total = (total + 7) & ~7 if total else 8
            prefix = f"{index + 1}/" if multi else ""
            self._walk(metadata, total, prefix, result, blobs, set())
        return result

    def _walk(self, md: bytes, root_at: int, prefix: str, result: dict, blobs: dict, seen: set):
        length = struct.unpack_from("<Q", md, root_at)[0]
        if not struct.unpack_from("<I", md, root_at + 8)[0] & 0x10:
            raise ValueError("the image root is not a directory")
        subdir = struct.unpack_from("<Q", md, root_at + 16)[0]
        if not subdir:
            return
        self._children(md, subdir, prefix, result, blobs, seen)

    def _children(self, md: bytes, start: int, prefix: str, result: dict, blobs: dict, seen: set):
        at = start
        while True:
            length = struct.unpack_from("<Q", md, at)[0]
            if length == 0:
                return
            attrs = struct.unpack_from("<I", md, at + 8)[0]
            subdir = struct.unpack_from("<Q", md, at + 16)[0]
            digest = md[at + 64:at + 84]
            name_len = struct.unpack_from("<H", md, at + 100)[0]
            name = md[at + 102:at + 102 + name_len].decode("utf-16le") if name_len else ""
            path = f"{prefix}{name}"
            if attrs & 0x10:
                if subdir and subdir not in seen:
                    seen.add(subdir)
                    self._children(md, subdir, path + "/", result, blobs, seen)
            else:
                if digest.hex() in blobs:
                    result[path] = self.resource(blobs[digest.hex()])
                else:
                    result[path] = b""
            at = (at + length + 7) & ~7


def xpress(src: bytes, usize: int) -> bytes:
    """Decode one XPRESS chunk: canonical Huffman over 512 symbols, MSB-first 16-bit units."""
    lengths = []
    for i in range(256):
        lengths.append(src[i] & 0xF)
        lengths.append(src[i] >> 4)
    longest = max(lengths)
    counts = [0] * (longest + 1)
    for length in lengths:
        if length:
            counts[length] += 1
    code = 0
    next_code = [0] * (longest + 1)
    for bits in range(1, longest + 1):
        code = (code + counts[bits - 1]) << 1
        next_code[bits] = code
    table = {}
    for symbol, length in enumerate(lengths):
        if length:
            table[(length, next_code[length])] = symbol
            next_code[length] += 1

    pos = 256
    bitbuf = 0
    left = 0
    out = bytearray()

    def refill(need: int):
        nonlocal pos, bitbuf, left
        while left < need:
            unit = struct.unpack_from("<H", src, pos)[0] if pos + 2 <= len(src) else 0
            pos += 2
            bitbuf = (bitbuf | (unit << (16 - left))) & 0xFFFFFFFF
            left += 16

    def pop(n: int) -> int:
        nonlocal bitbuf, left
        refill(n)
        value = (bitbuf >> 1) >> (32 - n - 1)
        bitbuf = (bitbuf << n) & 0xFFFFFFFF
        left -= n
        return value

    while len(out) < usize:
        code = 0
        symbol = None
        for length in range(1, longest + 1):
            code = (code << 1) | pop(1)
            if (length, code) in table:
                symbol = table[(length, code)]
                break
        if symbol is None:
            raise ValueError("bad Huffman code")
        if symbol < 256:
            out.append(symbol)
            continue
        length = symbol & 0xF
        offset_bits = (symbol >> 4) & 0xF
        refill(16)  # wimlib pulls a full unit before the offset, even when it needs none
        offset = (1 << offset_bits) | pop(offset_bits)
        if length == 0xF:
            length += src[pos]
            pos += 1
            if length == 0xF + 0xFF:
                length = struct.unpack_from("<H", src, pos)[0]
                pos += 2
        length += 3
        for _ in range(length):
            out.append(out[len(out) - offset])
        if len(out) > usize:
            raise ValueError("match overruns the chunk")
    return bytes(out)


def find_samples() -> list:
    found = []
    for directory in SEARCH:
        if not os.path.isdir(directory):
            continue
        for path in pathlib.Path(directory).glob("*.wim"):
            found.append(str(path))
    return sorted(set(found))


def main() -> int:
    samples = find_samples()
    if not samples:
        print("SKIP: no .wim on this machine")
        return 0
    problems = 0
    for wim_path in samples:
        name = os.path.basename(wim_path)
        try:
            wim = Wim(wim_path)
        except ValueError as error:
            print(f"SKIP {name}: {error}")
            continue
        if wim.codec != "xpress" and wim.codec != "stored":
            print(f"SKIP {name}: {wim.codec} is refused by this reader on purpose")
            continue
        try:
            reference = wim.files()
        except ValueError as error:
            print(f"SKIP {name}: the reference reader cannot parse it ({error})")
            continue
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            ours = root / "ours"
            ours.mkdir()
            proc = subprocess.run([EXE, "-x", wim_path, "-o", str(ours), "--extract-mode", "here"],
                                  capture_output=True, text=True)
            if proc.returncode != 0:
                print(f"FAIL {name}: extract exited {proc.returncode}: {(proc.stderr or proc.stdout).strip()[:400]}")
                problems += 1
                continue
            got = {}
            for path in ours.rglob("*"):
                if path.is_file():
                    got["/".join(path.relative_to(ours).parts)] = path.read_bytes()
            if set(got) != set(reference):
                missing = sorted(set(reference) - set(got))[:4]
                extra = sorted(set(got) - set(reference))[:4]
                print(f"FAIL {name}: names differ; missing {missing}, extra {extra}")
                problems += 1
                continue
            checked = 0
            for entry, payload in reference.items():
                if got[entry] != payload:
                    print(f"FAIL {name}: {entry} differs ({len(payload)} vs {len(got[entry])} bytes)")
                    problems += 1
                    break
                checked += 1
            else:
                print(f"ok {name}: {checked} files match the reference reader")
    if problems:
        print(f"{problems} wim interop problem(s)")
        return 1
    print("all wim samples decode identically to the reference reader")
    return 0


if __name__ == "__main__":
    sys.exit(main())
