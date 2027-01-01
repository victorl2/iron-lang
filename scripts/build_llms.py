#!/usr/bin/env python3
"""Generate the LLM-facing files for ironlang.dev (https://llmstxt.org).

Writes into the site directory (default: docs/site/dist, the built site):

  llms.txt               index: summary, key rules, and links to the pages below
  llms-full.txt          one file with the reference manual, the guide, the
                         networking guide, stdlib API, and runnable examples,
                         for tools that load everything
  llms/reference.md      the full reference manual (docs/language_definition.md)
  llms/manual/<n>.md     the manual again, one numbered section per file, with
                         index.md as its contents (scripts/split_manual.py)
  llms/iron.md           language guide for LLMs (docs/llms/iron.md)
  llms/networking.md     networking guide (docs/networking.md)
  llms/json.md           JSON guide (docs/json.md)
  llms/crypto.md         cryptography guide (docs/crypto.md)
  llms/borrow-checking.md  borrow checking guide (docs/borrow-checking.md)
  llms/mysql.md          MySQL guide (docs/mysql.md)
  llms/guide.md          project guide (docs/guide.md)
  llms/raylib.md         raylib guide (docs/raylib.md)
  llms/simd.md, llms/ml.md, llms/foreign-libraries.md, llms/handling-failure.md
                         the other guides, each from docs/<name>.md
  llms/guide/<topic>.md  the guide cards, one page per topic (docs/guide/),
                         in the order and with the lines of docs/guide/index.md
  llms/examples.md       runnable examples (docs/examples/*.iron)
  llms/stdlib/<mod>.md   one page per stdlib module (src/stdlib/<mod>.iron)

Everything is generated from files in the repository, so the output cannot
drift from the sources. The site describes the latest release, so each guide
is published in its released view (scripts/released_docs.py leaves out what
is marked as merged after the release) and the standard library declarations
are those of the release tag when the checkout has it (a shallow checkout
without tags publishes the working tree's and says so). A module the tag
does not have is listed below and published once a release has it. The pages workflow
runs this before deploying; the docs-check workflow runs it with --check,
which also fails when a module of src/stdlib or a guide of the site is in
none of the lists below.

Usage:
  scripts/build_llms.py [--site DIR]
  scripts/build_llms.py --check     # build into a temp dir, verify every link
"""

from __future__ import annotations

import argparse
import re
import subprocess
import sys
import tempfile
from pathlib import Path

import split_manual
from released_docs import released_sample, released_view

REPO = Path(__file__).resolve().parent.parent
SITE_URL = "https://ironlang.dev"

GUIDE = REPO / "docs" / "llms" / "iron.md"
MANUAL = REPO / "docs" / "language_definition.md"
NETWORKING = REPO / "docs" / "networking.md"
JSON_GUIDE = REPO / "docs" / "json.md"
CRYPTO = REPO / "docs" / "crypto.md"
BORROW = REPO / "docs" / "borrow-checking.md"
MYSQL = REPO / "docs" / "mysql.md"
PROJECTS = REPO / "docs" / "guide.md"
RAYLIB = REPO / "docs" / "raylib.md"
SIMD = REPO / "docs" / "simd.md"
ML = REPO / "docs" / "ml.md"
FOREIGN = REPO / "docs" / "foreign-libraries.md"
FAILURE = REPO / "docs" / "handling-failure.md"
CARDS = REPO / "docs" / "guide"
SITE_PAGES = REPO / "docs" / "site" / "src" / "site.ts"
EXAMPLES_DIR = REPO / "docs" / "examples"
STDLIB_DIR = REPO / "src" / "stdlib"

