#!/usr/bin/env python3
"""The reference manual, one numbered section per file.

docs/language_definition.md is one file of 690 KB: right to search, too long
to read for one answer. This cuts it at its numbered headings, without
changing its text, into files named by the number: `6.9.7.md` holds section
6.9.7, and `index.md` the table of contents. The number is the address: it
stays when a title changes. A section holds its own text and links to its
subsections, so most files are under 15 KB.

The manual itself stays one file and is what is edited; the sections are
made from it, are not committed, and cannot differ from it. build_llms.py
publishes them under /llms/manual/.

Usage:
  split_manual.py --check       the numbers are unique, each section has its
                                parent, and every link has its target
  split_manual.py --out DIR     write the sections of the working tree
"""

from __future__ import annotations

import argparse
import re
import sys
from dataclasses import dataclass, field
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
MANUAL = REPO / "docs" / "language_definition.md"
SOURCE_URL = "https://github.com/victorl2/iron-lang/blob/main/docs/"
FENCE = re.compile(r"^\s*(```|~~~)")
HEADING = re.compile(r"^(#{2,6}) (.+?)\s*$")
NUMBERED = re.compile(r"^(\d+(?:\.\d+)*)\.? (.+)$")
LINK = re.compile(r"\]\((#[^)\s]+|(?:\.\./)*[A-Za-z][A-Za-z0-9_./-]*\.md(?:#[^)\s]*)?)\)")


@dataclass
class Section:
    number: str
    title: str
    lines: list[str] = field(default_factory=list)
    anchors: list[str] = field(default_factory=list)

    @property
    def parent(self) -> str:
        return self.number.rpartition(".")[0]


def slug(text: str) -> str:
    """The anchor GitHub gives a heading (scripts/check_doc_links.py)."""
    text = re.sub(r"[`*_~]", "", re.sub(r"<[^>]+>", "", text.strip().lower()))
    return re.sub(r"[^\w\- ]", "", text).replace(" ", "-")


def split(text: str) -> tuple[list[str], list[Section]]:
    """The lines before the first section, and the sections in order."""
    before: list[str] = []
    sections: list[Section] = []
    fenced = False
    for line in text.splitlines():
        if FENCE.match(line):
            fenced = not fenced
        heading = None if fenced else HEADING.match(line)
        numbered = NUMBERED.match(heading[2]) if heading else None
        if numbered:
            sections.append(Section(numbered[1], numbered[2]))
        elif sections:
            sections[-1].lines.append(line)
        else:
            before.append(line)
        if heading and sections:
            sections[-1].anchors.append(slug(heading[2]))
    return before, sections


def problems(sections: list[Section], text: str) -> list[str]:
    errors = []
    numbers = [s.number for s in sections]
    for number in sorted(set(numbers)):
        if numbers.count(number) > 1:
            titles = " and ".join(f'"{s.title}"' for s in sections if s.number == number)
            errors.append(f"section {number} is there {numbers.count(number)} times: {titles}. "
                          "Give the newer one the next free number")
    for section in sections:
        if section.parent and section.parent not in numbers:
            errors.append(f"section {section.number} has no section {section.parent} above it")
    anchors = {anchor for section in sections for anchor in section.anchors}
    for target in LINK.findall(outside_fences(text)):
        if target.startswith("#") and target[1:] not in anchors:
            errors.append(f"the link {target} names no section")
    return errors


def outside_fences(text: str) -> str:
    kept, fenced = [], False
    for line in text.splitlines():
        if FENCE.match(line):
            fenced = not fenced
        elif not fenced:
            kept.append(line)
    return "\n".join(kept)


def pages(text: str, beside: set[str] | None = None) -> dict[str, str]:
    """File name to Markdown. `beside` names the pages one directory up, which
    links to other documents may use; the rest link the repository."""
    before, sections = split(text)
    errors = problems(sections, text)
    if errors:
        raise ValueError("; ".join(errors))
    home = {anchor: s.number for s in sections for anchor in reversed(s.anchors)}
    title = {s.number: s.title for s in sections}

    def relink(line: str) -> str:
        def target(found: re.Match) -> str:
            link = found[1]
            if link.startswith("#"):
                return f"]({home[link[1:]]}.md)"
            name = link.partition("#")[0]
            return f"](../{link})" if beside is not None and name in beside else f"]({SOURCE_URL}{link})"
        return LINK.sub(target, line)

    def body(lines: list[str]) -> str:
        out, fenced = [], False
        for line in lines:
            if FENCE.match(line):
                fenced = not fenced
            out.append(line if fenced else relink(line))
        return re.sub(r"\n+---\s*$", "", "\n".join(out).strip()).strip()

    made = {}
    for section in sections:
        up = f"[{section.parent} {title[section.parent]}]({section.parent}.md)" if section.parent else "[contents](index.md)"
        parts = [f"# {section.number} {section.title}", f"Iron reference manual, in {up}.", body(section.lines)]
        below = [s for s in sections if s.parent == section.number]
        if below:
            parts.append("Subsections:\n\n" + "\n".join(f"- [{s.number} {s.title}]({s.number}.md)" for s in below))
        made[f"{section.number}.md"] = "\n\n".join(part for part in parts if part) + "\n"
    contents = "\n".join(f"{'  ' * s.number.count('.')}- [{s.number} {s.title}]({s.number}.md)" for s in sections)
    made["index.md"] = ("# Iron reference manual: contents\n\nOne file per section, named by its number; "
                        "a section links to its subsections.\n\n" + contents + "\n")
    return made


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    action = parser.add_mutually_exclusive_group(required=True)
    action.add_argument("--check", action="store_true")
    action.add_argument("--out", type=Path)
    args = parser.parse_args()
    text = MANUAL.read_text(encoding="utf-8")
    errors = problems(split(text)[1], text)
    for error in errors:
        print(f"FAIL {MANUAL.relative_to(REPO)}: {error}", file=sys.stderr)
    if errors:
        return 1
    made = pages(text)
    if args.out:
        args.out.mkdir(parents=True, exist_ok=True)
        for name, page in made.items():
            (args.out / name).write_text(page, encoding="utf-8")
    largest = max(made, key=lambda name: len(made[name].encode()))
    print(f"split_manual OK: {len(made) - 1} sections, the largest {largest[:-3]} with "
          f"{len(made[largest].encode()) // 1024} KiB")
    return 0


if __name__ == "__main__":
    sys.exit(main())
