#!/usr/bin/env python3
"""FR-CLI-10 gate: AURORAZIP_OPTIONS injects defaults before the real argv.

The checks are:
  * a policy `--json` reaches the parser when the user did not pass it;
  * a policy `--level 9` loses to an explicit `--level 1` (byte-identical archive);
  * actions, positionals, `--` and malformed quoting are refused with exit 7.
"""

from __future__ import annotations

import hashlib
import os
import subprocess
import sys
import tempfile
from pathlib import Path

LEVEL_ENV = "--level 9"
BASE_LEVEL = "1"


def fail(message: str) -> int:
    print(f"check_cli_env: {message}", file=sys.stderr)
    return 1


def run(exe: Path, args: list[str], env_value: str | None, cwd: Path) -> subprocess.CompletedProcess:
    env = os.environ.copy()
    env["AURORAZIP_OPTIONS"] = env_value or ""
    return subprocess.run([str(exe), *args], cwd=cwd, env=env, capture_output=True, text=True,
                          encoding="utf-8", errors="replace")


def main(argv: list[str]) -> int:
    if len(argv) != 2:
        return fail("usage: check_cli_env.py <aurorazip executable>")
    exe = Path(argv[1])
    if not exe.is_file():
        return fail(f"executable not found: {exe}")

    with tempfile.TemporaryDirectory(prefix="aurora-cli-env-") as tmp:
        work = Path(tmp)
        source = work / "payload.txt"
        source.write_text("AuroraZip policy injection\n" * 20000, encoding="utf-8")

        baseline = work / "baseline.zip"
        plain = run(exe, ["-a", str(baseline), source.name, "--level", BASE_LEVEL], None, work)
        if plain.returncode != 0:
            return fail(f"baseline add exited {plain.returncode}: {plain.stderr.strip()}")

        overridden = work / "overridden.zip"
        with_env = run(exe, ["-a", str(overridden), source.name, "--level", BASE_LEVEL], LEVEL_ENV, work)
        if with_env.returncode != 0:
            return fail(f"environment add exited {with_env.returncode}: {with_env.stderr.strip()}")
        if hashlib.sha256(baseline.read_bytes()).digest() != hashlib.sha256(overridden.read_bytes()).digest():
            return fail("explicit --level 1 did not win over AURORAZIP_OPTIONS=--level 9")

        listing = run(exe, ["-l", str(baseline)], "--json", work)
        if listing.returncode != 0:
            return fail(f"environment --json listing exited {listing.returncode}: {listing.stderr.strip()}")
        if not listing.stdout.lstrip().startswith("{"):
            return fail(f"environment --json did not reach stdout: {listing.stdout[:80]!r}")

        for value, needle in (("-a", "selects an action"), ("payload.txt", "positional token"),
                              ("--", "'--' is not allowed"), ("--log \"unterminated", "unterminated")):
            refused = run(exe, ["-l", str(baseline)], value, work)
            if refused.returncode != 7:
                return fail(f"{value!r} must exit 7, got {refused.returncode}: {refused.stderr.strip()}")
            if needle not in refused.stderr:
                return fail(f"{value!r} diagnostic missing {needle!r}: {refused.stderr.strip()}")

    print("check_cli_env: policy defaults, explicit precedence and refusals pass")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))
