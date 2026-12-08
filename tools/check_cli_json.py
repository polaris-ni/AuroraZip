#!/usr/bin/env python3
"""FR-CLI-06 schema gate: `-l/-t/-i --json` must emit one valid az.*.v1 document.

The repository has no third-party JSON-Schema package, so this validator implements
exactly the keywords the three CLI schemas use (type/required/additionalProperties/
properties/items/const/enum/minimum). The CLI process is spawned for each action, so
the gate also catches banner or progress text leaking onto stdout.
"""

from __future__ import annotations

import json
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SCHEMAS = ROOT / "codespec" / "schemas"
CORPUS = ROOT / "tests" / "corpus" / "zip_py_5files.zip"


def fail(message: str) -> int:
    print(f"check_cli_json: {message}", file=sys.stderr)
    return 1


def type_matches(value: object, declared: str) -> bool:
    if declared == "object":
        return isinstance(value, dict)
    if declared == "array":
        return isinstance(value, list)
    if declared == "string":
        return isinstance(value, str)
    if declared == "integer":
        return isinstance(value, int) and not isinstance(value, bool)
    if declared == "boolean":
        return isinstance(value, bool)
    return False


def validate(value: object, schema: dict, path: str) -> None:
    if "const" in schema and value != schema["const"]:
        raise ValueError(f"{path}: expected const {schema['const']!r}")
    if "enum" in schema and value not in schema["enum"]:
        raise ValueError(f"{path}: {value!r} outside enum")
    declared = schema.get("type")
    if declared and not type_matches(value, declared):
        raise ValueError(f"{path}: expected {declared}, got {type(value).__name__}")
    if declared == "object":
        for key in schema.get("required", []):
            if key not in value:
                raise ValueError(f"{path}: missing required key {key!r}")
        props = schema.get("properties", {})
        if schema.get("additionalProperties") is False:
            extra = set(value) - set(props)
            if extra:
                raise ValueError(f"{path}: unknown keys {sorted(extra)}")
        for key, child in props.items():
            if key in value:
                validate(value[key], child, f"{path}.{key}")
    elif declared == "array":
        for index, item in enumerate(value):
            validate(item, schema.get("items", {}), f"{path}[{index}]")
    elif declared == "integer" and "minimum" in schema and value < schema["minimum"]:
        raise ValueError(f"{path}: {value} below minimum {schema['minimum']}")


def run(exe: Path, action: str) -> None:
    schema_path = SCHEMAS / f"az.{action}.v1.schema.json"
    schema = json.loads(schema_path.read_text(encoding="utf-8"))
    command = [str(exe), f"-{action[0]}", "--json", str(CORPUS)]
    result = subprocess.run(command, cwd=ROOT, capture_output=True, text=True,
                            encoding="utf-8", errors="replace")
    if result.returncode != 0:
        raise ValueError(f"{action}: exit {result.returncode}: {result.stderr.strip()}")
    lines = result.stdout.splitlines()
    if len(lines) != 1:
        raise ValueError(f"{action}: stdout must be one JSON line, got {len(lines)}: {lines!r}")
    document = json.loads(lines[0])
    expected = f"az.{action}.v1"
    if document.get("schema") != expected:
        raise ValueError(f"{action}: schema id {document.get('schema')!r} != {expected!r}")
    validate(document, schema, action)


def main(argv: list[str]) -> int:
    if len(argv) != 2:
        return fail("usage: check_cli_json.py <aurorazip executable>")
    exe = Path(argv[1])
    if not exe.is_file():
        return fail(f"executable not found: {exe}")
    for action in ("list", "test", "info"):
        try:
            run(exe, action)
        except (OSError, ValueError, json.JSONDecodeError) as error:
            return fail(str(error))
    print("check_cli_json: az.list.v1 / az.test.v1 / az.info.v1 validate")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))
