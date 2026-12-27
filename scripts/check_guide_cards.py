#!/usr/bin/env python3
"""The guide cards (docs/guide/) keep their shape.

A card is one topic on one page, read whole by a person or a language model
that wants one answer. This checks, without a compiler:

  - a card is at most MAX_BYTES long;
  - its first line is the title, and what it is for follows in at most
    MAX_INTRO characters, before the first section;
  - it has the section "The three most common mistakes", and ends with a
    section "More" that says where the manual has the rest;
  - docs/guide/index.md lists every card once, and nothing else;
  - its examples are compiled with the borrow checker on (doctest-flags);
  - no example is skipped, and none is also kept in another document: a
    program that is in two places is corrected in one of them.

The examples themselves are compiled and run by scripts/check_doc_examples.sh.

Usage: check_guide_cards.py [DIR]      DIR: the cards (default: docs/guide)
"""

from __future__ import annotations

import re
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
MAX_BYTES = 10 * 1024
MAX_INTRO = 320
FLAGS = "<!-- doctest-flags: --borrow-check=on -->"
MISTAKES = "## The three most common mistakes"
FENCE = re.compile(r"^```iron[ \t]*\n(.*?)^```[ \t]*$", re.MULTILINE | re.DOTALL)
ENTRY = re.compile(r"^- \[([a-z-]+)\]\(([^)]+)\): \S", re.MULTILINE)


def examples(text: str) -> list[str]:
    return ["\n".join(line.strip() for line in body.splitlines() if line.strip())
            for body in FENCE.findall(text)]


def check_card(path: Path) -> list[str]:
    text = path.read_text(encoding="utf-8")
    size = len(text.encode("utf-8"))
    errors = []
    if size > MAX_BYTES:
        errors.append(f"{size} bytes, more than the {MAX_BYTES} a card may have: "
                      "move the detail to the manual and link it")
    if not text.startswith("# "):
        errors.append("the first line is not a title")
    intro = text.split("\n## ", 1)[0].split("\n", 1)[-1]
    intro = " ".join(re.sub(r"<!--.*?-->", "", intro, flags=re.DOTALL).split())
    if not intro:
        errors.append("no text between the title and the first section says what the card is for")
    elif len(intro) > MAX_INTRO:
        errors.append(f"the introduction has {len(intro)} characters, more than {MAX_INTRO}")
    sections = re.findall(r"^## .*$", FENCE.sub("", text), re.MULTILINE)
    if MISTAKES not in sections:
        errors.append(f'no section "{MISTAKES}"')
    if not sections or sections[-1] != "## More":
        errors.append('the last section is not "## More"')
    if FLAGS not in text.splitlines():
        errors.append(f"no line {FLAGS}")
    if "doctest-skip" in text:
        errors.append("an example is skipped: every example of a card is compiled")
    if not examples(text):
        errors.append("no example")
    return errors


def main() -> int:
    cards = Path(sys.argv[1]) if len(sys.argv) > 1 else REPO / "docs" / "guide"
    index = cards / "index.md"
    topics = sorted(p for p in cards.glob("*.md") if p != index)
    errors = [f"{path.name}: {error}" for path in topics for error in check_card(path)]
    if not topics:
        errors.append(f"{cards}: no cards")

    listed = ENTRY.findall(index.read_text(encoding="utf-8")) if index.exists() else []
    for name, target in listed:
        if target != f"{name}.md":
            errors.append(f"index.md: [{name}] links {target}, not {name}.md")
    names = [name for name, _ in listed]
    for name in sorted(set(names)):
        if names.count(name) > 1:
            errors.append(f"index.md: {name} is listed {names.count(name)} times")
    for name in sorted(set(names) ^ {p.stem for p in topics}):
        errors.append(f"index.md: {name} is " +
                      ("listed and has no card" if name in names else "a card and is not listed"))

    where: dict[str, str] = {}
    documents = [*sorted((REPO / "docs").glob("*.md")), *sorted((REPO / "docs" / "llms").glob("*.md")), *topics]
    for path in documents:
        for example in examples(path.read_text(encoding="utf-8")):
            first = where.setdefault(example, path.name)
            if path in topics and first != path.name:
                errors.append(f"{path.name}: an example is also in {first}: {example.splitlines()[0]}")

    for error in errors:
        print(f"FAIL {error}", file=sys.stderr)
    if errors:
        return 1
    largest = max(p.stat().st_size for p in topics)
    print(f"check_guide_cards OK: {len(topics)} cards, the largest {largest} of {MAX_BYTES} bytes")
    return 0


if __name__ == "__main__":
    sys.exit(main())
