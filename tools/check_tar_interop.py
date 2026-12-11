#!/usr/bin/env python3
"""check_tar_interop.py -- reverse golden check for the tar writer.

utest_tar writes its archives into AZ_INTEROP_DIR. This gate decodes those exact
archives with two independent parsers -- libarchive (bsdtar / Windows System32
tar) and python's stdlib tarfile -- and compares the payloads byte-for-byte.
Together with utest_tar reading the bsdtar/tarfile-produced fixtures, this covers
both directions of the FR-FMT-01 cross-decode contract (01 §9).

bsdtar cannot materialise symlinks without Windows privileges, so the specials
archive (symlink + empty file) is verified via tarfile only. A missing parser
downgrades its half to a skip message; wrong bytes fail the gate.
"""

import shutil
import subprocess
import sys
import tarfile
import tempfile
from pathlib import Path

ALPHA = b"AuroraZip 7z cross-check line. " * 400
BETA = b"beta payload 0123456789 " * 300
GAMMA = bytes(65 + (i % 26) for i in range(1000))
LONG_PATH = ("deep/segment-00/nested-branch-with-a-very-long-name-01/"
             "and-another-branch-with-more-path-segments-02/leaf-with-long-name-003.dat")
# Non-ASCII names via escape so this source stays ASCII-only.
UTF8_NAME = "\u4e2d\u6587\u6863\u6848.txt"
STANDARD = {"alpha.txt": ALPHA, "beta.txt": BETA, "sub/gamma.dat": GAMMA}
# tar_pax.tar holds only the two PAX-carried members (long path + utf-8 name).
PAX = {
    LONG_PATH: b"payload under a path no ustar header can hold\n" * 20,
    UTF8_NAME: bytes(48 + (i % 10) for i in range(200)),
}
SPECIALS = {"empty.txt": "", "link-to-alpha": "alpha.txt"}  # str: symlink holds a target name


def _tar_probe_ok(exe: str, utf8_names: bool) -> bool:
    """Probe that a tar can actually read a PAX archive, optionally with UTF-8 names.

    Windows' built-in System32 tar.exe ships an old libarchive whose banner also
    says "libarchive" but which fails on PAX extended headers ("Archive entry has
    empty or unreadable filename") and on non-ASCII member names, so the version
    banner alone is not enough. Output is matched as bytes: the console code page
    may not carry the probe name even when extraction succeeds.
    """
    import io
    import os

    members = [("pax-probe-" + "f" * 120 + ".txt", b"probe\n")]
    if utf8_names:
        members.append(("\u4e2d\u6587\u6863\u6848.txt", b"probe2\n"))
    fd, path = tempfile.mkstemp(suffix=".tar")
    os.close(fd)
    try:
        with tarfile.open(path, "w", format=tarfile.PAX_FORMAT, encoding="utf-8") as tf:
            for name, payload in members:
                info = tarfile.TarInfo(name)
                info.size = len(payload)
                tf.addfile(info, io.BytesIO(payload))
        listing = subprocess.run([exe, "-tf", path], capture_output=True)
        out = listing.stdout or b""
        return all(name.encode("utf-8") in out for name, _ in members)
    except Exception:
        return False
    finally:
        try:
            os.remove(path)
        except OSError:
            pass


def find_tar():
    candidates = []
    for name in ("bsdtar", r"C:\Windows\System32\tar.exe", "tar"):
        found = shutil.which(name)
        if found is not None and found not in candidates:
            candidates.append(found)
    for exe in candidates:
        probe = subprocess.run([exe, "--version"], capture_output=True, text=True)
        banner = (probe.stdout or probe.stderr).strip().splitlines()
        # tar_pax.tar carries a non-ASCII member, so the parser must handle both.
        if "libarchive" in (banner[0] if banner else "") and _tar_probe_ok(exe, utf8_names=True):
            return exe
    print("SKIP check_tar_interop libarchive half: PAX/UTF-8-capable bsdtar not found; checked: "
          + ", ".join(candidates))
    return None


def expected_archives():
    # (name, file members, libarchive-applicable)
    return [
        ("tar_default.tar", STANDARD, True),
        ("tar_pax.tar", PAX, True),
        # specials: empty file payload b""; the symlink member is validated by its
        # linkname inside via_tarfile, not by payload bytes.
        ("tar_specials.tar", {"empty.txt": b"", "link-to-alpha": "alpha.txt"}, False),
    ]


def via_libarchive(tar: str, archive: Path, files: dict, work: Path) -> list:
    problems = []
    target = work / ("la-" + archive.stem)
    target.mkdir(parents=True, exist_ok=True)
    proc = subprocess.run([tar, "-xf", str(archive), "-C", str(target)], capture_output=True, text=True)
    if proc.returncode != 0:
        return [f"libarchive cannot decode {archive.name}: {(proc.stderr or proc.stdout).strip()}"]
    produced = [p.read_bytes() for p in target.rglob("*") if p.is_file()]
    for rel, want in files.items():
        # bsdtar may fold non-ASCII names into the console code page on Windows:
        # match by content instead of by name.
        if want not in produced:
            problems.append(f"{archive.name}: {rel} payload missing after libarchive extraction")
    return problems


def via_tarfile(archive: Path, files: dict) -> list:
    problems = []
    try:
        with tarfile.open(archive) as tf:
            members = {m.name: m for m in tf.getmembers()}
            for rel, want in files.items():
                if rel not in members:
                    problems.append(f"{archive.name}: {rel} absent from the tarfile listing")
                    continue
                if isinstance(want, str):  # symlink: the target lives in linkname
                    if members[rel].linkname != want:
                        problems.append(f"{archive.name}: {rel} link target differs")
                    continue
                got = tf.extractfile(rel).read() if members[rel].size > 0 else b""
                if got != want:
                    problems.append(f"{archive.name}: {rel} payload differs via python tarfile")
    except Exception as exc:  # noqa: BLE001 - any decode failure is a gate failure
        problems.append(f"python tarfile cannot decode {archive.name}: {exc}")
    return problems


def main() -> int:
    interop = Path(sys.argv[1]) if len(sys.argv) > 1 else Path("build/interop/tar")
    tar = find_tar()

    problems = []
    checks = 0
    for name, files, libarchive_ok in expected_archives():
        archive = interop / name
        if not archive.is_file():
            problems.append(f"missing writer output {name} (utest_tar did not run?)")
            continue
        if tar is not None and libarchive_ok:
            with tempfile.TemporaryDirectory(prefix="az-tar-la-") as tmp:
                problems.extend(via_libarchive(tar, archive, files, Path(tmp)))
            checks += 1
        problems.extend(via_tarfile(archive, files))
        checks += 1

    if problems:
        for problem in problems:
            print("FAIL: " + problem, file=sys.stderr)
        return 1
    print(f"check_tar_interop: {len(expected_archives())} archives decoded byte-exact ({checks} parser passes)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
