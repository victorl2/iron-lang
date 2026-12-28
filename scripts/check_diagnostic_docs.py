#!/usr/bin/env python3
"""Check the compiler diagnostic namespace, its registry and its entries.

The registry is docs/dev/diagnostic-codes.md, one row per code. An entry is
docs/diagnostics/<CODE>.md, for whoever gets the diagnostic: the title, the
meaning, a minimal program that gets this code, and the fix. A code no
program of one file can get says why in a line "No example: ...". The programs
are compiled by scripts/check_doc_examples.sh.
"""

from __future__ import annotations

import re
import sys
from collections import defaultdict
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
HEADER = ROOT / "src/diagnostics/diagnostics.h"
REGISTRY = ROOT / "docs/dev/diagnostic-codes.md"
ENTRIES = ROOT / "docs/diagnostics"
DEFINE_RE = re.compile(
    r"^#define\s+(IRON_(ERR|WARN)_[A-Z0-9_]+)\s+(\d+)\b", re.MULTILINE
)
ROW_RE = re.compile(
    r"^\|\s*([EW]\d{4})\s*\|\s*`(IRON_(?:ERR|WARN)_[A-Z0-9_]+)`\s*\|"
    r"\s*(.*?)\s*\|\s*(.*?)\s*\|\s*(emitted|reserved|retired)\s*\|$",
    re.MULTILINE,
)
MENTION_RE = re.compile(r"\b([EW]\d{4})\b")


def fail(message: str, failures: list[str]) -> None:
    failures.append(message)


def entry_errors(code: str, text: str, status: str) -> list[str]:
    """What is wrong with the entry of one code."""
    errors = []
    if not re.match(rf"# {code}: \S", text):
        errors.append(f"line 1 is not '# {code}: <what it means>'")
    if not re.search(r"^\*\*Fix\.\*\* \S", text, re.MULTILINE):
        errors.append("no paragraph starts with '**Fix.** '")
    kind = "error" if code.startswith("E") else "warning"
    expected = re.findall(r"^<!-- doctest-expect-(error|warning): (\S+) -->\n```iron$", text, re.MULTILINE)
    excused = re.search(r"^No example: \S", text, re.MULTILINE) is not None
    if excused and expected:
        errors.append("has an example and a 'No example:' line")
    if not excused and expected != [(kind, code)]:
        errors.append(f"needs one program after '<!-- doctest-expect-{kind}: {code} -->', or a 'No example: <why>' line")
    if status != "emitted" and expected:
        errors.append(f"has a program that gets it, and the registry says {status}")
    if "doctest-skip" in text:
        errors.append("skips its program")
    return errors


def main() -> int:
    failures: list[str] = []
    definitions: dict[str, tuple[str, int]] = {}
    by_number: defaultdict[int, list[str]] = defaultdict(list)
    for symbol, kind, raw_number in DEFINE_RE.findall(HEADER.read_text()):
        number = int(raw_number)
        prefix = "W" if kind == "WARN" else "E"
        code = f"{prefix}{number:04d}"
        definitions[symbol] = (code, number)
        by_number[number].append(symbol)

    for number, symbols in sorted(by_number.items()):
        if len(symbols) != 1:
            fail(f"diagnostic number {number} is assigned to {', '.join(symbols)}", failures)

    documented: defaultdict[str, list[tuple[str, str, str, str]]] = defaultdict(list)
    registry_text = REGISTRY.read_text()
    for code, symbol, meaning, example, status in ROW_RE.findall(registry_text):
        documented[symbol].append((code, meaning, example, status))

    for symbol, (expected_code, _number) in sorted(
        definitions.items(), key=lambda item: item[1][1]
    ):
        rows = documented.get(symbol, [])
        if len(rows) != 1:
            fail(f"{symbol} has {len(rows)} registry rows, expected exactly one", failures)
            continue
        code, meaning, example, _status = rows[0]
        if code != expected_code:
            fail(f"{symbol} is {expected_code} in the source but {code} in the registry", failures)
        if not meaning or not example:
            fail(f"{expected_code} needs both a description and an example", failures)

    for symbol in sorted(set(documented) - set(definitions)):
        fail(f"registry documents unknown symbol {symbol}", failures)

    statuses = {rows[0][0]: rows[0][3] for rows in documented.values()}
    entries = {path.stem: path for path in ENTRIES.glob("*.md")}
    for code in sorted(set(statuses) - set(entries)):
        fail(f"{code} has no entry docs/diagnostics/{code}.md", failures)
    for code in sorted(set(entries) - set(statuses)):
        fail(f"docs/diagnostics/{code}.md is the entry of a code the registry does not have", failures)
    for code in sorted(set(entries) & set(statuses)):
        for error in entry_errors(code, entries[code].read_text(encoding="utf-8"), statuses[code]):
            fail(f"docs/diagnostics/{code}.md {error}", failures)

    valid_codes = {code for code, _number in definitions.values()}
    markdown = [ROOT / "README.md", *(ROOT / "docs").rglob("*.md")]
    for path in sorted(markdown):
        for code in sorted(set(MENTION_RE.findall(path.read_text(encoding="utf-8")))):
            if code not in valid_codes:
                fail(f"{path.relative_to(ROOT)} mentions unknown diagnostic {code}", failures)

    for message in failures:
        print(f"FAIL {message}")
    print(
        f"check_diagnostic_docs: {len(definitions)} codes, "
        f"{sum(len(rows) for rows in documented.values())} registry rows, {len(entries)} entries, "
        f"{len(failures)} failures"
    )
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
