#!/usr/bin/env python3
"""check_zip_crypto.py -- independent decoder for the WinZip AE-1 output.

utest_zcrypto writes `ae1_roundtrip.zip` and the AE-2 variant into AZ_INTEROP_DIR.
This gate re-implements the whole AE stack from the specification -- PBKDF2/HMAC from
the standard library, AES-256 in pure Python (no pycryptodome/cryptography), CTR with
the WinZip counter convention -- and checks that every encrypted member:

  * derives the key from salt + password with 1000 PBKDF2-HMAC-SHA1 rounds,
  * matches the 2-byte password verification value,
  * decrypts to the expected plaintext (deflate inflated through zlib),
  * carries an HMAC-SHA1 (10-byte truncation) over the *ciphertext*, and
  * stores the plaintext CRC where AE-1 requires it (AE-2 keeps it zero).

A failure here means the writer and the rest of the world disagree about the format,
which is exactly the FR-SEC-02 "interop" criterion. The script is a gate, so it always
exits non-zero on any mismatch instead of printing a warning.
"""

import hashlib
import hmac
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import zlib
from pathlib import Path

PASSWORD = b"aurora-ae-256-test"

# ---------------------------------------------------------------- AES (encrypt only)

SBOX = bytes.fromhex(
    "637c777bf26b6fc53001672bfed7ab76 ca82c97dfa5947f0add4a2af9ca472c0"
    "b7fd9326363ff7cc34a5e5f171d83115 04c723c31896059a071280e2eb27b275"
    "09832c1a1b6e5aa0523bd6b329e32f84 53d100ed20fcb15b6acbbe394a4c58cf"
    "d0efaafb434d338545f9027f503c9fa8 51a3408f929d38f5bcb6da2110fff3d2"
    "cd0c13ec5f974417c4a77e3d645d1973 60814fdc222a908846eeb814de5e0bdb"
    "e0323a0a4906245cc2d3ac629195e479 e7c8376d8dd54ea96c56f4ea657aae08"
    "ba78252e1ca6b4c6e8dd741f4bbd8b8a 703eb5664803f60e613557b986c11d9e"
    "e1f8981169d98e949b1e87e9ce5528df 8ca1890dbfe6426841992d0fb054bb16".replace(" ", "")
)


def _xtime(a):
    a <<= 1
    return (a ^ 0x1B) & 0xFF if a & 0x100 else a


def _expand_key(key):
    nk = len(key) // 4
    if nk not in (4, 6, 8):
        raise ValueError("AES key must be 16, 24 or 32 bytes")
    rounds = nk + 6
    words = [list(key[4 * i : 4 * i + 4]) for i in range(nk)]
    rcon = 1
    for i in range(nk, 4 * (rounds + 1)):
        temp = list(words[i - 1])
        if i % nk == 0:
            temp = temp[1:] + temp[:1]
            temp = [SBOX[b] for b in temp]
            temp[0] ^= rcon
            rcon = _xtime(rcon)
        elif nk > 6 and i % nk == 4:
            temp = [SBOX[b] for b in temp]
        words.append([words[i - nk][j] ^ temp[j] for j in range(4)])
    return words, rounds


def _expand_key(key):
    nk = len(key) // 4
    if nk not in (4, 6, 8):
        raise ValueError("AES key must be 16, 24 or 32 bytes")
    rounds = nk + 6
    words = [list(key[4 * i : 4 * i + 4]) for i in range(nk)]
    rcon = 1
    for i in range(nk, 4 * (rounds + 1)):
        temp = list(words[i - 1])
        if i % nk == 0:
            temp = temp[1:] + temp[:1]
            temp = [SBOX[b] for b in temp]
            temp[0] ^= rcon
            rcon = _xtime(rcon)
        elif nk > 6 and i % nk == 4:
            temp = [SBOX[b] for b in temp]
        words.append([words[i - nk][j] ^ temp[j] for j in range(4)])
    return words, rounds


