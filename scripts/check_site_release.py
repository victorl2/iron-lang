#!/usr/bin/env python3
"""The site describes the latest release: check it.

ironlang.dev is built from main but describes the latest release
(docs/dev/site-and-releases.md). This is the check of that statement.

Without a compiler (also run by scripts/check_site.py on the built site):

  - the markers of unreleased passages are well formed;
  - the keyword list of the manual (section 1.3) is the lexer's: on main in
    the source, at the release tag in the released view; the grammar check
    knows main's keywords, and the syntax highlighter every keyword of the
    tag and nothing that is not a keyword on main;
  - every diagnostic code (E0123, W0614) the released view of a page cites
    is one the release tag declares;
  - the output the landing page shows for each featured example is the output
    CI checks;
  - the built site shows the latest release tag as its version, and no page
    carries a marker or a marked passage;
  - the raylib reference names what the released binding declares, with its
    signatures, documents all of it, and links its declarations at the tag.

With the released compiler (downloaded from the release by
scripts/released_compiler.sh, or given with --compiler):

  - it reports the version of the tag;
  - every ```iron block of every Markdown source of the site, in its released
    view, builds and runs with it, prints the output shown, and fails with
    the diagnostic shown where the page says it fails
    (scripts/test_doc_examples.sh); the fragments of the raylib reference
    are type-checked (scripts/check_raylib_reference.py);
  - the featured examples print what the pages show, and every other example
    and sample file of the site builds;
  - on Linux x86-64, the generated C and assembly the landing page shows are
    what it produces (addresses aside).

Usage:
  check_site_release.py --static [--site DIR]   no compiler; DIR is the built site
      [--skip-without-tag]                      exit 77 (skipped) after the other
                                                checks when no release tag is here
  check_site_release.py [--compiler IRON]       everything; downloads the release
  check_site_release.py --live                  ironlang.dev shows the release
  check_site_release.py --no-markers            fail if a passage is still marked
                                                (right after a release is cut)
"""

from __future__ import annotations

import argparse
import json
import os
import platform
import re
import shutil
import subprocess
import sys
import tempfile
import urllib.request
from pathlib import Path

import released_docs
from check_branding import EXAMPLES

REPO = Path(__file__).resolve().parent.parent
SITE = REPO / "docs" / "site"
SITE_URL = "https://ironlang.dev"


# ---------------------------------------------------------------- static

def manual_keywords(manual: str | None = None) -> set[str]:
    """The keyword list of section 1.3 of a text of the manual (main's by default)."""
    if manual is None:
        manual = (REPO / "docs" / "language_definition.md").read_text(encoding="utf-8")
    block = re.search(r"words are keywords and cannot be used as identifiers:\n\n(?:<!-- unreleased -->\n)?```text\n(.*?)```",
                      manual, re.DOTALL)
    if not block:
        raise SystemExit("check_site_release: the keyword list of manual section 1.3 was not found")
    return set(block.group(1).split())


def released_manual_keywords() -> set[str]:
    """The keyword list of section 1.3 as the site publishes it."""
    manual = (REPO / "docs" / "language_definition.md").read_text(encoding="utf-8")
    return manual_keywords(released_docs.released_view(manual))


def at_tag(tag: str, path: str) -> str | None:
    shown = subprocess.run(["git", "show", f"{tag}:{path}"], cwd=REPO, capture_output=True, text=True)
    return shown.stdout if shown.returncode == 0 else None


def lexer_keywords(lexer: str | None = None) -> set[str]:
    """The keywords of src/lexer/lexer.c (main's by default)."""
    if lexer is None:
        lexer = (REPO / "src" / "lexer" / "lexer.c").read_text(encoding="utf-8")
    table = re.search(r"kw_table\[\] = \{(.*?)\n\};", lexer, re.DOTALL)
    if not table:
        raise SystemExit("check_site_release: kw_table was not found in src/lexer/lexer.c")
    return set(re.findall(r'\{\s*"([a-z_]+)"', table.group(1)))


