#!/usr/bin/env python3
"""check_coverage_threshold.py -- Cobertura line-rate gate (TASK.md T8.1).

SRS table 2-3 fixes the coverage scope at `src/core/**` with a 70% floor. The CI
coverage job produces `coverage.xml` through OpenCppCoverage; this gate reads the
report back and fails when the line rate drops under the floor, so coverage is an
enforced release criterion instead of an artifact nobody opens.
"""

import argparse
import sys
import xml.etree.ElementTree as ET
from pathlib import Path

DEFAULT_MIN = 0.70


def line_rate(path: Path) -> float:
    tree = ET.parse(path)
    root = tree.getroot()
    # OpenCppCoverage emits one <class> per function/partial class, so the same
    # source line can appear several times. Count each (file, line) once, taking
    # the maximum hit count; summing raw <line> nodes inflates the denominator.
    seen: dict[tuple[str, int], int] = {}
    for cls in root.iter("class"):
        filename = cls.get("filename", "")
        for line in cls.iter("line"):
            number = line.get("number")
            if number is None:
                continue
            key = (filename, int(number))
            hits = int(line.get("hits", "0"))
            seen[key] = max(seen.get(key, 0), hits)
    total = len(seen)
    if total == 0:
        # 空报告（模块没被选中 / PDB 缺失）line-rate 常写成 1，绝不能当成 100%。
        raise ValueError("report contains no <line> elements (empty instrumentation)")
    hit = sum(1 for hits in seen.values() if hits > 0)
    return hit / total


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("report", type=Path, help="Cobertura coverage.xml")
    parser.add_argument("--min", type=float, default=DEFAULT_MIN,
                        help=f"minimum line rate (default {DEFAULT_MIN:.2f})")
    args = parser.parse_args()

    if not args.report.is_file():
        print(f"FAIL check_coverage_threshold: {args.report} is missing")
        return 1
    try:
        rate = line_rate(args.report)
    except (ET.ParseError, ValueError) as exc:
        print(f"FAIL check_coverage_threshold: cannot read {args.report}: {exc}")
        return 1

    status = "PASS" if rate >= args.min else "FAIL"
    print(f"{status} check_coverage_threshold: line rate {rate:.1%} "
          f"(floor {args.min:.0%}) on src/core/**")
    return 0 if status == "PASS" else 1


if __name__ == "__main__":
    sys.exit(main())
