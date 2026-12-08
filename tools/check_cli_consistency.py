#!/usr/bin/env python3
"""FR-CLI-08 / T4.9 consistency gate: CLI and the shared JobSpec C ABI produce the
same archive bytes.

The GUI does not call the engine directly; it compiles its intent into the same
`az.jobspec.v1` document and hands it to `azapi.dll`.  This gate builds a zip through
`aurorazip.exe` and through `az_job_execute` in the DLL, then compares SHA-256.  A
drift in the JobSpec compiler, defaults or writer path makes the digests differ.
"""

from __future__ import annotations

import ctypes
import hashlib
import json
import os
import subprocess
import sys
import tempfile
from pathlib import Path


def fail(message: str) -> int:
    print(f"check_cli_consistency: {message}", file=sys.stderr)
    return 1


def sha256(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def run_jobspec(dll_path: Path, document: dict) -> int:
    dll = ctypes.CDLL(str(dll_path))
    dll.az_job_execute.argtypes = [ctypes.c_char_p, ctypes.c_void_p, ctypes.c_void_p,
                                   ctypes.POINTER(ctypes.c_int)]
    dll.az_job_execute.restype = ctypes.c_void_p
    dll.az_task_wait.argtypes = [ctypes.c_void_p, ctypes.c_uint32, ctypes.c_void_p]
    dll.az_task_wait.restype = ctypes.c_int
    dll.az_task_free.argtypes = [ctypes.c_void_p]
    dll.az_task_free.restype = None

    text = json.dumps(document, ensure_ascii=False, separators=(",", ":")).encode("utf-8")
    status = ctypes.c_int(0)
    task = dll.az_job_execute(text, None, None, ctypes.byref(status))
    if not task:
        return int(status.value)
    try:
        return int(dll.az_task_wait(task, 0, None))
    finally:
        dll.az_task_free(task)


def main(argv: list[str]) -> int:
    if len(argv) != 2:
        return fail("usage: check_cli_consistency.py <aurorazip executable>")
    exe = Path(argv[1]).resolve()
    if not exe.is_file():
        return fail(f"executable not found: {exe}")
    dll_path = exe.with_name("azapi.dll")
    if not dll_path.is_file():
        return fail(f"azapi.dll not found beside {exe}")

    old_cwd = Path.cwd()
    with tempfile.TemporaryDirectory(prefix="aurora-cli-consistency-") as tmp:
        work = Path(tmp)
        (work / "payload.txt").write_text("AuroraZip GUI/CLI consistency\n" * 4000, encoding="utf-8")
        env = os.environ.copy()
        env.pop("AURORAZIP_OPTIONS", None)
        try:
            os.chdir(work)
            cli = subprocess.run([str(exe), "-a", "cli.zip", "payload.txt"], cwd=work, env=env,
                                 capture_output=True, text=True, encoding="utf-8", errors="replace")
            if cli.returncode != 0:
                return fail(f"CLI add exited {cli.returncode}: {cli.stderr.strip()}")

            document = {
                "schema": "az.jobspec.v1",
                "action": "add",
                "archive": "gui.zip",
                "inputs": ["payload.txt"],
                "format": "zip",
            }
            status = run_jobspec(dll_path, document)
            if status != 0:
                return fail(f"JobSpec add exited {status}")

            cli_hash = sha256(work / "cli.zip")
            gui_hash = sha256(work / "gui.zip")
            if cli_hash != gui_hash:
                return fail(f"archive digests differ: cli {cli_hash} vs jobspec {gui_hash}")
        finally:
            os.chdir(old_cwd)

    print("check_cli_consistency: CLI and JobSpec archive SHA-256 match")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))
