#!/usr/bin/env python3
"""FR-CLI-05 pipe gate: `--stdin` -> archive -> `--stdout` round-trip.

The spawn also proves that `--stdout` keeps the banner and every summary off stdout,
and that a multi-entry archive is rejected instead of being silently concatenated.
"""

from __future__ import annotations

import json
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
PAYLOAD = b"stdin stream payload\n\x00binary tail"


def fail(message: str) -> int:
    print(f"check_cli_streams: {message}", file=sys.stderr)
    return 1


def main(argv: list[str]) -> int:
    if len(argv) != 2:
        return fail("usage: check_cli_streams.py <aurorazip executable>")
    exe = Path(argv[1])
    if not exe.is_file():
        return fail(f"executable not found: {exe}")

    with tempfile.TemporaryDirectory(prefix="aurora-cli-streams-") as tmp:
        archive = Path(tmp) / "stream.zip"
        add = subprocess.run([str(exe), "-a", str(archive), "--stdin"], cwd=ROOT, input=PAYLOAD,
                             capture_output=True)
        if add.returncode != 0:
            return fail(f"--stdin add exited {add.returncode}: {add.stderr.decode(errors='replace')}")
        if not archive.is_file():
            return fail("--stdin add did not create the archive")

        listing = subprocess.run([str(exe), "-l", "--json", str(archive)], cwd=ROOT, capture_output=True,
                                 text=True, encoding="utf-8", errors="replace")
        if listing.returncode != 0:
            return fail(f"--stdin listing exited {listing.returncode}: {listing.stderr.strip()}")
        document = json.loads(listing.stdout)
        if [entry["path"] for entry in document["entries"]] != ["stream"]:
            return fail(f"--stdin entry must be named after the archive stem, got {document['entries']!r}")

        extract = subprocess.run([str(exe), "-x", str(archive), "--stdout"], cwd=ROOT, capture_output=True)
        if extract.returncode != 0:
            return fail(f"--stdout extract exited {extract.returncode}: "
                        f"{extract.stderr.decode(errors='replace')}")
        if extract.stdout != PAYLOAD:
            return fail(f"--stdout payload mismatch: {extract.stdout!r} != {PAYLOAD!r}")
        if extract.stderr.strip():
            return fail(f"--stdout wrote diagnostics to stderr: {extract.stderr!r}")

        many = subprocess.run([str(exe), "-x", str(ROOT / "tests" / "corpus" / "zip_py_5files.zip"),
                               "--stdout"], cwd=ROOT, capture_output=True)
        if many.returncode != 7:
            return fail(f"multi-entry --stdout must be exit 7, got {many.returncode}")
        if many.stdout:
            return fail("multi-entry --stdout leaked payload bytes")
    print("check_cli_streams: --stdin/--stdout round-trip and conflict pass")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))