# Modules users import by name, in the order they appear in llms.txt.
PRIMARY_MODULES = {
    "io": "Files, directories, and paths: read, write, copy, move, list, file info",
    "math": "Math functions and constants on the Math object",
    "time": "Clock, sleep, timers, durations; calendar dates, times of day, instants, ISO 8601, time zones",
    "os": "The process environment: environment variables",
    "atomic": "AtomicInt and AtomicBool: lock-free counters and flags shared between tasks",
    "log": "Leveled logging",
    "net": "TCP, UDP, and DNS",
    "http": "HTTP/HTTPS clients and servers, REST, static files",
    "websocket": "WebSocket and secure WebSocket clients and servers",
    "url": "URL parsing, building, resolving, and percent-encoding",
    "json": "JSON values, strict parser, serializer and streaming writer",
    "crypto": "Hashing, HMAC, HKDF, PBKDF2, scrypt, password hashing, secure random, AES-GCM and ChaCha20-Poly1305, RSA-OAEP",
    "encoding": "Hex and base64 (standard and URL-safe) encoders and decoders",
    "mysql": "MySQL and MariaDB client: TLS, prepared statements, typed results, connection pool",
    "testing": "Gen: generated input for test blocks, run by iron test over seeds, with --fuzz and --replay; Testing.check_hashable: the laws of a key type on samples",
    "decimal": "Decimal: exact decimal numbers for money, with explicit rounding and reported overflow",
    "compress": "Zstd, Gzip, Zlib and Lz4: whole buffers, and readers and writers that stream a file",
    "csv": "CsvReader and CsvWriter: CSV files of any size, fields lent without a copy",
    "binary": "Binary: checked reads and exact writes of the numbers in a binary record",
    "regex": "Regex: regular expressions in linear time over text or bytes, matches as byte offsets, captures, replace, split",
    "image": "Bitmap, Png, Jpeg and Webp: pictures in memory in eight pixel layouts, PNG, JPEG and WebP files read and written",
    "sqlite": "Database: SQLite 3 files read by an engine written in Iron, row by row or with SELECT (experimental)",
    "sqlite_sql": "sqlite: the SELECT statements of `db.prepare(sql)`",
}
# Built-in types and runtime surfaces that need no import.
CORE_MODULES = {
    "result": "Result[T, E], in the prelude: Ok, Err, is_ok, is_err, value_or, expect",
    "string": "String methods",
    "list": "List methods (map, filter, reduce, sum)",
    "int": "Integer to_string",
    "float": "Float to_string",
    "float_text": "String.to_float and to_float_or: a Float from its text",
    "box": "Box[T]: checked single-owner heap box",
    "arena": "Arena allocation",
    "channel": "Channels for message passing between tasks",
    "mutex": "Mutex",
    "rwlock": "Read-write lock",
    "concurrency": "Pool, the worker pool behind spawn and parallel loops",
    "filehandle": "Low-level file handles",
    "ptr": "Raw pointers for FFI",
    "hashable": "Hashable interface for map keys",
    "tls": "TlsError: why a TLS operation failed, carried by the errors of http and websocket",
    "hint": "Hint.black_box to keep values from being optimized away",
    "map": "Map[K, V]: hash table (put, get, get_or, has, remove, keys, values)",
    "set": "Set[T]: hash set (add, has, remove, values)",
    "tls": "TlsError: the cause of a TLS failure, declared for a program that imports http or websocket",
}
# Large or specialised modules: listed under "Optional" and left out of
# llms-full.txt so it stays focused on the language.
OPTIONAL_MODULES = {
    "raylib": "Raylib bindings for graphics, input, and audio (large)",
    "ml": "Tensors, autograd and devices on LibTorch (large; experimental)",
    "ml_ops": "ml: the tensor operators generated from LibTorch's schemas (very large)",
    "ml_autograd": "ml: gradient modes, hooks and custom autograd functions",
    "ml_nn": "ml: modules, layers, losses and initialization",
    "ml_optim": "ml: optimizers and learning-rate schedulers",
    "ml_data": "ml: datasets, samplers, transforms and the data loader",
    "ml_serialize": "ml: archives and checkpoints in LibTorch's format",
    "ml_cuda": "ml: the memory counters of a CUDA device",
    "image_jpeg": "image: Jpeg, which reads and writes JPEG files",
    "image_webp": "image: Webp, which reads WebP files and writes lossless ones",
    "image_png": "image: Png, which reads and writes PNG files",
    "ml_jit": "ml: TorchScript modules exported from Python, and their values",
    "time_zones": "time: the generated table of the zones Zone.named knows (no declarations to call)",
    "regex_parse": "regex: the parser of the engine written in Iron (no declarations to call)",
    "regex_program": "regex: the compiler of the engine written in Iron (no declarations to call)",
    "regex_search": "regex: the searches of the engine written in Iron (no declarations to call)",
    "regex_engine": "regex: the engine written in Iron (no declarations to call)",
    "regex_unicode": "regex: the generated tables of the Unicode classes (no declarations to call)",
}

