#!/usr/bin/env python3
"""FR-CLI-09 Unicode gate: argv, archive names and console output stay UTF-8.

The filename deliberately uses a code point outside every legacy ANSI code page, so
an ACP-encoded `main` argv would mangle it before the archive is even created.  The
listing check compares the exact UTF-8 bytes returned on stdout, which is the same
byte stream a UTF-8 console renders.
"""

from __future__ import annotations

import json
import subprocess
import sys
import tempfile
from pathlib import Path

NAME = "\U0001f600 中文.txt"  # emoji + CJK, not representable in CP936
PAYLOAD = "Unicode payload \u00e9\u4e00\u4e0a".encode("utf-8")


def fail(message: str) -> int:
    print(f"check_cli_unicode: {message}", file=sys.stderr)
    return 1


def main(argv: list[str]) -> int:
    if len(argv) != 2:
        return fail("usage: check_cli_unicode.py <aurorazip executable>")
    exe = Path(argv[1])
    if not exe.is_file():
        return fail(f"executable not found: {exe}")

    with tempfile.TemporaryDirectory(prefix="aurora-cli-unicode-") as tmp:
        work = Path(tmp)
        source = work / NAME
        source.write_bytes(PAYLOAD)

        for suffix in ("zip", "7z", "tar"):
            archive = work / f"\u6863\u6848.{suffix}"

            add = subprocess.run([str(exe), "-a", str(archive), NAME], cwd=work, capture_output=True)
            if add.returncode != 0:
                return fail(f"Unicode {suffix} add exited {add.returncode}: "
                            f"{add.stderr.decode(errors='replace')}")
            if not archive.is_file():
                return fail(f"Unicode {suffix} add did not create the archive")

            listing = subprocess.run([str(exe), "-l", "--json", str(archive)], cwd=work, capture_output=True,
                                     text=True, encoding="utf-8", errors="replace")
            if listing.returncode != 0:
                return fail(f"Unicode {suffix} listing exited {listing.returncode}: {listing.stderr.strip()}")
            document = json.loads(listing.stdout)
            paths = [entry["path"] for entry in document["entries"]]
            if paths != [NAME]:
                return fail(f"{suffix} argv or archive name was mangled: {paths!r} != {[NAME]!r}")

            text_listing = subprocess.run([str(exe), "-l", str(archive)], cwd=work, capture_output=True,
                                          text=True, encoding="utf-8", errors="replace")
            if text_listing.returncode != 0:
                return fail(f"{suffix} text listing exited {text_listing.returncode}: {text_listing.stderr.strip()}")
            if NAME not in text_listing.stdout:
                return fail(f"{suffix} stdout is not UTF-8 clean: {text_listing.stdout!r}")

            out = work / f"out-{suffix}"
            extract = subprocess.run([str(exe), "-e", str(archive), "-o", str(out)], cwd=work,
                                     capture_output=True)
            if extract.returncode != 0:
                return fail(f"{suffix} Unicode extract exited {extract.returncode}: "
                            f"{extract.stderr.decode(errors='replace')}")
            restored = out / NAME
            if not restored.is_file():
                return fail(f"{suffix} extracted name missing: {restored}")
            if restored.read_bytes() != PAYLOAD:
                return fail(f"{suffix} extracted payload differs")

    print("check_cli_unicode: UTF-8 argv, listing and extraction pass for zip/7z/tar")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))