def highlighter_keywords() -> set[str]:
    source = (SITE / "src" / "ironLanguage.ts").read_text(encoding="utf-8")
    block = re.search(r"const KEYWORDS = new Set\(\s*\((.*?)\)\.split", source, re.DOTALL)
    if not block:
        raise SystemExit("check_site_release: KEYWORDS was not found in docs/site/src/ironLanguage.ts")
    return set(" ".join(re.findall(r"'([^']*)'", block.group(1))).split())


def keyword_errors(manual: set[str], lexer: set[str], highlighter: set[str], grammar: set[str] | None = None,
                   released: tuple[str, set[str], set[str]] | None = None) -> list[str]:
    """The keyword lists against the lexer's.

    manual, grammar: main's, equal to main's lexer. released: (tag, the
    keywords of the manual's released view, the lexer's at the tag), equal.
    The highlighter colours the site's pages, which show the release, and
    its own examples, which may be main's: it must know every keyword of the
    tag and none that main does not have. Without a tag it must be main's.
    """
    errors = []
    sets = [("the manual (section 1.3)", manual)]
    if grammar is not None:
        sets.append(("the grammar check (scripts/grammar_check.py)", grammar))
    if released is None:
        sets.append(("the highlighter (docs/site/src/ironLanguage.ts)", highlighter))
    for name, words in sets:
        if words != lexer:
            missing = ", ".join(sorted(lexer - words)) or "nothing"
            extra = ", ".join(sorted(words - lexer)) or "nothing"
            errors.append(f"keywords of {name} differ from the lexer's: missing {missing}; not keywords: {extra}")
    if released is not None:
        tag, shown, tagged = released
        if shown != tagged:
            missing = ", ".join(sorted(tagged - shown)) or "nothing"
            extra = ", ".join(sorted(shown - tagged)) or "nothing"
            errors.append(f"the keywords the site publishes (released view of manual section 1.3) are not those of "
                          f"{tag}'s lexer: missing {missing}; not keywords in {tag}: {extra}. A keyword added after "
                          f"the release is marked unreleased (docs/dev/site-and-releases.md)")
        if tagged - highlighter:
            errors.append("the highlighter (docs/site/src/ironLanguage.ts) lacks keywords of "
                          f"{tag}: {', '.join(sorted(tagged - highlighter))}")
        if highlighter - lexer:
            errors.append("the highlighter (docs/site/src/ironLanguage.ts) colours words that are not keywords: "
                          + ", ".join(sorted(highlighter - lexer)))
    return errors


CODE = re.compile(r"\b([EW])0?(\d{3,4})\b")
DECLARED = re.compile(r"^#define\s+IRON_(?:ERR|WARN)\w*\s+(\d+)", re.MULTILINE)


def code_errors(tag: str, header: str) -> list[str]:
    """Every diagnostic code a released view cites is declared at the tag."""
    declared = {int(number) for number in DECLARED.findall(header)}
    errors = []
    for source in released_docs.site_sources():
        text = source.read_text(encoding="utf-8")
        if released_docs.problems(text):
            continue  # reported by the marker check
        for number, line in enumerate(released_docs.released_view(text, keep_lines=True).split("\n"), 1):
            for letter, code in CODE.findall(line):
                if int(code) not in declared:
                    errors.append(f"{source.relative_to(REPO)}:{number}: the site publishes {letter}{int(code):04d}, "
                                  f"which {tag} does not have: mark the passage unreleased "
                                  "(docs/dev/site-and-releases.md)")
    return errors


def shown_outputs() -> dict[str, str]:
    """The output the landing page shows for each featured example."""
    home = (SITE / "src" / "pages" / "Home.tsx").read_text(encoding="utf-8")
    shown = {}
    for example, output in re.findall(r"example: '(\w+)',\s*output: '((?:[^'\\]|\\.)*)'", home):
        shown[example] = output.encode().decode("unicode_escape") + "\n"
    return shown