SUMMARY = (
    "Iron is a general-purpose, statically typed native language that compiles "
    "to C. It favors explicit control and readable code: no garbage collector, "
    "no operator overloading, no implicit conversions, and no package manager."
)

KEY_RULES = """\
Key rules for writing Iron (the language is in alpha; older examples online
may use removed syntax):

- Comments start with `//` (the older `--` is still accepted). Blocks use
  braces; no semicolons.
- `val` is immutable, `var` is mutable. A binding must be `var` to be
  reassigned, to have its fields written, or to call a mutating method.
- String interpolation: `"{name} has {hp} HP"`. Print with `println`.
- Methods are declared inside `object` blocks and use `self.`; constructors
  are `init` blocks. `match` arms use `->`.
- Multiple results use tuples: `func f() -> (Int, Int)` and `val (a, b) = f()`.
- Stdlib calls go through the capitalized module object after importing the
  lowercase module: `import io` then `IO.read_file(path)`.
- A failure the caller may need to tell apart is a `Result[T, E]`, declared
  for every program: `IO.read_file(path)` returns a `Result[String, IOError]`
  and `"42".to_int()` a `Result[Int, ParseError]`. Take it apart with
  `match r { Result.Ok(v) -> ...  Result.Err(e) -> ... }` or ask for a
  fallback by name (`"42".to_int_or(0)`, `r.value_or(d)`).
- No package manager: copy third-party Iron code into `vendor/`; `iron build`
  compiles it with the project.
"""


def module_path(name: str) -> Path:
    return STDLIB_DIR / f"{name}.iron"


def release_tag() -> str | None:
    """The release main descends from, or None in a checkout without tags."""
    found = subprocess.run(
        ["git", "describe", "--first-parent", "--tags", "--match", "v[0-9]*.[0-9]*.[0-9]*", "--abbrev=0"],
        cwd=REPO, capture_output=True, text=True)
    return found.stdout.strip() if found.returncode == 0 and found.stdout.strip() else None


def published(names, tag: str | None) -> list[str]:
    """The modules of a list the site publishes: those the release tag has.

    A module added after the release is listed here (so that unlisted() is
    satisfied) and published once a release has it. A checkout without tags
    publishes the working tree's modules, as module_source() does.
    """
    names = list(names)
    if not tag:
        return names
    return [name for name in names
            if subprocess.run(["git", "cat-file", "-e", f"{tag}:src/stdlib/{name}.iron"],
                              cwd=REPO, capture_output=True).returncode == 0]


def module_source(name: str, tag: str | None) -> str:
    """The module's declarations as the release has them."""
    if tag:
        shown = subprocess.run(["git", "show", f"{tag}:src/stdlib/{name}.iron"],
                               cwd=REPO, capture_output=True, text=True)
        if shown.returncode == 0:
            return shown.stdout
    return module_path(name).read_text()


def guide(path: Path) -> str:
    """A guide as the site shows it: without what is not released yet."""
    return released_view(path.read_text(encoding="utf-8"))


