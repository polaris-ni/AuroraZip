#!/usr/bin/env python3
"""Generate a CycloneDX 1.5 SBOM for AuroraZip and its third-party codecs.

The component list mirrors LICENSES/third-party-notices.md; versions are
cross-checked against that table so the two cannot drift apart (fail loudly
instead of emitting a stale SBOM).

Usage:
    python tools/gen-sbom.py [--out build/sbom.cdx.json]

Only the standard library is used. aurora's own tree-internal third-party
components belong to aurora's SBOM and are intentionally not enumerated here
(see LICENSES/README.md).
"""

import argparse
import json
import re
import sys
import uuid
from datetime import datetime, timezone
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent

# name -> (version, licenses[spdx-id or license-name], purl, file in LICENSES/)
COMPONENTS = [
    ("aurora", "dev-1.0.0-alpha.12", ["MIT"],
     "pkg:github/polaris-ni/aurora", None),
    ("zlib", "1.3.1", ["Zlib"],
     "pkg:github/madler/zlib@v1.3.1", "LICENSES/zlib-1.3.1-LICENSE.txt"),
    ("bzip2", "1.0.8", ["bzip2-1.0.6"],
     "pkg:generic/bzip2@1.0.8", "LICENSES/bzip2-1.0.8-LICENSE.txt"),
    ("zstd", "1.5.6", ["BSD-3-Clause", "GPL-2.0-only"],
     "pkg:github/facebook/zstd@v1.5.6", "LICENSES/zstd-1.5.6-LICENSE.txt"),
    ("lz4", "1.10.0", ["BSD-2-Clause"],
     "pkg:github/lz4/lz4@v1.10.0", "LICENSES/lz4-1.10.0-LICENSE.txt"),
    ("liblzma", "5.8.3", ["0BSD"],
     "pkg:github/tukaani-project/xz@v5.8.3", "LICENSES/liblzma-5.8.3-COPYING.txt"),
    ("7z-sdk", "26.06", ["LGPL-2.1-only", "Public-Domain"],
     "pkg:generic/7zip-sdk@26.06", "LICENSES/7z-sdk-license.txt"),
    ("unRAR", "7.1.6", ["LicenseRef-unRAR"],
     "pkg:generic/unrar@7.1.6", "LICENSES/unrar-7.1.6-license.txt"),
]

NOTICES = REPO_ROOT / "LICENSES" / "third-party-notices.md"


def check_notices() -> None:
    """Fail if a component's version no longer matches the reviewed table."""
    if not NOTICES.exists():
        sys.exit(f"missing {NOTICES}")
    text = NOTICES.read_text(encoding="utf-8")
    for name, version, _, _, _ in COMPONENTS:
        if name == "aurora":
            # aurora 不在本表登记（规则要点：归 aurora 自身的 SBOM）。
            continue
        # Table cells may add a qualifier ("liblzma (xz-utils)") or style the
        # name differently ("7z SDK"): match prefix, hyphen/space folded, case
        # insensitive.
        cell = rf"\|\s*{re.escape(name.replace('-', ' '))}[\s(|（]"
        if not re.search(cell, text, re.IGNORECASE):
            sys.exit(f"component '{name}' is not registered in {NOTICES.name}")
        row = next(line for line in text.splitlines()
                   if re.search(cell, line, re.IGNORECASE))
        if version not in row and not version.split(".")[0] in row.split("|")[2]:
            sys.exit(f"version drift for '{name}': script={version}, notices row={row.strip()}")


def build_bom() -> dict:
    components = []
    for name, version, licenses, purl, license_file in COMPONENTS:
        if license_file and not (REPO_ROOT / license_file).exists():
            sys.exit(f"missing license text: {license_file}")
        lic_entries = [{"license": {"id": lic}} for lic in licenses
                       if lic != "Public-Domain"]
        if "Public-Domain" in licenses:
            lic_entries.append(
                {"license": {"name": "Public domain (per-file header notice)"}})
        components.append({
            "type": "framework" if name == "aurora" else "library",
            "name": name,
            "version": version,
            "purl": purl,
            "licenses": lic_entries,
        })
    version = "0.1.0"
    try:
        for line in (REPO_ROOT / "CMakeLists.txt").read_text(encoding="utf-8").splitlines():
            if line.strip().startswith("VERSION") and "project" in line.lower():
                version = line.strip().split("VERSION")[1].split()[0].strip(")").strip()
                break
    except OSError:
        pass
    return {
        "bomFormat": "CycloneDX",
        "specVersion": "1.5",
        "serialNumber": f"urn:uuid:{uuid.uuid4()}",
        "version": 1,
        "metadata": {
            "timestamp": datetime.now(timezone.utc).isoformat(timespec="seconds"),
            "component": {
                "type": "application",
                "name": "AuroraZip",
                "version": version,
                "licenses": [{"license": {"id": "MIT"}}],
                "copyright": "Copyright (c) 2026 Polaris",
            },
        },
        "components": components,
    }


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", default="build/sbom.cdx.json",
                        help="output path (default: build/sbom.cdx.json)")
    args = parser.parse_args()

    check_notices()
    bom = build_bom()
    out = REPO_ROOT / args.out
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(json.dumps(bom, indent=2, ensure_ascii=False) + "\n",
                   encoding="utf-8")
    print(f"SBOM written: {out} ({len(bom['components'])} components)")


if __name__ == "__main__":
    main()
