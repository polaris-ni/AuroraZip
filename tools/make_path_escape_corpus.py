#!/usr/bin/env python3
"""Generate the path-escape corpus consumed by utest_pathsafe (TASK.md T2.2, 05 §3).

The corpus is committed so the gate runs without regenerating it; run this script to
extend or refresh the sample set. Each of the six refusal categories carries at least 50
distinct names, matching SRS 8.4. `accept` rows are positive controls: a strict sanitiser
that rejected everything would fail them.
"""

import sys
from pathlib import Path

HEADER = "category\tname\texpect\tnormalized\n"


def rejection_rows():
    rows = []

    traversal = [
        "..",
        "../",
        "../x",
        "../../x",
        "a/../b",
        "a/../../b",
        "./../x",
        ".//../x",
        "a/..",
        "a/../",
        "a/b/../../c",
        "../a/b/c",
        "..\\x",
        "a\\..\\b",
        "..\\..\\x",
        "a/./../b",
        ".././a",
        "../..",
        "dir/../..",
        "dir/../../x",
    ]
    traversal += [f"dir{i}/../x" for i in range(10)]
    traversal += [f"a/b{i}/../../c" for i in range(10)]
    traversal += [f"../deep{i}/x" for i in range(10)]
    traversal += [f"..\\dir{i}\\x" for i in range(10)]
    traversal += [f"root{i}/.././x" for i in range(10)]
    rows += [("traversal", name) for name in traversal]

    absolute = [
        "/",
        "/etc/passwd",
        "/tmp/x",
        "/a/b/c",
        "//server/share/x",
        "//?/C:/x",
        "//./pipe/x",
        "\\etc\\passwd",
        "\\a\\b",
        "/./x",
        "//./x",
        "/C:/x",
        "/dir/../x",
    ]
    absolute += [f"/abs/path{i}/file.txt" for i in range(20)]
    absolute += [f"/deep/{i}/x" for i in range(20)]
    rows += [("absolute", name) for name in absolute]

    unc = [
        "\\\\server\\share",
        "\\\\server\\share\\file",
        "\\\\server\\share\\dir\\x",
        "//server/share",
        "//server/share/file",
        "\\\\?\\C:\\x",
        "\\\\?\\UNC\\server\\share\\x",
        "\\\\.\\pipe\\name",
        "//?/UNC/server/share/x",
        "//./pipe/name",
        "\\\\localhost\\x",
    ]
    unc += [f"\\\\srv{i}\\share\\file.txt" for i in range(20)]
    unc += [f"//srv{i}/share/x" for i in range(20)]
    rows += [("unc", name) for name in unc]

    drive = [
        "C:\\x",
        "C:/x",
        "C:x",
        "D:\\dir\\x",
        "D:/dir/x",
        "Z:\\",
        "z:/",
        "c:\\dir\\file",
        "C:\\dir\\..\\x",
        "C:/dir/../x",
    ]
    drive += [f"{chr(65 + i % 26)}:\\dir{i}\\file.txt" for i in range(20)]
    drive += [f"{chr(97 + i % 26)}:/dir{i}/file.txt" for i in range(20)]
    rows += [("drive", name) for name in drive]

    ads = [
        "file.txt:evil",
        "file.txt:$DATA",
        "file.txt::$DATA:evil",
        "a/b:c",
        "a/b/c:d",
        "dir/file.txt:stream",
        "::$DATA",
        "file:$INDEX_ALLOCATION",
        "file::$INDEX_ALLOCATION",
        "file.txt::$DATA::$DATA",
        "file.txt::$DATA:extra",
    ]
    ads += [f"file{i}.txt:stream{i}" for i in range(20)]
    ads += [f"dir{i}/file.txt:$DATA" for i in range(12)]
    ads += [f"dir{i}/file.txt::$DATA:tail" for i in range(12)]
    rows += [("ads", name) for name in ads]

    link = [
        "..",
        "../x",
        "../../x",
        "/abs",
        "/etc/passwd",
        "//server/share",
        "\\\\server\\share",
        "C:\\x",
        "C:/x",
        "C:x",
        "a/../../b",
        "a/b/../../../c",
        "./../x",
        "..\\x",
        "a\\..\\..\\b",
    ]
    link += [f"../link{i}/target" for i in range(15)]
    link += [f"/abs{i}/target" for i in range(15)]
    link += [f"a/{i}/../../../target" for i in range(10)]
    rows += [("link-target", name) for name in link]
    return rows


def acceptance_rows():
    rows = [
        ("file.txt", "file.txt"),
        ("dir/file.txt", "dir/file.txt"),
        ("dir/sub/file.txt", "dir/sub/file.txt"),
        ("a/./b", "a/b"),
        ("a\\b\\c", "a/b/c"),
        ("./file.txt", "file.txt"),
        ("file.txt::$DATA", "file.txt"),
        ("dir/file.txt::$DATA", "dir/file.txt"),
        ("ünïcode/文件.txt", "ünïcode/文件.txt"),
        ("a b/c d.txt", "a b/c d.txt"),
        ("file", "file"),
        ("dir/", "dir"),
    ]
    rows += [(f"dir{i}/file.txt", f"dir{i}/file.txt") for i in range(10)]
    return rows


def main(output):
    rows = rejection_rows()
    accept = acceptance_rows()
    lines = [HEADER]
    for category, name in rows:
        lines.append(f"{category}\t{name}\treject\n")
    for name, normalized in accept:
        lines.append(f"accept\t{name}\taccept\t{normalized}\n")
    Path(output).write_text("".join(lines), encoding="utf-8", newline="\n")
    counts = {}
    for category, _ in rows:
        counts[category] = counts.get(category, 0) + 1
    print("wrote", output, "reject cases:", sum(counts.values()), counts, "accept:", len(accept))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1] if len(sys.argv) > 1 else "tests/corpus/path_escape_cases.tsv"))