def output_errors(shown: dict[str, str]) -> list[str]:
    errors = []
    for example, output in shown.items():
        if example not in EXAMPLES:
            errors.append(f"Home.tsx shows the output of {example}, which scripts/check_branding.py does not run")
        elif EXAMPLES[example] != output:
            errors.append(f"Home.tsx shows {output!r} for {example}; the output CI checks is {EXAMPLES[example]!r}")
    return errors


def reachable_tag() -> str | None:
    try:
        return released_docs.latest_release_tag()
    except SystemExit:
        return None


def site_errors(site: Path, tag: str | None) -> list[str]:
    """The built site: its version, and nothing unreleased in it."""
    errors = []
    home = site / "index.html"
    if not home.is_file():
        return [f"{home} is missing: build the site first (npm run build in docs/site)"]
    versions = set(re.findall(r">\s*(v\d+\.\d+\.\d+[-0-9A-Za-z.+]*|unreleased)\s*<", home.read_text(encoding="utf-8")))
    if tag and os.environ.get("IRON_VERSION", tag) == tag and versions != {tag}:
        errors.append(f"the landing page shows {sorted(versions) or 'no version'}; the latest release is {tag}")
    # Lines that only an unreleased passage has: no released view of any source keeps them.
    released_lines: set[str] = set()
    hidden: list[tuple[Path, str]] = []
    for source in released_docs.site_sources():
        text = source.read_text(encoding="utf-8")
        if released_docs.problems(text):
            continue  # reported by the marker check
        view = set(released_docs.released_view(text).split("\n"))
        released_lines |= view
        hidden += [(source, line) for line in set(text.split("\n")) - view]
    raw: list[tuple[Path, str]] = []    # as the Markdown copies would carry them
    plain: list[tuple[Path, str]] = []  # as a page would show them
    for source, line in hidden:
        text = re.sub(r"<!--.*?-->", "", line).strip()
        if len(text) < 50 or text in released_lines or any(text in kept for kept in released_lines if len(kept) > len(text)):
            continue
        raw.append((source, text))
        shown = re.sub(r"[`*_|\[\]()#]", "", text).strip()
        if shown == text and not re.search(r"[<>&\"']", shown):
            plain.append((source, shown))
    pages = {page: page.read_text(encoding="utf-8") for page in sorted(site.rglob("*.html"))}
    copies = {page: page.read_text(encoding="utf-8") for page in sorted(site.glob("llms*.txt"))}
    copies.update({page: page.read_text(encoding="utf-8") for page in sorted((site / "llms").glob("*.md"))})
    for group, lines in ((pages, plain), (copies, raw)):
        for page, content in group.items():
            if "&lt;!-- unreleased" in content or "<!-- unreleased" in content or "<!-- released:" in content:
                errors.append(f"{page.relative_to(site)}: a marker of an unreleased passage is published")
            for source, line in lines:
                if line in content:
                    errors.append(f"{page.relative_to(site)}: publishes an unreleased passage of "
                                  f"{source.relative_to(REPO)}: {line[:60]}...")
                    break
    return errors


def marker_errors() -> list[str]:
    errors = []
    for source in released_docs.site_sources():
        errors += [f"{source.relative_to(REPO)}:{problem}" for problem in released_docs.problems(source.read_text(encoding="utf-8"))]
    return errors


def raylib_reference_errors() -> list[str]:
    """The hand-written raylib reference against the released binding."""
    if reachable_tag() is None:
        return []  # a checkout without tags has no released binding to compare with
    result = subprocess.run([sys.executable, str(REPO / "scripts" / "check_raylib_reference.py")],
                            capture_output=True, text=True)
    if result.returncode == 0:
        return []
    failed = [line[3:] for line in result.stdout.split("\n")
              if line.startswith("== ") and not line.endswith(": 0") and not line.startswith(("== 1d", "== 4a"))]
    return [f"raylib reference: {line} (python3 scripts/check_raylib_reference.py)" for line in failed] or \
           [f"raylib reference: {result.stderr.strip()[-300:]}"]


