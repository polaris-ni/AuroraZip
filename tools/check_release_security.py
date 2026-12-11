#!/usr/bin/env python3
"""check_release_security.py -- SRS 8.5 security walkthrough, executable form.

Every row of `codespec/security-walkthrough.md` names an evidence anchor in the
tree (a file plus a symbol/regex that proves the control is still there). This
gate re-checks those anchors, the path-escape corpus size, and the SBOM
component list, so a refactor that quietly removes a control fails the release
gate instead of only invalidating a document.
"""

import argparse
import json
import re
import subprocess
import sys
from pathlib import Path

# (row id, evidence file, regex that must match, human description)
ANCHORS = [
    ("S1", "src/core/fs/sanitize.cpp", r"sanitize_path",
     "write paths funnel through sanitize_path()"),
    ("S2", "src/core/fs/sanitize.cpp", r"link_target_escapes",
     "symlink/hardlink targets are judged by one predicate"),
    ("S3", "include/az/crypto/password.h", r"class\s+SecureBuffer",
     "passwords live in SecureBuffer only"),
    ("S4", "include/az/logger.h", r"SecureBuffer.*=\s*delete|=\s*delete.*SecureBuffer",
     "logger refuses SecureBuffer by type"),
    ("S5", "src/core/format/registry.cpp", r"register_writer",
     "writer registration is the single writer entry"),
    ("S6", "src/core/format/registry.cpp", r"can_create",
     "formats without can_create cannot register a writer (RAR/ZipCrypto)"),
    ("S7", "src/core/io/tempdir.cpp", r"wipe_file|wipe_on_destroy",
     "temporary plaintext is wiped on destroy"),
    ("S8", "src/core/codec/codec.cpp", r"crc32_continue",
     "entry CRC is verified while streaming"),
    ("S9", "tools/gen-sbom.py", r"COMPONENTS",
     "SBOM component table is maintained in-tree"),
    ("S10", "tools/check_path_security.py", r"path_escape_cases",
     "path-escape corpus gate is wired"),
    ("S11", "tests/utest_secure.cpp", r"static_assert",
     "password egress exclusions are compile-time checked"),
    ("S12", "codespec/specification/05-security.md", r"SecureBuffer",
     "security design document still describes the control"),
    ("S16", "tools/check_codepage_interop.py", r"codepage",
     "code-page sample regression gate is wired"),
]

SBOM_MIN_COMPONENTS = 7
PATH_CORPUS_MIN_ROWS = 300
PATH_CORPUS_MIN_PER_CLASS = 50


def check_anchor(root: Path, row):
    row_id, rel, pattern, detail = row
    path = root / rel
    if not path.is_file():
        return row_id, "FAIL", f"{rel} is missing ({detail})"
    text = path.read_text(encoding="utf-8", errors="replace")
    if not re.search(pattern, text):
        return row_id, "FAIL", f"{rel} no longer matches /{pattern}/ ({detail})"
    return row_id, "PASS", detail


def check_path_corpus(root: Path):
    corpus = root / "tests/corpus/path_escape_cases.tsv"
    if not corpus.is_file():
        return "S13", "FAIL", "tests/corpus/path_escape_cases.tsv is missing"
    lines = [line for line in corpus.read_text(encoding="utf-8").splitlines()
             if line.strip() and not line.startswith("#")]
    header = lines[0].split("\t") if lines else []
    body = lines[1:] if "expect" in header else lines
    category_at = header.index("category") if "category" in header else 0
    expect_at = header.index("expect") if "expect" in header else 2
    reject = []
    classes = {}
    for line in body:
        parts = line.split("\t")
        if len(parts) <= max(category_at, expect_at):
            continue
        if parts[expect_at].strip() != "reject":
            continue
        reject.append(line)
        classes[parts[category_at]] = classes.get(parts[category_at], 0) + 1
    if len(reject) < PATH_CORPUS_MIN_ROWS:
        return "S13", "FAIL", f"only {len(reject)} reject cases (< {PATH_CORPUS_MIN_ROWS})"
    thin = {name: count for name, count in classes.items()
            if count < PATH_CORPUS_MIN_PER_CLASS}
    if thin:
        return "S13", "FAIL", f"classes under {PATH_CORPUS_MIN_PER_CLASS}: {thin}"
    return "S13", "PASS", f"{len(reject)} reject cases across {len(classes)} classes"


def check_sbom(root: Path):
    script = root / "tools/gen-sbom.py"
    if not script.is_file():
        return "S14", "FAIL", "tools/gen-sbom.py is missing"
    out = root / "build" / "security-walkthrough-sbom.json"
    out.parent.mkdir(parents=True, exist_ok=True)
    result = subprocess.run([sys.executable, str(script), "--out", str(out)],
                            capture_output=True, text=True)
    if result.returncode != 0:
        return "S14", "FAIL", f"gen-sbom failed: {(result.stderr or result.stdout).strip()[:160]}"
    data = json.loads(out.read_text(encoding="utf-8"))
    components = data.get("components", [])
    names = {component.get("name") for component in components}
    required = {"7z-sdk", "zlib", "zstd", "lz4", "bzip2", "unRAR"}
    missing = required - names
    if missing:
        return "S14", "FAIL", f"SBOM missing components: {sorted(missing)}"
    if len(components) < SBOM_MIN_COMPONENTS:
        return "S14", "FAIL", f"only {len(components)} components (< {SBOM_MIN_COMPONENTS})"
    return "S14", "PASS", f"{len(components)} components incl. {len(required)} required"


def check_walkthrough(root: Path):
    doc = root / "codespec/security-walkthrough.md"
    if not doc.is_file():
        return "S15", "FAIL", "codespec/security-walkthrough.md is missing"
    text = doc.read_text(encoding="utf-8")
    missing = [row_id for row_id in [f"S{i}" for i in range(1, 15)] + ["S16"]
               if f"| {row_id} |" not in text]
    if missing:
        return "S15", "FAIL", f"walkthrough table lost rows: {missing}"
    return "S15", "PASS", "walkthrough rows S1-S14, S16 present"


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--root", type=Path,
                        default=Path(__file__).resolve().parent.parent)
    args = parser.parse_args()
    root = args.root.resolve()

    rows = [check_anchor(root, row) for row in ANCHORS]
    rows.append(check_path_corpus(root))
    rows.append(check_sbom(root))
    rows.append(check_walkthrough(root))

    failed = 0
    for row_id, status, detail in rows:
        print(f"{status:4} {row_id:4} {detail}")
        failed += status == "FAIL"
    if failed:
        print(f"FAIL check_release_security: {failed} control(s) not evidenced")
        return 1
    print(f"PASS check_release_security: {len(rows)} controls evidenced")
    return 0


if __name__ == "__main__":
    sys.exit(main())