def cards() -> dict[str, str]:
    """The guide cards by topic, in reading order, each with its line of the
    index. scripts/check_guide_cards.py holds the index equal to the directory."""
    index = guide(CARDS / "index.md")
    return dict(re.findall(r"^- \[([a-z-]+)\]\([^)]+\): (.+)$", index, re.MULTILINE))


def card(topic: str) -> str:
    """A card as published: its links go to the pages beside it under /llms/,
    the manual by its contents page, and the notes for the doc tests are out."""
    text = guide(CARDS / f"{topic}.md").replace("(../language_definition.md", "(../manual/index.md")
    return re.sub(r"\n{3,}", "\n\n", re.sub(r"^<!-- doctest-.*-->\n", "", text, flags=re.MULTILINE))


def unlisted() -> list[str]:
    """Modules of src/stdlib and guides of the site that no list here names."""
    errors = []
    listed = {*PRIMARY_MODULES, *CORE_MODULES, *OPTIONAL_MODULES}
    for path in sorted(STDLIB_DIR.glob("*.iron")):
        if path.stem not in listed:
            errors.append(f"src/stdlib/{path.name} has no llms page: add it to a module list in scripts/build_llms.py")
    published = {p.name for p in (MANUAL, NETWORKING, JSON_GUIDE, CRYPTO, BORROW, MYSQL, PROJECTS,
                                  RAYLIB, SIMD, ML, FOREIGN, FAILURE)}
    for source in re.findall(r"source: '([^']+\.md)'", SITE_PAGES.read_text(encoding="utf-8")):
        if source not in published:
            errors.append(f"docs/{source} is a page of the site with no llms copy: add it to scripts/build_llms.py")
    return errors


def stdlib_page(name: str, tag: str | None = None) -> str:
    src = module_source(name, tag)
    header = f"# Iron stdlib: {name}\n\n"
    if name in PRIMARY_MODULES:
        header += f"Import with `import {name}`. "
    header += (
        "These are the declarations the compiler uses: an empty body means "
        "the implementation is in the C runtime.\n\n"
    )
    return header + "```iron\n" + src.rstrip() + "\n```\n"


def examples_page() -> str:
    parts = [
        "# Iron runnable examples\n",
        "Each example compiles with the latest release and runs with "
        "`iron run <file>` (`game.iron` opens a window).\n",
    ]
    for path in sorted(EXAMPLES_DIR.glob("*.iron")):
        parts.append(f"\n## {path.name}\n\n```iron\n{released_sample(path).rstrip()}\n```\n")
    return "".join(parts)


def link(path: str, title: str, desc: str) -> str:
    return f"- [{title}]({SITE_URL}/{path}): {desc}"