def static_errors(site: Path | None) -> list[str]:
    errors = marker_errors()
    errors += raylib_reference_errors()
    from grammar_check import KEYWORDS as grammar_keywords
    tag = reachable_tag()
    released = None
    if tag is not None:
        lexer_at_tag = at_tag(tag, "src/lexer/lexer.c")
        header_at_tag = at_tag(tag, "src/diagnostics/diagnostics.h")
        if lexer_at_tag is None or header_at_tag is None:
            errors.append(f"{tag} has no src/lexer/lexer.c or src/diagnostics/diagnostics.h")
        else:
            released = (tag, released_manual_keywords(), lexer_keywords(lexer_at_tag))
            errors += code_errors(tag, header_at_tag)
    errors += keyword_errors(manual_keywords(), lexer_keywords(), highlighter_keywords(), set(grammar_keywords), released)
    errors += output_errors(shown_outputs())
    if site is not None:
        errors += site_errors(site, reachable_tag())
    return errors


# ---------------------------------------------------------------- compiler

def run(command: list[str], cwd: Path, timeout: int = 900, env: dict | None = None) -> subprocess.CompletedProcess:
    return subprocess.run(command, cwd=cwd, capture_output=True, text=True, timeout=timeout,
                          env={**os.environ, **(env or {})})


def released_compiler(given: Path | None, tag: str) -> Path:
    if given:
        return given.resolve()
    found = subprocess.run(["sh", str(REPO / "scripts" / "released_compiler.sh"), tag], capture_output=True, text=True)
    sys.stderr.write(found.stderr)
    if found.returncode != 0:
        raise SystemExit(f"check_site_release: the compiler of {tag} is not available")
    return Path(found.stdout.strip())


def doc_test_errors(compiler: Path, work: Path) -> tuple[list[str], int, int]:
    """Every block of every site source, in its released view."""
    errors = []
    passed = skipped = 0
    for source in released_docs.site_sources():
        text = source.read_text(encoding="utf-8")
        if not re.search(r"^```iron\s*$", text, re.MULTILINE):
            continue
        if source.parent.name == "raylib-reference":
            continue  # hundreds of fragments that each link raylib: type-checked below instead
        view = work / "docs" / source.relative_to(REPO / "docs")
        view.parent.mkdir(parents=True, exist_ok=True)
        view.write_text(released_docs.released_view(text, keep_lines=True), encoding="utf-8")
        build_only = re.search(r"^<!--\s*doctest-build-only:\s.+-->\s*$", text, re.MULTILINE) is not None
        result = run(["bash", str(REPO / "scripts" / "test_doc_examples.sh"), str(compiler)], cwd=REPO, timeout=7200,
                     env={"MD_FILE": str(view), "DOCTEST_BUILD_ONLY": "1" if build_only else "0"})
        passed += len(re.findall(r"^PASS ", result.stdout, re.MULTILINE))
        skipped += len(re.findall(r"^SKIP ", result.stdout, re.MULTILINE))
        name = source.relative_to(REPO)
        if result.returncode != 0:
            failures = re.findall(r"^FAIL .*$", result.stdout + result.stderr, re.MULTILINE)
            errors += [f"{name}: {failure}" for failure in failures] or [f"{name}: the doc tests failed"]
            sys.stdout.write(result.stdout[-6000:])
            sys.stderr.write(result.stderr[-2000:])
        print(f"  {name}: {'ok' if result.returncode == 0 else 'FAILED'}", flush=True)
    result = run([sys.executable, str(REPO / "scripts" / "check_raylib_reference.py"), "--blocks", str(compiler)],
                 cwd=REPO, timeout=3600)
    total = re.search(r"^TOTAL\s+blocks\s+(\d+)\s+ok\s+(\d+)", result.stdout, re.MULTILINE)
    if result.returncode != 0 or not total or total.group(1) != total.group(2):
        errors.append("raylib reference: a sample does not type-check with the release "
                      "(python3 scripts/check_raylib_reference.py --blocks IRON)")
        sys.stdout.write(result.stdout[-3000:])
    elif total:
        passed += int(total.group(2))
    print(f"  raylib reference samples (type-checked): {'ok' if result.returncode == 0 else 'FAILED'}", flush=True)
    return errors, passed, skipped


