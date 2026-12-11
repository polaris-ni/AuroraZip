#!/usr/bin/env python3
"""fuzz_smoke.py -- mutation smoke runner for the archive readers (SRS 8.4).

Feeds mutated copies of the repository corpus to `aurorazip -t` and requires
that the process never crashes, never hangs and never takes the OS down: every
run must end with a documented exit code within the per-case timeout. Crashes
are exit codes 0xC0000005 and friends (NTSTATUS shaped), timeouts, or a missing
process; memory exhaustion by design (large declared sizes) is reported as
OutOfMemory and is fine.

The nightly workflow (`.github/workflows/fuzz-nightly.yml`) drives the same
runner until a 72 h budget is consumed across shards; this file is the unit that
ctest exercises with a small iteration count.
"""

import argparse
import os
import random
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

SEED_SUFFIXES = {".zip", ".7z", ".tar", ".gz", ".bz2", ".xz", ".zst", ".lz4",
                 ".br", ".cab", ".chm", ".wim", ".iso", ".rar", ".rpm", ".deb",
                 ".cpio", ".ar", ".msi", ".tgz", ".tbz2"}

# Documented exit codes (02 §3 / include/az/error.h): 0..20 inclusive.
MAX_DOCUMENTED_EXIT = 20
NTSTATUS_CRASH_FLOOR = 0xC0000000


def collect_seeds(corpus: Path):
    seeds = [p for p in corpus.rglob("*")
             if p.is_file() and p.suffix.lower() in SEED_SUFFIXES and p.stat().st_size > 8]
    return seeds


def mutate(data: bytes, rng: random.Random) -> bytes:
    """Apply one random structural mutation; keeps the container header often enough."""
    kind = rng.randrange(6)
    buf = bytearray(data)
    if kind == 0 and buf:  # single byte flip
        pos = rng.randrange(len(buf))
        buf[pos] ^= 1 << rng.randrange(8)
    elif kind == 1 and len(buf) > 16:  # block overwrite
        pos = rng.randrange(len(buf) - 8)
        buf[pos:pos + 8] = bytes(rng.randrange(256) for _ in range(8))
    elif kind == 2:  # truncate
        buf = buf[:rng.randrange(1, len(buf) + 1)]
    elif kind == 3:  # append garbage
        buf += bytes(rng.randrange(256) for _ in range(rng.randrange(1, 65)))
    elif kind == 4 and len(buf) > 32:  # duplicate a slice
        start = rng.randrange(len(buf) - 16)
        buf[start:start] = buf[start:start + rng.randrange(1, 17)]
    else:  # zero a slice near the tail where tables live
        if buf:
            pos = rng.randrange(len(buf))
            end = min(len(buf), pos + rng.randrange(1, 33))
            buf[pos:end] = b"\x00" * (end - pos)
    return bytes(buf)


def is_crash(code: int) -> bool:
    if code < 0:  # killed by a signal on POSIX / negative NTSTATUS on Windows
        return True
    if code >= NTSTATUS_CRASH_FLOOR:
        return True
    return code > MAX_DOCUMENTED_EXIT


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("cli", type=Path)
    parser.add_argument("corpus", type=Path)
    parser.add_argument("--iterations", type=int, default=100)
    parser.add_argument("--seed", type=int, default=20261211)
    parser.add_argument("--timeout", type=float, default=20.0)
    parser.add_argument("--out", type=Path, default=None,
                        help="keep failing inputs under this directory")
    args = parser.parse_args()

    cli = args.cli.resolve()
    seeds = collect_seeds(args.corpus.resolve())
    if not seeds:
        print(f"FAIL fuzz_smoke: no seeds under {args.corpus}")
        return 1

    rng = random.Random(args.seed)
    scratch = Path(tempfile.mkdtemp(prefix="azfuzz-"))
    failures = 0
    executed = 0
    try:
        for index in range(args.iterations):
            seed = seeds[index % len(seeds)]
            data = mutate(seed.read_bytes(), rng)
            case = scratch / f"case-{index:05d}{seed.suffix}"
            case.write_bytes(data)
            try:
                result = subprocess.run([str(cli), "-t", "-q", str(case)],
                                        capture_output=True, timeout=args.timeout)
                code = result.returncode
            except subprocess.TimeoutExpired:
                print(f"FAIL fuzz_smoke: timeout on {seed.name} iteration {index}")
                failures += 1
                if args.out:
                    args.out.mkdir(parents=True, exist_ok=True)
                    shutil.copy2(case, args.out / case.name)
                continue
            executed += 1
            if is_crash(code):
                print(f"FAIL fuzz_smoke: crash exit={code} seed={seed.name} "
                      f"iteration={index} input={case}")
                failures += 1
                if args.out:
                    args.out.mkdir(parents=True, exist_ok=True)
                    shutil.copy2(case, args.out / case.name)
    finally:
        shutil.rmtree(scratch, ignore_errors=True)

    if failures:
        print(f"FAIL fuzz_smoke: {failures} crash/timeout case(s) out of {executed}")
        return 1
    print(f"PASS fuzz_smoke: {executed} mutation(s) over {len(seeds)} seed(s), "
          "no crash, no hang, exit codes within 0..20")
    return 0


if __name__ == "__main__":
    sys.exit(main())
