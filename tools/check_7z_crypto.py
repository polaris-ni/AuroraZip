#!/usr/bin/env python3
"""check_7z_crypto.py -- cross-check the 7z AES writer against real 7-Zip.

utest_z7crypto writes content-encrypted and header-encrypted archives into
AZ_INTEROP_DIR. This gate runs the official 7-Zip CLI over those exact files,
which is the only way to prove the emitted AES coder properties, KDF password
encoding and file-name encryption match a second implementation (T2.1,
FR-SEC-02, 05 §1-§2).

An absent 7z.exe is reported as a skip, not as a pass of the comparison; a
present implementation that rejects our archive fails the gate.
"""

import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

PASSWORD = "aurora-7z-aes-test"
ALPHA = b"A" * 1000
BETA = b"B" * 500

COMMON_7Z_PATHS = (
    r"C:\Program Files\7-Zip\7z.exe",
    r"C:\Program Files\AMD\AMDInstallManager\7z.exe",
)


def find_7z():
    """Return a 7z executable, or None when none is installed."""
    candidates = []
    env = os.environ.get("AZ_7Z_EXE")
    if env:
        candidates.append(env)
    for name in ("7z", "7za", "7z.exe"):
        found = shutil.which(name)
        if found:
            candidates.append(found)
    candidates.extend(COMMON_7Z_PATHS)
    for exe in candidates:
        if exe and Path(exe).is_file():
            return exe
    for root in (r"C:\Program Files", r"C:\Program Files (x86)"):
        if not Path(root).is_dir():
            continue
        for exe in Path(root).glob("*/7z.exe"):
            candidates.append(str(exe))
    for exe in candidates:
        if exe and Path(exe).is_file():
            return exe
    print("SKIP check_7z_crypto: 7z executable not found (set AZ_7Z_EXE to override)")
    return None


def run(seven_zip, args, cwd):
    return subprocess.run([seven_zip, *args], cwd=cwd, capture_output=True, timeout=180)


def test_archive(seven_zip, path):
    result = run(seven_zip, ["t", f"-p{PASSWORD}", str(path)], path.parent)
    output = (result.stdout or b"") + (result.stderr or b"")
    if result.returncode != 0 or b"Everything is Ok" not in output:
        raise SystemExit(f"FAIL check_7z_crypto: 7-Zip rejected {path.name}:\n{output}")


def list_unencrypted(seven_zip, path):
    result = run(seven_zip, ["l", str(path)], path.parent)
    output = (result.stdout or b"") + (result.stderr or b"")
    if result.returncode != 0:
        raise SystemExit(f"FAIL check_7z_crypto: cannot list {path.name} without a password:\n{output}")
    if b"alpha.txt" not in output or b"beta.txt" not in output:
        raise SystemExit(f"FAIL check_7z_crypto: names missing from plain listing of {path.name}")


def reject_without_password(seven_zip, path):
    result = run(seven_zip, ["l", "-p", str(path)], path.parent)
    output = (result.stdout or b"") + (result.stderr or b"")
    if result.returncode == 0:
        raise SystemExit(f"FAIL check_7z_crypto: {path.name} opened without the password")
    if b"alpha.txt" in output:
        raise SystemExit(f"FAIL check_7z_crypto: {path.name} leaked names without the password")


def extract_and_compare(seven_zip, path, destination):
    result = run(seven_zip, ["x", "-y", f"-p{PASSWORD}", f"-o{destination}", str(path)], path.parent)
    output = (result.stdout or b"") + (result.stderr or b"")
    if result.returncode != 0:
        raise SystemExit(f"FAIL check_7z_crypto: cannot extract {path.name}:\n{output}")
    if (Path(destination) / "alpha.txt").read_bytes() != ALPHA:
        raise SystemExit(f"FAIL check_7z_crypto: alpha.txt differs after 7-Zip extraction of {path.name}")
    if (Path(destination) / "beta.txt").read_bytes() != BETA:
        raise SystemExit(f"FAIL check_7z_crypto: beta.txt differs after 7-Zip extraction of {path.name}")


def main(interop_dir):
    root = Path(interop_dir).resolve()
    if not root.is_dir():
        raise SystemExit(f"FAIL check_7z_crypto: interop directory missing: {root}")
    content = root / "content_aes.7z"
    header = root / "header_aes.7z"
    for path in (content, header):
        if not path.is_file():
            raise SystemExit(f"FAIL check_7z_crypto: expected writer output missing: {path}")

    seven_zip = find_7z()
    if seven_zip is None:
        return 0

    test_archive(seven_zip, content)
    test_archive(seven_zip, header)
    list_unencrypted(seven_zip, content)
    reject_without_password(seven_zip, header)

    with tempfile.TemporaryDirectory(prefix="az-7z-crypto-") as temp:
        extract_and_compare(seven_zip, content, temp)
        extract_and_compare(seven_zip, header, temp)

    print(f"check_7z_crypto: 7-Zip accepted content + header AES archives ({seven_zip})")
    return 0


if __name__ == "__main__":
    interop = sys.argv[1] if len(sys.argv) > 1 else "build/interop/z7crypto"
    sys.exit(main(interop))