def llms_txt(tag: str | None = None) -> str:
    lines = [
        "# Iron",
        "",
        f"> {SUMMARY}",
        "",
        KEY_RULES.rstrip(),
        "",
        "## Docs",
        "",
        link("llms/reference.md", "Iron reference manual",
             "the complete language definition: lexical rules, types, "
             "expressions, statements, declarations, memory, concurrency, "
             "comptime, the standard library and every diagnostic code; "
             "every example is compiled in CI (HTML version at /docs/)"),
        link("llms/manual/index.md", "Reference manual by section",
             "the contents of the same manual, with a file for each numbered "
             "section: section 6.7 is /llms/manual/6.7.md"),
        link("llms/iron.md", "Iron language guide for LLMs",
             "syntax, objects, enums, memory, concurrency, stdlib usage, and "
             "known gaps; every example is compiled in CI"),
        link("llms/networking.md", "Networking guide",
             "TCP, UDP, DNS, HTTP/HTTPS, REST servers, WebSocket"),
        link("llms/json.md", "JSON guide",
             "JSON values, strict parsing, serialization, JsonWriter and "
             "JsonReader streaming, encoding your own types"),
        link("llms/crypto.md", "Cryptography guide",
             "binary data as String, hashing, HMAC and request signing, key "
             "derivation, password hashing, random numbers, authenticated "
             "encryption, RSA-OAEP, hex and base64"),
        link("llms/handling-failure.md", "Handling failure guide",
             "optionals, `Result` and panics; returning a `Result`, handling "
             "it with `match`, fallbacks, error enums, where to handle errors "
             "(HTML version at /handling-failure/)"),
        link("llms/borrow-checking.md", "Borrow checking guide",
             "the optional compile-time memory check: turning it on, reading "
             "its diagnostics, fixing the common reports, `--report-borrow`"),
        link("llms/mysql.md", "MySQL guide",
             "connecting, TLS and auth, prepared statements, typed results, "
             "transactions, connection pools, errors (HTML version at /mysql/)"),
        link("llms/examples.md", "Runnable examples", "small complete programs"),
        link("llms/guide.md", "Project guide",
             "iron init/build/run/check/test, iron.toml, vendoring "
             "(HTML version at /guide/)"),
        link("llms/simd.md", "SIMD guide",
             "`Simd[T, N]` and `Mask[T, N]`, scanning bytes, per-CPU copies "
             "of a function (HTML version at /simd/)"),
        link("llms/ml.md", "ml guide",
             "tensors, autograd, modules, optimizers, data loading and "
             "checkpoints on LibTorch; installing a backend "
             "(HTML version at /ml/)"),
        link("llms/foreign-libraries.md", "Foreign libraries guide",
             "binding a Windows DLL that calls back on its own threads, "
             "through a C adapter, and running it under Wine "
             "(HTML version at /foreign-libraries/)"),
        link("llms/raylib.md", "Raylib guide",
             "windows, 2D and 3D drawing, input, audio, shaders and the "
             "examples (HTML version at /raylib/, API reference at "
             "/raylib/reference/)"),
        "",
        "## Guide cards",
        "",
        "One short page per topic, with the rules, compiled examples and the "
        "commonest mistakes: read `language` first, then the card of the task.",
        "",
        *(link(f"llms/guide/{topic}.md", topic, line) for topic, line in cards().items()),
        "",
        "## Standard library",
        "",
    ]
    for modules in (PRIMARY_MODULES, CORE_MODULES):
        for name in published(modules, tag):
            lines.append(link(f"llms/stdlib/{name}.md", name, modules[name]))
    lines += ["", "## Optional", ""]
    lines.append(link("llms-full.txt", "llms-full.txt",
                      "the reference manual and every guide above except ml and the cards, the "
                      "stdlib declarations, and the examples in one file"))
    for name in published(OPTIONAL_MODULES, tag):
        lines.append(link(f"llms/stdlib/{name}.md", name, OPTIONAL_MODULES[name]))
    lines.append(link("raylib/reference/types.html", "Raylib API reference",
                      "fourteen HTML pages, one per category"))
    return "\n".join(lines) + "\n"


def llms_full_txt(pages: dict[str, str], tag: str | None = None) -> str:
    order = ["llms/reference.md", "llms/iron.md", "llms/networking.md",
             "llms/json.md", "llms/crypto.md", "llms/handling-failure.md",
             "llms/borrow-checking.md",
             "llms/mysql.md", "llms/guide.md",
             "llms/simd.md", "llms/foreign-libraries.md",
             "llms/raylib.md"]
    order += [f"llms/stdlib/{n}.md" for n in published((*PRIMARY_MODULES, *CORE_MODULES), tag)]
    order += ["llms/examples.md"]
    parts = [f"# Iron\n\n> {SUMMARY}\n\n{KEY_RULES}"]
    for key in order:
        parts.append(f"\n\n<!-- source: {SITE_URL}/{key} -->\n\n{pages[key].rstrip()}\n")
    return "".join(parts)


