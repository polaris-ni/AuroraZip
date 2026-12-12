#!/usr/bin/env python3
"""Freeze gate for the az.jobspec v1/v2 contracts (TASK.md T3.2/T9.2).

Checks that the machine-readable schemas, the canonical writer and the strict
reader agree on the same key set, order and JSON types. This is a structural
gate, not a JSON-Schema validator: it keeps the hand-maintained lists from
drifting apart, while `utest_jobspec` exercises the parser behaviour.
"""

from __future__ import annotations

import json
import re
import sys
from pathlib import Path

EXPECTED_TYPES = {
    "str": "string",
    "int": "integer",
    "bool": "boolean",
    "str_array": "array",
}


def fail(message: str) -> int:
    print(f"check_jobspec_schema: {message}", file=sys.stderr)
    return 1


def main() -> int:
    root = Path(__file__).resolve().parents[1]
    schema_paths = [
        (root / "codespec" / "schemas" / "az.jobspec.v1.schema.json", "kJobspecSchema"),
        (root / "codespec" / "schemas" / "az.jobspec.v2.schema.json", "kJobspecSchemaV2"),
    ]
    source_path = root / "src" / "core" / "jobspec.cpp"
    version_path = root / "include" / "az" / "version.h"

    source = source_path.read_text(encoding="utf-8")
    writer = re.search(r"auto JobSpec::to_json\(\) const -> std::string \{(?P<body>.*?)^\}", source, re.S | re.M)
    if not writer:
        return fail("cannot locate JobSpec::to_json()")
    body = writer.group("body")
    writer_rows = re.findall(
        r'append_(str_array|str|int|bool)\(out, first, "([^"]+)"', body
    )
    writer_keys = [key for _, key in writer_rows]
    if len(writer_keys) != len(set(writer_keys)):
        return fail("to_json() writes a key more than once")

    known = re.search(r"static const std::vector<std::string> kKnown = \{(?P<body>.*?)\};", source, re.S)
    if not known:
        return fail("cannot locate the reader's kKnown table")
    reader_keys = re.findall(r'"([^"]+)"', known.group("body"))

    version = version_path.read_text(encoding="utf-8")
    action_sets: list[set[str]] = []
    for schema_path, version_name in schema_paths:
        try:
            schema = json.loads(schema_path.read_text(encoding="utf-8"))
        except (OSError, json.JSONDecodeError) as error:
            return fail(f"cannot read {schema_path.name}: {error}")
        if schema.get("$schema") != "https://json-schema.org/draft/2020-12/schema":
            return fail(f"{schema_path.name}: schema must declare draft 2020-12")
        if schema.get("type") != "object":
            return fail(f"{schema_path.name}: schema root must be an object")
        if schema.get("additionalProperties") is not False:
            return fail(f"{schema_path.name}: schema must reject unknown keys (additionalProperties: false)")
        props = schema.get("properties")
        if not isinstance(props, dict):
            return fail(f"{schema_path.name}: schema has no properties object")
        if set(schema.get("required", [])) != {"schema", "action"}:
            return fail(f"{schema_path.name}: required keys must be exactly schema and action")
        if "password" in props:
            return fail(f"{schema_path.name}: password must never be part of the schema")

        schema_id = props.get("schema", {}).get("const")
        match = re.search(rf'{version_name}\s*=\s*"([^"]+)"', version)
        if not match or match.group(1) != schema_id:
            return fail(f"{version_name} and {schema_path.name} disagree")

        if writer_keys != list(props.keys()):
            missing = [key for key in props if key not in writer_keys]
            extra = [key for key in writer_keys if key not in props]
            return fail(f"{schema_path.name}: to_json() and schema key order disagree (missing={missing}, extra={extra})")

        for helper, key in writer_rows:
            declared = props[key].get("type")
            expected = EXPECTED_TYPES[helper]
            if declared is not None and declared != expected:
                return fail(f'{schema_path.name}: key "{key}" is written by {helper} but the schema says {declared}')

        if set(reader_keys) != set(props):
            missing = [key for key in props if key not in reader_keys]
            extra = [key for key in reader_keys if key not in props]
            return fail(f"{schema_path.name}: reader and schema key sets disagree (missing={missing}, extra={extra})")
        action_sets.append(set(props.get("action", {}).get("enum", [])))

    if len(action_sets) != 2 or action_sets[1] != action_sets[0] | {"convert", "merge"}:
        return fail("v2 actions must be exactly v1 actions plus convert/merge")

    print(f"check_jobspec_schema: {len(writer_keys)} keys agree across v1/v2 schemas, writer and reader")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
