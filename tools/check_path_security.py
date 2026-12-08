#!/usr/bin/env python3
"""check_path_security.py -- coverage gate for the path-escape corpus (T2.2, 05 §3).

`utest_pathsafe` proves every committed sample is refused by `az::fs::sanitize_path`.
This gate proves the sample set itself still meets SRS 8.4: at least 50 distinct names
in each refusal class (traversal, absolute, UNC, drive-letter, ADS, link escapes) and a
non-empty positive control set, so shrinking the corpus cannot silently weaken the
red test. It also re-applies a reference policy to catch rows that were pasted into the
wrong category.
"""

import sys
from pathlib import Path

CATEGORIES = {"traversal", "absolute", "unc", "drive", "ads", "link-target"}
MIN_PER_CATEGORY = 50


def reference_reject(category, name):
    text = name.replace("\\", "/")
    if text.startswith("/"):
        return True
    if len(text) >= 2 and text[1] == ":" and text[0].isalpha():
        return True
    parts = [part for part in text.split("/") if part not in ("", ".")]
    if any(part == ".." for part in parts):
        return True
    for part in parts:
        if ":" in part:
            if part.endswith("::$DATA") and part.count(":") == 2 and len(part) > len("::$DATA"):
                continue
            return True
    return False


def main(path):
    rows = []
    for line in Path(path).read_text(encoding="utf-8").splitlines():
        if not line or line.startswith("category\t"):
            continue
        fields = line.split("\t")
        if len(fields) < 3:
            raise SystemExit(f"FAIL check_path_security: malformed row {line!r}")
        rows.append(fields)

    counts = {}
    names = {}
    for category, name, expectation, *_ in rows:
        if expectation == "reject":
            counts[category] = counts.get(category, 0) + 1
            names.setdefault(category, set()).add(name)

    missing = CATEGORIES - counts.keys()
    if missing:
        raise SystemExit(f"FAIL check_path_security: missing categories {sorted(missing)}")
    for category in sorted(CATEGORIES):
        if counts[category] < MIN_PER_CATEGORY:
            raise SystemExit(
                f"FAIL check_path_security: {category} has {counts[category]} rows, need {MIN_PER_CATEGORY}"
            )
        if len(names[category]) != counts[category]:
            raise SystemExit(f"FAIL check_path_security: duplicate {category} samples")

    rejects = sum(counts.values())
    accepts = sum(1 for row in rows if row[2] == "accept")
    if accepts == 0:
        raise SystemExit("FAIL check_path_security: no positive controls")

    for category, name, expectation, *_ in rows:
        if expectation != "reject" or category == "link-target":
            continue
        if not reference_reject(category, name):
            raise SystemExit(f"FAIL check_path_security: {category} row is not an escape: {name!r}")

    print(
        "check_path_security: "
        f"{rejects} refusal samples ({', '.join(f'{c}={counts[c]}' for c in sorted(CATEGORIES))}), "
        f"{accepts} positive controls"
    )
    return 0


if __name__ == "__main__":
    target = sys.argv[1] if len(sys.argv) > 1 else "tests/corpus/path_escape_cases.tsv"
    sys.exit(main(target))