def build(site: Path) -> list[str]:
    tag = release_tag()
    if tag is None:
        print("llms: no release tag in this checkout: the stdlib pages show the working tree", file=sys.stderr)
    pages: dict[str, str] = {
        "llms/reference.md": guide(MANUAL),
        "llms/iron.md": guide(GUIDE),
        "llms/networking.md": guide(NETWORKING),
        "llms/json.md": guide(JSON_GUIDE),
        "llms/crypto.md": guide(CRYPTO),
        "llms/borrow-checking.md": guide(BORROW),
        "llms/mysql.md": guide(MYSQL),
        "llms/guide.md": guide(PROJECTS),
        "llms/simd.md": guide(SIMD),
        "llms/ml.md": guide(ML),
        "llms/foreign-libraries.md": guide(FOREIGN),
        "llms/handling-failure.md": guide(FAILURE),
        "llms/raylib.md": guide(RAYLIB),
        "llms/examples.md": examples_page(),
    }
    for topic in cards():
        pages[f"llms/guide/{topic}.md"] = card(topic)
    beside = {Path(rel).name for rel in pages if rel.count("/") == 1}
    for name, text in split_manual.pages(guide(MANUAL), beside).items():
        pages[f"llms/manual/{name}"] = text
    for name in published((*PRIMARY_MODULES, *CORE_MODULES, *OPTIONAL_MODULES), tag):
        pages[f"llms/stdlib/{name}.md"] = stdlib_page(name, tag)

    written = []
    for rel, text in pages.items():
        out = site / rel
        out.parent.mkdir(parents=True, exist_ok=True)
        out.write_text(text)
        written.append(rel)
    (site / "llms.txt").write_text(llms_txt(tag))
    (site / "llms-full.txt").write_text(llms_full_txt(pages, tag))
    written += ["llms.txt", "llms-full.txt"]
    return written


def check_links(site: Path) -> list[str]:
    """Every ironlang.dev link in llms.txt must resolve to a built file or an
    existing site page, and every link of a card or a section of the manual to
    a page beside it."""
    errors = []
    for page in sorted([*(site / "llms" / "guide").glob("*.md"), *(site / "llms" / "manual").glob("*.md")]):
        for target in re.findall(r"\]\(([^)#:]+\.md)[)#]", page.read_text(encoding="utf-8")):
            if not (page.parent / target).resolve().is_file():
                errors.append(f"broken link in {page.relative_to(site)}: {target}")
    for url in re.findall(r"\]\((https://ironlang\.dev/[^)]*)\)", (site / "llms.txt").read_text()):
        rel = url[len(SITE_URL) + 1:]
        target = site / rel
        if rel.endswith("/"):
            target = target / "index.html"
        committed = REPO / "docs" / "site" / "dist" / rel
        if rel.endswith("/"):
            committed = committed / "index.html"
        if not target.exists() and not committed.exists():
            errors.append(f"broken link in llms.txt: {url}")
    return errors


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--site", type=Path, default=REPO / "docs" / "site" / "dist")
    parser.add_argument("--check", action="store_true",
                        help="build into a temporary directory and verify links")
    args = parser.parse_args()

    missing = [p for p in (MANUAL, GUIDE, NETWORKING, JSON_GUIDE, CRYPTO, BORROW, MYSQL, PROJECTS,
                           RAYLIB, SIMD, ML, FOREIGN, CARDS / "index.md", EXAMPLES_DIR)
               if not p.exists()]
    missing += [module_path(n) for n in (*PRIMARY_MODULES, *CORE_MODULES, *OPTIONAL_MODULES)
                if not module_path(n).exists()]
    if missing:
        for p in missing:
            print(f"error: missing source {p.relative_to(REPO)}", file=sys.stderr)
        return 1

    if args.check:
        with tempfile.TemporaryDirectory() as tmp:
            site = Path(tmp)
            written = build(site)
            errors = check_links(site) + unlisted()
            size = (site / "llms-full.txt").stat().st_size
    else:
        written = build(args.site)
        errors = check_links(args.site)
        size = (args.site / "llms-full.txt").stat().st_size

    for e in errors:
        print(f"error: {e}", file=sys.stderr)
    if errors:
        return 1
    print(f"llms: wrote {len(written)} files (llms-full.txt {size // 1024} KiB)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
