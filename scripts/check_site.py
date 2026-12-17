#!/usr/bin/env python3
"""Validate the built site (docs/site/dist).

Local links, fragments and duplicate IDs; links to ironlang.dev itself and to
files of this repository on GitHub, which are checked against the built site
and the working tree; and the static part of scripts/check_site_release.py:
the site shows the latest release and nothing that is marked unreleased.
Then every page is hydrated in jsdom with the site's client bundle
(docs/site/scripts/hydration_check.mjs): no React error, fragment links
resolve, and Iron code shows its keywords highlighted.
"""

from __future__ import annotations

import argparse
import shutil
import subprocess
from html.parser import HTMLParser
from pathlib import Path
from urllib.parse import unquote, urlsplit

from check_branding import validate_repository
from check_site_release import static_errors

REPO = Path(__file__).resolve().parent.parent
OWN_HOSTS = {"ironlang.dev", "www.ironlang.dev"}
GITHUB_FILE = "/victorl2/iron-lang/"


def repository_link_error(path: str, fragment: str) -> str | None:
    """A link to a file or directory of this repository on main: it must exist."""
    rest = path[len(GITHUB_FILE):].split("/", 2)
    if len(rest) < 3 or rest[0] not in ("blob", "tree") or rest[1] != "main":
        return None
    target = REPO / unquote(rest[2])
    if not target.exists():
        return f"no {rest[2]} in the repository"
    line = fragment[1:].split("-")[0] if fragment.startswith("L") else ""
    if line.isdigit() and target.is_file():
        with target.open("rb") as handle:
            count = sum(1 for _ in handle)
        if int(line) > count:
            return f"{rest[2]} has {count} lines, the link names line {line}"
    return None


# Generated Raylib reference overload groups intentionally reuse anchors.
# Keep the exception list exact so any new duplicate ID still fails Pages CI.
KNOWN_DUPLICATE_IDS = {
    ("raylib/reference/model.html", "model-draw"),
    ("raylib/reference/model.html", "mesh-draw"),
    ("raylib/reference/tex.html", "image-load"),
    ("raylib/reference/tex.html", "image-export"),
    ("raylib/reference/tex.html", "texture-load"),
    ("raylib/reference/tex.html", "texture-update"),
    ("raylib/reference/tex.html", "texture-draw"),
    ("raylib/reference/text.html", "font-load"),
    ("raylib/reference/text.html", "text-measure"),
    ("raylib/reference/types.html", "camera"),
}


class PageParser(HTMLParser):
    def __init__(self) -> None:
        super().__init__(convert_charrefs=True)
        self.ids: list[str] = []
        self.links: list[tuple[int, str]] = []

    def handle_starttag(self, tag: str, attrs: list[tuple[str, str | None]]) -> None:
        values = dict(attrs)
        if values.get("id"):
            self.ids.append(values["id"] or "")
        if tag == "a" and values.get("href") is not None:
            self.links.append((self.getpos()[0], values["href"] or ""))


def page_target(site: Path, source: Path, raw_path: str) -> Path:
    decoded = unquote(raw_path)
    if decoded == "":
        return source.resolve()
    if decoded.startswith("/"):
        target = site / decoded.lstrip("/")
    else:
        target = source.parent / decoded
    if decoded.endswith("/") or target.is_dir():
        target = target / "index.html"
    return target.resolve()


def hydration_errors(site: Path) -> list[str]:
    """Each page hydrates in jsdom with the site's bundle (docs/site/scripts/hydration_check.mjs).

    jsdom is a development dependency of docs/site, so it is there after
    `npm ci`; without it, or without node, the check says it did not run.
    """
    script = REPO / "docs" / "site" / "scripts" / "hydration_check.mjs"
    node = shutil.which("node")
    if node is None or not (REPO / "docs" / "site" / "node_modules" / "jsdom").is_dir():
        print("hydration check skipped: needs node and `npm ci` in docs/site")
        return []
    result = subprocess.run([node, str(script), str(site)], capture_output=True, text=True, timeout=900)
    lines = [line for line in result.stdout.strip().split("\n") if line]
    if result.returncode == 0:
        print(lines[-1] if lines else "hydration check passed")
        return []
    return [line[2:] if line.startswith("- ") else line for line in lines] or \
           [f"hydration check failed: {result.stderr.strip()[-400:]}"]


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("site", type=Path)
    args = parser.parse_args()
    site = args.site.resolve()
    pages = sorted(site.rglob("*.html"))
    parsed: dict[Path, PageParser] = {}
    errors: list[str] = validate_repository(REPO, site)
    errors += static_errors(site)
    warnings: list[str] = []

    for page in pages:
        result = PageParser()
        result.feed(page.read_text(encoding="utf-8"))
        parsed[page.resolve()] = result
        seen: set[str] = set()
        for element_id in result.ids:
            if element_id in seen:
                relative = page.relative_to(site).as_posix()
                duplicate = (relative, element_id)
                message = f"{page}: duplicate id #{element_id}"
                if duplicate in KNOWN_DUPLICATE_IDS:
                    warnings.append(message)
                else:
                    errors.append(message)
            seen.add(element_id)

    # Files staged or generated at deploy time (pages.yml) that the site
    # build does not write: install.sh and the llms.txt family from build_llms.py.
    generated_paths = {"/install.sh", "/install.ps1", "/llms.txt", "/llms-full.txt"}
    for page, result in parsed.items():
        for line, href in result.links:
            parts = urlsplit(href)
            if parts.netloc == "github.com" and parts.path.startswith(GITHUB_FILE):
                problem = repository_link_error(parts.path, parts.fragment)
                if problem:
                    errors.append(f"{page}:{line}: {href!r}: {problem}")
                continue
            if parts.netloc in OWN_HOSTS:
                parts = parts._replace(scheme="", netloc="", path=parts.path or "/")
                href = parts.geturl()
            if parts.scheme or parts.netloc or href.startswith(("mailto:", "data:", "javascript:")):
                continue
            if parts.path in generated_paths or parts.path.startswith("/llms/"):
                continue
            target = page_target(site, page, parts.path)
            if target not in parsed and not target.suffix == ".html" and target.is_file():
                continue  # a non-HTML asset that exists on disk
            if target not in parsed:
                errors.append(f"{page}:{line}: missing local page {href!r}")
                continue
            if parts.fragment and parts.fragment not in parsed[target].ids:
                errors.append(f"{page}:{line}: missing fragment #{parts.fragment} in {target}")

    errors += hydration_errors(site)

    if errors:
        print("Site validation failed:")
        for error in errors:
            print(f"- {error}")
        return 1
    if warnings:
        print(f"Site validation warnings: {len(warnings)} pre-existing duplicate IDs")
        for warning in warnings:
            print(f"- {warning}")
    print(f"Site validation passed: {len(pages)} HTML pages")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