def _encrypt_block(key_schedule, rounds, block):
    state = list(block)
    for j in range(16):
        state[j] ^= key_schedule[j // 4][j % 4]

    def add_round_key(r):
        for j in range(16):
            state[j] ^= key_schedule[r * 4 + j // 4][j % 4]

    def sub_shift():
        nonlocal state
        state = [SBOX[b] for b in state]
        # ShiftRows on the column-major state: row r rotates left by r.
        for r in range(1, 4):
            row = [state[r + 4 * c] for c in range(4)]
            row = row[r:] + row[:r]
            for c in range(4):
                state[r + 4 * c] = row[c]

    def mix_columns():
        for c in range(4):
            a = state[4 * c : 4 * c + 4]
            b = a[:]
            t = a[0] ^ a[1] ^ a[2] ^ a[3]
            state[4 * c + 0] = a[0] ^ t ^ _xtime(a[0] ^ a[1])
            state[4 * c + 1] = a[1] ^ t ^ _xtime(a[1] ^ a[2])
            state[4 * c + 2] = a[2] ^ t ^ _xtime(a[2] ^ a[3])
            state[4 * c + 3] = a[3] ^ t ^ _xtime(a[3] ^ b[0])

    for r in range(1, rounds):
        sub_shift()
        mix_columns()
        add_round_key(r)
    sub_shift()
    add_round_key(rounds)
    return state


def self_test():
    """FIPS-197 vectors; a broken AES here would make every later check meaningless."""
    plain = bytes.fromhex("00112233445566778899aabbccddeeff")
    cases = [
        (bytes(range(32)), "8ea2b7ca516745bfeafc49904b496089"),  # AES-256
        (bytes(range(16)), "69c4e0d86a7b0430d8cdb78070b4c55a"),  # AES-128
    ]
    for key, expected in cases:
        schedule, rounds = _expand_key(key)
        got = bytes(_encrypt_block(schedule, rounds, plain)).hex()
        if got != expected:
            return f"AES self-test failed for {len(key) * 8}-bit key: {got} != {expected}"
    return None


def aes_ctr_decrypt(key, ciphertext):
    """WinZip AE counter mode: 16-byte block, little-endian 32-bit counter from 1."""
    schedule, rounds = _expand_key(key)
    out = bytearray()
    for index in range(0, len(ciphertext), 16):
        counter = struct.pack("<I", index // 16 + 1) + b"\x00" * 12
        stream = _encrypt_block(schedule, rounds, counter)
        chunk = ciphertext[index : index + 16]
        out.extend(a ^ b for a, b in zip(chunk, stream))
    return bytes(out)


# ---------------------------------------------------------------- zip parsing


def find_aes_extra(extra):
    pos = 0
    while pos + 4 <= len(extra):
        tag, size = struct.unpack_from("<HH", extra, pos)
        data = extra[pos + 4 : pos + 4 + size]
        if tag == 0x9901 and len(data) == 7:
            version, vendor, strength, method = struct.unpack("<H2sBH", data)
            return version, vendor, strength, method
        pos += 4 + size
    return None


def decode_archive(path: Path):
    problems = []
    bodies = {}
    blob = path.read_bytes()
    eocd = blob.rfind(b"PK\x05\x06")
    if eocd < 0:
        return [f"{path.name}: end record not found"]
    count, _cd_size, cd_offset = struct.unpack_from("<HII", blob, eocd + 10)
    if cd_offset == 0xFFFFFFFF:
        return [f"{path.name}: ZIP64 fixture not expected here"]

    offset = 0
    seen = 0
    for index in range(count):
        if blob[offset : offset + 4] != b"PK\x03\x04":
            problems.append(f"{path.name}: local header {index} missing")
            break
        (version, flags, method, _t, _d, crc, packed, unpacked, name_len, extra_len) = struct.unpack_from(
            "<HHHHHIIIHH", blob, offset + 4
        )
        name = blob[offset + 30 : offset + 30 + name_len].decode("utf-8")
        extra = blob[offset + 30 + name_len : offset + 30 + name_len + extra_len]
        data_at = offset + 30 + name_len + extra_len
        payload = blob[data_at : data_at + packed]
        if flags & 0x0001:
            aes = find_aes_extra(extra)
            if aes is None:
                problems.append(f"{path.name}: {name} encrypted without a 0x9901 extra")
                offset = data_at + packed
                seen += 1
                continue
            aes_version, vendor, strength, real_method = aes
            if vendor != b"AE":
                problems.append(f"{path.name}: {name} vendor id {vendor!r}")
            if method != 99:
                problems.append(f"{path.name}: {name} encrypted entry must announce method 99")
            key_len = {1: 16, 2: 24, 3: 32}[strength]
            salt_len = {1: 8, 2: 12, 3: 16}[strength]
            salt = payload[:salt_len]
            check = payload[salt_len : salt_len + 2]
            ciphertext = payload[salt_len + 2 : -10]
            mac = payload[-10:]
            material = hashlib.pbkdf2_hmac("sha1", PASSWORD, salt, 1000, 2 * key_len + 2)
            if material[2 * key_len : 2 * key_len + 2] != check:
                problems.append(f"{path.name}: {name} password check value mismatch")
            mac_key = material[key_len : 2 * key_len]
            computed = hmac.new(mac_key, ciphertext, hashlib.sha1).digest()[:10]
            if computed != mac:
                problems.append(f"{path.name}: {name} HMAC mismatch (writer and spec disagree)")
            plain = aes_ctr_decrypt(material[:key_len], ciphertext)
            if real_method == 0:
                body = plain
            elif real_method == 8:
                try:
                    body = zlib.decompress(plain, -15)
                except zlib.error as exc:
                    problems.append(f"{path.name}: {name} inflate failed: {exc}")
                    body = None
            else:
                problems.append(f"{path.name}: {name} unexpected method {real_method}")
                body = None
            if body is not None:
                bodies[name] = body
                if len(body) != unpacked:
                    problems.append(f"{path.name}: {name} size {len(body)} != {unpacked}")
                if aes_version == 1 and crc != (zlib.crc32(body) & 0xFFFFFFFF):
                    problems.append(f"{path.name}: {name} AE-1 CRC field does not match")
                if aes_version == 2 and crc != 0:
                    problems.append(f"{path.name}: {name} AE-2 CRC field must be zero")
        else:
            # Plain entries still get walked so offsets stay honest.
            bodies[name] = payload
        offset = data_at + packed
        seen += 1
    if seen != count:
        problems.append(f"{path.name}: expected {count} entries, walked {seen}")
    return problems, bodies


def find_libarchive_tar():
    exe = shutil.which("tar")
    if exe is None and os.name == "nt":
        candidate = Path(os.environ.get("SystemRoot", r"C:\Windows")) / "System32" / "tar.exe"
        if candidate.is_file():
            exe = str(candidate)
    if exe is None:
        return None
    try:
        out = subprocess.run([exe, "--version"], capture_output=True, text=True, timeout=30)
    except (OSError, subprocess.SubprocessError):
        return None
    return exe if "libarchive" in (out.stdout + out.stderr).lower() else None


def cross_check_libarchive(path: Path, bodies):
    """A third-party implementation must agree with our reader on the plaintext."""
    tar = find_libarchive_tar()
    if tar is None:
        return [f"{path.name}: no libarchive bsdtar found; skipped"], 0
    problems = []
    checked = 0
    with tempfile.TemporaryDirectory(prefix="az-crypto-") as tmp:
        run = subprocess.run(
            [tar, "-xf", str(path), "-C", tmp, "--passphrase", PASSWORD],
            capture_output=True,
            text=True,
            timeout=120,
        )
        if run.returncode != 0:
            problems.append(f"{path.name}: libarchive failed ({run.returncode}): {run.stderr.strip()}")
            return problems, 0
        for name, expected in bodies.items():
            unpacked = Path(tmp) / name
            if not unpacked.is_file():
                problems.append(f"{path.name}: libarchive did not extract {name}")
                continue
            actual = unpacked.read_bytes()
            if actual != expected:
                problems.append(f"{path.name}: libarchive plaintext of {name} differs from ours")
            checked += 1
    return problems, checked


def main(argv):
    if len(argv) < 2:
        print("usage: check_zip_crypto.py <interop-dir>")
        return 2
    root = Path(argv[1])
    targets = [root / "ae1_roundtrip.zip", root / "ae2_from_ae1.zip"]
    missing = [str(p) for p in targets if not p.is_file()]
    if missing:
        print("FAIL check_zip_crypto: missing fixtures: " + ", ".join(missing))
        return 1

    problems = []
    broken = self_test()
    if broken:
        print("FAIL check_zip_crypto: " + broken)
        return 1
    total = 0
    for path in targets:
        found, bodies = decode_archive(path)
        problems.extend(found)
        total += len(bodies)
        lib_problems, lib_checked = cross_check_libarchive(path, bodies)
        problems.extend(lib_problems)
    if problems:
        for line in problems:
            print("FAIL check_zip_crypto: " + line)
        return 1
    print(f"check_zip_crypto: {total} entries decode independently and agree with libarchive")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
