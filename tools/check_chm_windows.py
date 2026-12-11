"""Compare the aurorazip CHM extraction with `hh.exe -decompile` for every help file on
this machine. hh.exe is the platform's own CHM decompiler, so it is an independent oracle
for both the directory walk and the LZX content stream (Huffman, aligned blocks, resets).
"""

import os
import pathlib
import shutil
import subprocess
import sys
import tempfile

EXE = r"D:\Projects\CLionProjects\aurora-zip\build\vs-x64-local\Release\aurorazip.exe"
SAMPLES = [
    r"C:\Windows\Help\mui\0409\msdasc.chm",
    r"C:\Windows\Help\mui\0409\mmc.CHM",
    r"C:\Windows\Help\mui\0409\cliconf.chm",
    r"C:\Windows\Help\mui\0409\msorcl32.chm",
    r"C:\Windows\Help\mui\0409\odbcinst.chm",
]


def hh_tree(chm: str, target: pathlib.Path) -> dict:
    target.mkdir(parents=True, exist_ok=True)
    subprocess.run([os.path.join(os.environ["WINDIR"], "hh.exe"), "-decompile", str(target), chm],
                   capture_output=True)
    # hh.exe copies into a subdirectory named after the help file; strip it so the keys
    # are the archive-relative paths the CHM directory store holds.
    stem = pathlib.Path(chm).stem.lower()
    out = {}
    for path in target.rglob("*"):
        if path.is_file():
            parts = path.relative_to(target).parts
            if len(parts) > 1 and parts[0].lower() == stem:
                parts = parts[1:]
            out["/".join(parts)] = path.read_bytes()
    return out


def main() -> int:
    problems = 0
    for chm in SAMPLES:
        if not os.path.exists(chm):
            print(f"SKIP {chm}: not present")
            continue
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            ours = root / "ours"
            ours.mkdir()
            proc = subprocess.run([EXE, "-x", chm, "-o", str(ours)], capture_output=True, text=True)
            if proc.returncode != 0:
                print(f"FAIL {os.path.basename(chm)}: extract exited {proc.returncode}: "
                      f"{(proc.stderr or proc.stdout).strip()[:400]}")
                problems += 1
                continue
            reference = hh_tree(chm, root / "hh")
            stem = pathlib.Path(chm).stem.lower()
            got = {}
            for path in ours.rglob("*"):
                if path.is_file():
                    parts = path.relative_to(ours).parts
                    if len(parts) > 1 and parts[0].lower() == stem:
                        parts = parts[1:]
                    got["/".join(parts)] = path.read_bytes()
            checked = 0
            for name, payload in reference.items():
                if name not in got:
                    print(f"FAIL {os.path.basename(chm)}: {name} missing from our extraction")
                    problems += 1
                    break
                if got[name] != payload:
                    print(f"FAIL {os.path.basename(chm)}: {name} differs ({len(payload)} vs {len(got[name])} bytes)")
                    problems += 1
                    break
                checked += 1
            else:
                extra = sorted(set(got) - set(reference))
                print(f"ok {os.path.basename(chm)}: {checked} files match hh.exe; "
                      f"{len(extra)} metadata entries extra ({', '.join(extra[:4])}...)")
    if problems:
        print(f"{problems} chm interop problem(s)")
        return 1
    print("all chm samples decode byte-identically to hh.exe")
    return 0


if __name__ == "__main__":
    sys.exit(main())
