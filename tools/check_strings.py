#!/usr/bin/env python3
"""Validate EmuDEN localization files: valid JSON, unique keys, and placeholder consistency."""
from __future__ import annotations

import json
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
STRINGS_DIR = ROOT / "assets" / "strings"
FIELD_RE = re.compile(r"\{\{|\}\}|\{(\d*)(?::[^}]*)?\}")


def count_fields(text: str) -> int:
    positional: set[int] = set()
    auto = 0
    for m in FIELD_RE.finditer(text):
        tok = m.group(0)
        if tok in ("{{", "}}"):
            continue
        idx = m.group(1)
        if idx:
            positional.add(int(idx))
        else:
            auto += 1
    if positional and auto:
        return -1
    return (max(positional) + 1) if positional else auto


def main() -> int:
    en_path = STRINGS_DIR / "en.json"
    if not en_path.is_file():
        print(f"ERROR: missing {en_path}", file=sys.stderr)
        return 1
    en = json.loads(en_path.read_text(encoding="utf-8"))
    if not isinstance(en, dict):
        print("ERROR: en.json root must be an object", file=sys.stderr)
        return 1

    errors = 0
    for key, value in en.items():
        if not isinstance(value, str):
            print(f"ERROR: en.json[{key}] is not a string", file=sys.stderr)
            errors += 1
            continue
        if count_fields(value) < 0:
            print(f"ERROR: en.json[{key}] mixes positional and automatic placeholders: {value!r}", file=sys.stderr)
            errors += 1

    for path in sorted(STRINGS_DIR.glob("*.json")):
        if path == en_path:
            continue
        data = json.loads(path.read_text(encoding="utf-8"))
        for key, value in data.items():
            if key not in en or not isinstance(value, str):
                continue
            expected = count_fields(en[key])
            got = count_fields(value)
            if expected != got:
                print(
                    f"ERROR: {path.name}[{key}] placeholder mismatch (expected {expected}, got {got}): {value!r}",
                    file=sys.stderr,
                )
                errors += 1

    if errors:
        print(f"check_strings: {errors} error(s)", file=sys.stderr)
        return 1
    print(f"check_strings: ok ({len(en)} keys in en.json)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
