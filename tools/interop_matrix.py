#!/usr/bin/env python3
"""interop_matrix.py -- FR-FMT / SRS 8.2 cross-implementation matrix.

Runs every external archive tool found on this machine against the AuroraZip
CLI in both directions and prints one row per (format, tool, direction):

  ours->theirs  AuroraZip creates, the external tool tests and extracts.
  theirs->ours  the external tool creates, AuroraZip tests and extracts.

Payloads are compared byte-for-byte from the extracted trees. A tool that is
not installed downgrades its rows to SKIP (never a silent pass); a tool that is
installed and disagrees fails the gate. The matrix is also written as JSON so a
release checklist can archive it.
"""

import argparse
import json
import os
import shutil
import subprocess
import sys
import tempfile
import zipfile
from pathlib import Path

SAMPLE = {
    "alpha.txt": b"AuroraZip interop line. " * 500,
    "sub/beta.bin": bytes(range(256)) * 40,
    "sub/deep/gamma.txt": b"gamma payload 0123456789\n" * 200,
    "empty.txt": b"",
    "unicode-\u4e2d\u6587.txt": "AuroraZip \u4e2d\u6587\u6837\u672c\n".encode("utf-8") * 20,
}

OUR_FORMATS = {"zip": "zip", "7z": "7z", "tar": "tar"}


def find_tools():
    """Locate external archivers; returns {name: path} for the installed ones."""
    tools = {}
    for name in ("7z", "7za"):
        path = shutil.which(name)
        if path:
            tools["7zip"] = path
            break
    else:
        for candidate in (r"C:\Program Files\7-Zip\7z.exe",
                          r"C:\Program Files (x86)\7-Zip\7z.exe"):
            if Path(candidate).is_file():
                tools["7zip"] = candidate
                break
    for exe, key in ((r"C:\Program Files\WinRAR\Rar.exe", "rar"),
                     (r"C:\Program Files\WinRAR\WinRAR.exe", "winrar"),
                     (r"C:\Program Files\WinRAR\UnRAR.exe", "unrar")):
        if Path(exe).is_file():
            tools[key] = exe
    for exe, key in ((r"C:\Program Files\Bandizip\bz.exe", "bandizip"),
                     (r"C:\Program Files\Bandizip\Bandizip.exe", "bandizip-gui")):
        if Path(exe).is_file():
            tools[key] = exe
    return tools


def write_sample(root: Path):
    for name, payload in SAMPLE.items():
        target = root / name
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(payload)


def run(cmd, timeout=180, cwd=None):
    return subprocess.run(cmd, capture_output=True, text=True, timeout=timeout,
                          cwd=str(cwd) if cwd else None)


def extract_ok(cli, archive, out_dir):
    """AuroraZip extract; returns (ok, detail)."""
    result = run([cli, "-x", "-n", "-o", str(out_dir), str(archive)])
    return result.returncode == 0, (result.stderr or result.stdout).strip()


def test_cli(cli, archive):
    result = run([cli, "-t", "-n", str(archive)])
    return result.returncode == 0, (result.stderr or result.stdout).strip()


def compare_trees(left: Path, right: Path):
    """Return mismatch description or None when both trees hold identical bytes."""
    def snapshot(root: Path):
        files = {}
        for path in root.rglob("*"):
            if path.is_file():
                files[path.relative_to(root).as_posix()] = path.read_bytes()
        return files

    a, b = snapshot(left), snapshot(right)
    if a.keys() != b.keys():
        return f"entries differ: only-left={sorted(set(a) - set(b))} only-right={sorted(set(b) - set(a))}"
    for name in a:
        if a[name] != b[name]:
            return f"payload differs: {name}"
    return None


def payload_root(root: Path) -> Path:
    """Descend through wrapper folders an archiver added around the payload."""
    current = root
    while True:
        entries = [entry for entry in current.iterdir()]
        files = [entry for entry in entries if entry.is_file()]
        dirs = [entry for entry in entries if entry.is_dir()]
        if files or len(dirs) != 1:
            return current
        current = dirs[0]


def external_extract(tool_name, tool, archive, out_dir):
    if tool_name == "7zip":
        return run([tool, "x", "-y", f"-o{out_dir}", str(archive)])
    if tool_name == "rar":
        return run([tool, "x", "-y", str(archive), str(out_dir) + os.sep])
    if tool_name == "winrar":
        return run([tool, "x", "-ibck", "-y", str(archive), str(out_dir) + os.sep])
    if tool_name == "unrar":
        return run([tool, "x", "-y", str(archive), str(out_dir) + os.sep])
    if tool_name == "bandizip":
        return run([tool, "x", "-y", "-o:" + str(out_dir), str(archive)])
    return None


def external_test(tool_name, tool, archive):
    if tool_name == "7zip":
        return run([tool, "t", str(archive)])
    if tool_name == "rar":
        return run([tool, "t", str(archive)])
    if tool_name == "winrar":
        return run([tool, "t", "-ibck", str(archive)])
    if tool_name == "unrar":
        return run([tool, "t", str(archive)])
    if tool_name == "bandizip":
        return run([tool, "t", str(archive)])
    return None