def example_errors(compiler: Path, work: Path) -> list[str]:
    errors = []
    scratch = work / "examples"
    scratch.mkdir()
    for name, expected in EXAMPLES.items():
        result = run([str(compiler), "run", str(REPO / "docs" / "examples" / f"{name}.iron")], cwd=scratch, timeout=300)
        if result.returncode != 0 or result.stdout != expected:
            errors.append(f"docs/examples/{name}.iron: exit {result.returncode}, printed {result.stdout!r}, "
                          f"the pages show {expected!r}; {result.stderr[-400:]}")
    others = []
    # The site shows a sample, and llms/examples.md an example, as the
    # release tag has it (released_docs.released_sample).
    examples = [path for path in sorted((REPO / "docs" / "examples").glob("*.iron")) if path.stem not in EXAMPLES]
    for path in examples + sorted((SITE / "content" / "samples").glob("*.iron")):
        released = scratch / f"sample_{path.name}"
        released.write_text(released_docs.released_sample(path), encoding="utf-8")
        others.append((path, released))
    for path, source in others:
        result = run([str(compiler), "build", str(source), "-o", str(scratch / path.stem)], cwd=scratch, timeout=600)
        if result.returncode != 0:
            errors.append(f"{path.relative_to(REPO)}: does not build: {(result.stdout + result.stderr)[-600:]}")
    return errors


def without_addresses(text: str) -> str:
    """Code addresses and offsets depend on what else is linked; the instructions do not."""
    text = re.sub(r"^[0-9a-f]+:", "addr:", text, flags=re.MULTILINE)
    text = re.sub(r"\b[0-9a-f]+ <", "addr <", text)
    return re.sub(r"(\[rip\+)0x[0-9a-f]+", r"\1off", text)


def hero_errors(compiler: Path, work: Path) -> list[str]:
    """The C and assembly of the hero are what the release produces."""
    if platform.system() != "Linux" or platform.machine() not in ("x86_64", "AMD64") or not shutil.which("objdump"):
        print("  hero excerpts: skipped (they are made on Linux x86-64 with objdump)")
        return []
    scratch = work / "hero"
    scratch.mkdir()
    shutil.copy(REPO / "docs" / "examples" / "native_subset_sum.iron", scratch / "subset_sum.iron")
    steps = [
        [str(compiler), "build", "subset_sum.iron", "--emit-c"],
        [str(compiler), "build", "subset_sum.iron", "--release", "-o", "subset_sum"],
    ]
    for step in steps:
        result = run(step, cwd=scratch)
        if result.returncode != 0:
            return [f"hero: {' '.join(step[1:])} failed: {(result.stdout + result.stderr)[-400:]}"]
    for symbol, out in (("Iron_main", "main.asm"), ("iron__simd_Iron_count_exact_2", "kernel.asm")):
        listing = run(["objdump", "-d", "--no-show-raw-insn", "-M", "intel", f"--disassemble={symbol}", "subset_sum"], cwd=scratch)
        (scratch / out).write_text(listing.stdout, encoding="utf-8")
    made = scratch / "out"
    made.mkdir()
    result = run([sys.executable, str(SITE / "scripts" / "hero_excerpts.py"), ".iron-build/subset_sum.c", "main.asm",
                  "kernel.asm", str(made)], cwd=scratch)
    if result.returncode != 0:
        return [f"hero: the excerpts could not be cut from the release's output: {result.stderr[-400:]}"]
    errors = []
    for name in ("subset_sum.c.txt", "subset_sum.asm.txt", "marks.json"):
        fresh = without_addresses((made / name).read_text(encoding="utf-8"))
        kept = without_addresses((SITE / "content" / "hero" / name).read_text(encoding="utf-8"))
        if fresh != kept:
            errors.append(f"docs/site/content/hero/{name} is not what the release produces: regenerate it "
                          "(docs/site/content/hero/README.md)")
    return errors


