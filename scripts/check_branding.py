#!/usr/bin/env python3
"""Check current positioning and keep featured snippets executable and in sync.

No compiler is needed for static checks. Pass --compiler to also run the examples.
Historical release notes and dedicated game guides deliberately retain game terms.
"""

from __future__ import annotations

import argparse
from html.parser import HTMLParser
from pathlib import Path
import re
import subprocess
import tempfile


EXAMPLES = {
    "native_summary": "processed=5 total=150\n",
    "native_memory": "stack, heap, shared\ndrop heap\ndrop shared\ndrop stack\n",
    "native_concurrency": "total=4950 multiples of 7=143\n",
    "native_comptime": "compile time: fib(40)=102334155\nrun time: fib(10)=55\n",
    "native_collections": "iron=3\nmap=1\nset=1\ndistinct=3 has2=true has9=false\n",
    "native_failure": "250 lots\n2500 is over the limit\n25o is not a number\n",
    "native_subset_sum": "exactly 9: 2 subsets, best fit under 25: 24\n",
}
FEATURED_PAGES = {
    "index.html": set(EXAMPLES) - {"native_summary"},
    "docs/index.html": {"native_summary"},
}
OLD_POSITIONING = re.compile(
    r"forged\s+for\s+games|(?:language|built|designed)\s+(?:primarily\s+)?for\s+game\s+development",
    re.IGNORECASE,
)


VOID_TAGS = {"area", "base", "br", "col", "embed", "hr", "img", "input", "link", "meta", "source", "track", "wbr"}


def squeeze(text: str) -> str:
    """Source text without whitespace. The site's code blocks set each line in
    its own element, so line breaks and indentation are layout, not text."""
    return re.sub(r"[\s\u200b]+", "", text)


class Snippets(HTMLParser):
    """Collects each featured example: the text of the <code> element inside
    the element marked data-example (or of that element when it holds none)."""

    def __init__(self) -> None:
        super().__init__(convert_charrefs=True)
        self.examples: dict[str, str] = {}
        self.duplicates: list[str] = []
        self.active: str | None = None
        self.depth = 0
        self.code_depth = 0
        self.all_text = ""
        self.code_text = ""
        self.saw_code = False
        self.visible: list[str] = []

    def handle_starttag(self, tag, attrs):
        values = dict(attrs)
        if tag == "meta" and values.get("content"):
            self.visible.append(values["content"])
        if self.active is None:
            if values.get("data-example"):
                self.active = values["data-example"]
                if self.active in self.examples:
                    self.duplicates.append(self.active)
                self.depth, self.code_depth = 1, 0
                self.all_text = self.code_text = ""
                self.saw_code = False
            return
        if tag in VOID_TAGS:
            return
        self.depth += 1
        if tag == "code" or self.code_depth:
            self.code_depth += 1
            self.saw_code = True

    def handle_endtag(self, tag):
        if self.active is None or tag in VOID_TAGS:
            return
        self.depth -= 1
        if self.code_depth:
            self.code_depth -= 1
        if self.depth == 0:
            self.examples[self.active] = self.code_text if self.saw_code else self.all_text
            self.active = None

    def handle_data(self, data):
        self.visible.append(data)
        if self.active is not None:
            self.all_text += data
            if self.code_depth:
                self.code_text += data


def validate_page(content: str, expected: set[str], sources: dict[str, str]) -> list[str]:
    page = Snippets()
    page.feed(content)
    errors = []
    if OLD_POSITIONING.search(" ".join(page.visible)):
        errors.append("obsolete games-first positioning")
    if set(page.examples) != expected:
        errors.append(f"featured examples must be {sorted(expected)}, got {sorted(page.examples)}")
    for name in page.duplicates:
        errors.append(f"duplicate example {name}")
    for name, source in page.examples.items():
        if name in sources and squeeze(source) != squeeze(sources[name]):
            errors.append(f"{name} differs from docs/examples/{name}.iron")
    return errors


def validate_repository(root: Path, site: Path) -> list[str]:
    errors = []
    sources = {}
    for name in EXAMPLES:
        path = root / "docs/examples" / f"{name}.iron"
        if not path.is_file():
            errors.append(f"missing example source: {path}")
        else:
            sources[name] = path.read_text(encoding="utf-8")
    for relative, expected in FEATURED_PAGES.items():
        path = site / relative
        if not path.is_file():
            errors.append(f"missing featured page: {path}")
            continue
        errors.extend(f"{path}: {error}" for error in validate_page(
            path.read_text(encoding="utf-8"), expected, sources))
    for relative in ("README.md", "docs/positioning.md", "docs/language_definition.md"):
        path = root / relative
        if not path.is_file():
            errors.append(f"missing positioning document: {path}")
            continue
        content = path.read_text(encoding="utf-8")
        if "general-purpose native programming language" not in content:
            errors.append(f"{path}: missing general-purpose introduction")
        if OLD_POSITIONING.search(content):
            errors.append(f"{path}: obsolete games-first positioning")
        if relative == "docs/language_definition.md" and "native_summary" in sources:
            blocks = re.findall(r"^```iron\n(.*?)^```", content, re.MULTILINE | re.DOTALL)
            if sources["native_summary"].strip() not in [block.strip() for block in blocks]:
                errors.append(f"{path}: native summary example differs from its source")
    return errors


def run_examples(root: Path, compiler: Path) -> list[str]:
    errors = []
    # Isolate generated artifacts and ignore any developer's local iron.toml.
    with tempfile.TemporaryDirectory(prefix="iron-branding-") as temporary:
        for name, expected in EXAMPLES.items():
            try:
                result = subprocess.run(
                    [str(compiler), "run", str(root / "docs/examples" / f"{name}.iron")],
                    cwd=temporary, capture_output=True, text=True, timeout=90,
                )
            except (OSError, subprocess.TimeoutExpired) as error:
                errors.append(f"{name}: {error}")
                continue
            if result.returncode != 0 or result.stdout != expected:
                errors.append(f"{name}: exit={result.returncode}, stdout={result.stdout!r}, stderr={result.stderr!r}")
    return errors


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", type=Path, help="iron CLI binary to execute examples")
    parser.add_argument("--site", type=Path, help="the built site (default: docs/site/dist)")
    args = parser.parse_args()
    root = Path(__file__).resolve().parent.parent
    errors = validate_repository(root, (args.site or root / "docs/site/dist").resolve())
    if args.compiler:
        errors.extend(run_examples(root, args.compiler.resolve()))
    for error in errors:
        print(f"FAIL: {error}")
    if not errors:
        print("Branding and featured-example checks passed" + (f" ({len(EXAMPLES)} programs executed)" if args.compiler else ""))
    return bool(errors)


if __name__ == "__main__":
    raise SystemExit(main())