def external_create(tool_name, tool, fmt, source: Path, archive: Path):
    if tool_name == "7zip":
        return run([tool, "a", "-t" + fmt, str(archive), str(source / "*")])
    if tool_name == "rar":
        kind = "rar" if fmt in ("rar", "rar5") else "zip"
        extra = [] if kind == "rar" else ["-afzip"]
        return run([tool, "a"] + extra + ["-r", "-ibck", "-y", str(archive),
                                          str(source / "*")])
    if tool_name == "winrar":
        kind = "-afrar" if fmt in ("rar", "rar5") else "-afzip"
        return run([tool, "a", kind, "-r", "-ibck", "-y", str(archive),
                    str(source / "*")])
    if tool_name == "bandizip":
        # bz archives paths relative to its working directory and has no
        # output-directory switch: run inside the sample tree, name the archive.
        return run([tool, "c", "-r", "-aoa", str(archive), "*"], cwd=source)
    return None


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("cli", type=Path, help="aurorazip executable")
    parser.add_argument("workdir", type=Path, help="scratch directory")
    parser.add_argument("--json", type=Path, default=None)
    parser.add_argument("--keep", action="store_true")
    args = parser.parse_args()

    cli = args.cli.resolve()
    if not cli.is_file():
        print(f"FAIL interop_matrix: CLI not found at {cli}")
        return 1
    work = args.workdir.resolve()
    if work.exists():
        shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True)

    source = work / "source"
    write_sample(source)

    tools = find_tools()
    rows = []

    def record(fmt, tool, direction, status, detail=""):
        rows.append({"format": fmt, "tool": tool, "direction": direction,
                     "status": status, "detail": detail})
        print(f"{status:4} {fmt:4} {tool:12} {direction:10} {detail}")

    # Our writer stores the input directory itself as the archive root
    # (`source/alpha.txt`). The payload baseline is therefore one level down,
    # and every external extraction is compared against it.
    baseline = work / "baseline"
    baseline.mkdir()
    baseline_payload = source

    for fmt in OUR_FORMATS:
        archive = work / f"ours.{fmt}"
        created = run([cli, "-a", "-n", "-r", "-f", fmt, str(archive), str(source)])
        if created.returncode != 0:
            record(fmt, "aurorazip", "create", "FAIL",
                   (created.stderr or created.stdout).strip())
            continue
        if fmt == "zip":
            # Pure-python third implementation acts as the always-present baseline.
            with zipfile.ZipFile(archive) as zf:
                zf.extractall(baseline)
            baseline_payload = payload_root(baseline)
            mismatch = compare_trees(source, baseline_payload)
            record(fmt, "python-zipfile", "ours->theirs",
                   "FAIL" if mismatch else "PASS",
                   mismatch or "entries+payload ok")
            baseline = baseline_payload

        for tool_name, tool in tools.items():
            test = external_test(tool_name, tool, archive)
            if test is None:
                continue
            if test.returncode != 0:
                record(fmt, tool_name, "ours->theirs", "FAIL",
                       (test.stderr or test.stdout).strip()[:200])
                continue
            out = work / f"x-{tool_name}-{fmt}"
            ext = external_extract(tool_name, tool, archive, out)
            if ext is None or ext.returncode != 0:
                record(fmt, tool_name, "ours->theirs", "FAIL",
                       (ext.stderr or ext.stdout).strip()[:200] if ext else "no extractor")
                continue
            mismatch = compare_trees(baseline_payload, payload_root(out))
            record(fmt, tool_name, "ours->theirs", "FAIL" if mismatch else "PASS",
                   mismatch or "test+extract payload identical")

    # Reverse direction: external tools create, we read.
    reverse_formats = {"7zip": ["zip", "7z", "tar", "gz", "bz2", "xz"],
                       "rar": ["zip", "rar"],
                       "winrar": ["zip", "rar"],
                       "bandizip": ["zip", "7z", "tar"]}
    for tool_name, fmts in reverse_formats.items():
        tool = tools.get(tool_name)
        if tool is None:
            for fmt in fmts:
                record(fmt, tool_name, "theirs->ours", "SKIP", "tool not installed")
            continue
        for fmt in fmts:
            archive = work / f"theirs-{tool_name}.{fmt}"
            made = external_create(tool_name, tool, fmt, source, archive)
            if made is None or made.returncode != 0 or not archive.is_file():
                record(fmt, tool_name, "theirs->ours", "FAIL",
                       (made.stderr or made.stdout).strip()[:200] if made else "no creator")
                continue
            ok, detail = test_cli(cli, archive)
            if not ok:
                record(fmt, tool_name, "theirs->ours", "FAIL", "test: " + detail[:160])
                continue
            out = work / f"ours-{tool_name}-{fmt}"
            ok, detail = extract_ok(cli, archive, out)
            if not ok:
                record(fmt, tool_name, "theirs->ours", "FAIL", "extract: " + detail[:160])
                continue
            # Both Bandizip and AuroraZip may wrap the input set in a folder
            # named after the archive; compare below any single wrapper.
            mismatch = compare_trees(source, payload_root(out))
            record(fmt, tool_name, "theirs->ours", "FAIL" if mismatch else "PASS",
                   mismatch or "test+extract payload identical")

    if not any(row["direction"] == "ours->theirs" and row["tool"] != "python-zipfile"
               for row in rows):
        print("SKIP interop_matrix: no external archiver installed "
              "(7-Zip / WinRAR / Bandizip); only the python-zipfile baseline ran")

    if args.json:
        args.json.write_text(json.dumps({"rows": rows}, indent=2), encoding="utf-8")
    if not args.keep:
        shutil.rmtree(work, ignore_errors=True)

    failed = [row for row in rows if row["status"] == "FAIL"]
    if failed:
        print(f"FAIL interop_matrix: {len(failed)} failing case(s)")
        return 1
    print(f"PASS interop_matrix: {len(rows)} case(s), "
          f"{sum(1 for r in rows if r['status'] == 'PASS')} passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