def compiler_errors(given: Path | None) -> list[str]:
    tag = released_docs.latest_release_tag()
    compiler = released_compiler(given, tag)
    version = run([str(compiler), "--version"], cwd=REPO).stdout.split("\n")[0]
    print(f"released compiler: {compiler}\n  {version}")
    errors = []
    if given is None and f"iron {tag.removeprefix('v')} " not in version + " ":
        errors.append(f"the compiler of {tag} reports {version!r}")
    with tempfile.TemporaryDirectory(prefix="iron-site-release-") as temporary:
        work = Path(temporary)
        doc_errors, passed, skipped = doc_test_errors(compiler, work)
        print(f"  doc tests: {passed} blocks passed, {skipped} skipped, {len(doc_errors)} failed")
        errors += doc_errors
        errors += example_errors(compiler, work)
        errors += hero_errors(compiler, work)
    return errors


# ---------------------------------------------------------------- live

def live_errors() -> list[str]:
    tag = released_docs.latest_release_tag()
    errors = []
    try:
        with urllib.request.urlopen(SITE_URL + "/", timeout=30) as response:
            home = response.read().decode("utf-8", "replace")
        with urllib.request.urlopen(SITE_URL + "/llms.txt", timeout=30) as response:
            response.read()
    except OSError as error:
        return [f"{SITE_URL} could not be read: {error}"]
    versions = set(re.findall(r">\s*(v\d+\.\d+\.\d+[-0-9A-Za-z.+]*|unreleased)\s*<", home))
    if versions != {tag}:
        errors.append(f"{SITE_URL} shows {sorted(versions) or 'no version'}; the latest release is {tag}. "
                      "Deploy it: gh workflow run pages.yml --ref main")
    return errors


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("--static", action="store_true", help="only the checks that need no compiler")
    parser.add_argument("--site", type=Path, help="the built site, for the checks of what is published")
    parser.add_argument("--compiler", type=Path, help="the iron binary of the release (default: download it)")
    parser.add_argument("--live", action="store_true", help="check the deployed site instead")
    parser.add_argument("--no-markers", action="store_true", help="fail when a passage is still marked unreleased")
    parser.add_argument("--skip-without-tag", action="store_true",
                        help="with --static: exit 77 when no release tag is reachable (the checks against it did not run)")
    args = parser.parse_args()

    if args.live:
        errors = live_errors()
    else:
        errors = static_errors(args.site)
        if args.no_markers:
            for source in released_docs.site_sources():
                for line, kind, words in released_docs.marked_passages(source.read_text(encoding="utf-8")):
                    errors.append(f"{source.relative_to(REPO)}:{line}: still marked {kind}: {words} "
                                  "(python3 scripts/released_docs.py release)")
        if not args.static and not errors:
            errors += compiler_errors(args.compiler)
    for error in errors:
        print(f"FAIL: {error}")
    if errors:
        return 1
    if args.static and args.skip_without_tag and reachable_tag() is None:
        print("check_site_release SKIP: no release tag in this checkout (fetch the tags): the keywords and "
              "codes the site publishes were not compared with the release")
        return 77
    print("check_site_release OK: " + ("the deployed site shows the latest release" if args.live else
                                        "the site describes the latest release" + (" (static checks)" if args.static else "")))
    return 0


if __name__ == "__main__":
    sys.exit(main())
