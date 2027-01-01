#!/usr/bin/env python3
"""Build the documentation that ships with the compiler (#3247).

The build runs this and the install rules copy the result to <prefix>/lib/docs,
so every release archive and every installer has it, and `iron guide` and
`iron explain` print it (src/project/guide.c). Everything is made from files of
the repository, for exactly the version that is built:

  VERSION               what `iron --version` prints
  topics.tsv            name, file, aliases, one line, group: what `iron guide` lists
  topics/<name>.md      `iron guide <name>`: the cards of docs/guide/ in the order
                        of its index.md (group `card`), then GUIDES (group `long`)
  manual/<number>.md    `iron guide manual <number>`: the reference manual by
                        section (scripts/split_manual.py); index.md, its contents
  std.tsv               module, how to get it, one line: `iron guide std`
  std/<module>.md       `iron guide std <module>`: its public declarations
  diagnostics/<code>.md `iron explain <code>`: the entries of docs/diagnostics/
  AGENTS.md             the file `iron init` writes (docs/llms/AGENTS.project.md)

The text describes main: a passage marked unreleased is kept, its released
alternative and the doctest directives are removed, and a link to a file that
is not shipped becomes a link to the repository.

Usage:
  build_docs.py --out DIR --version VERSION
  build_docs.py --sources      # the Markdown files it reads, one per line
"""

from __future__ import annotations

import argparse
import posixpath
import re
import shutil
import sys
from pathlib import Path

import build_llms
import split_manual
from released_docs import at_release

REPO = Path(__file__).resolve().parent.parent
DOCS = REPO / "docs"
CARDS = DOCS / "guide"
DIAGNOSTICS = DOCS / "diagnostics"
MANUAL = DOCS / "language_definition.md"
AGENTS = DOCS / "llms" / "AGENTS.project.md"
BLOB = "https://github.com/victorl2/iron-lang/blob/main/"

# Other words that find a card.
ALIASES = {
    "language": "syntax",
    "values-and-copies": "ownership, copies, moves",
    "borrow-checking": "borrow, borrow-checker",
    "failure": "errors, result, optionals",
    "concurrency": "tasks, threads, channels",
    "collections": "lists, maps, sets",
    "strings-and-bytes": "strings, bytes",
    "generics-and-interfaces": "generics, interfaces",
    "projects": "project, iron.toml, vendor",
    "testing": "tests",
    "ffi": "extern, c",
    "ml": "tensors, libtorch",
    "raylib": "graphics, games",
    "upgrading": "upgrade",
}
# The long guides, topic: (file under docs/, aliases, one line). One on the
# subject of a card is <card>-guide.
GUIDES = {
    "overview": ("llms/iron.md", "tour", "The whole language in one read"),
    "projects-guide": ("guide.md", "", "Every command and flag, iron.toml, libraries, vendored code"),
    "failure-guide": ("handling-failure.md", "", "T?, Result, try and panics: which one, and where to handle it"),
    "borrow-checking-guide": ("borrow-checking.md", "", "The borrow checker: its modes, reading its reports, fixing them"),
    "networking": ("networking.md", "http, tcp, websocket", "TCP, UDP, DNS, HTTP clients and servers, WebSocket"),
    "json": ("json.md", "", "JSON values, strict parsing, streaming, encoding your own types"),
    "crypto": ("crypto.md", "encoding, hashing", "Hashing, HMAC, passwords, random bytes, encryption, hex and base64"),
    "mysql": ("mysql.md", "mariadb, database", "MySQL and MariaDB: statements, typed results, transactions, pools"),
    "simd": ("simd.md", "", "Simd[T, N] and Mask[T, N], and copies of a function per CPU"),
    "foreign-libraries": ("foreign-libraries.md", "dll", "A Windows DLL that calls back on its own threads"),
    "raylib-guide": ("raylib.md", "", "2D and 3D drawing, input, audio and shaders in full"),
    "ml-guide": ("ml.md", "", "Autograd, modules, optimizers, data and checkpoints on LibTorch"),
}
MANUAL_LINE = "The reference manual: its contents; iron guide manual 6.7 prints a section"

NAME = re.compile(r"[a-z0-9][a-z0-9_-]*\Z")
ENTRY = re.compile(r"^- \[([a-z0-9-]+)\]\([^)]+\): (.+)$", re.MULTILINE)
FLAGS = re.compile(r"^<!-- doctest-flags: (.+?) -->$", re.MULTILINE)
COMMENT = re.compile(r"^[ \t]*<!--.*?-->[ \t]*\n", re.DOTALL | re.MULTILINE)
FENCE = re.compile(r"^(```|~~~)")
LINK = re.compile(r"(?<!!)\]\(([^)\s]+)\)")


def fail(message: str) -> None:
    raise SystemExit(f"build_docs: {message}")


def cards() -> dict[str, str]:
    """The cards by topic, in reading order, each with its line of the index.
    scripts/check_guide_cards.py holds the index equal to the directory."""
    return dict(ENTRY.findall(at_release((CARDS / "index.md").read_text(encoding="utf-8"))))


def entries() -> list[Path]:
    return sorted(DIAGNOSTICS.glob("*.md"))


def sources() -> list[Path]:
    """Every Markdown file whose text ships; the doc tests run over these."""
    return [*(CARDS / f"{name}.md" for name in cards()), *(DOCS / source for source, _, _ in GUIDES.values()),
            MANUAL, *entries(), AGENTS]


def outside_fences(text: str, change) -> str:
    """`text` with `change` applied to every run of lines outside code fences."""
    out: list[str] = []
    part: list[str] = []
    in_fence = False
    for line in text.splitlines(keepends=True):
        if FENCE.match(line):
            if not in_fence:
                out.append(change("".join(part)))
                part = []
            in_fence = not in_fence
            out.append(line)
        elif in_fence:
            out.append(line)
        else:
            part.append(line)
    out.append(change("".join(part)))
    return "".join(out)


class Targets:
    """Where a link goes: to a file that ships, by its path in the directory, or
    to the repository."""

    def __init__(self, files: dict[Path, str]):
        self.files = files
        _, sections = split_manual.split(at_release(MANUAL.read_text(encoding="utf-8")))
        self.sections = {anchor: s.number for s in sections for anchor in reversed(s.anchors)}

    def link(self, file: Path, fragment: str, page: str) -> str:
        if file == MANUAL:
            to, fragment = f"manual/{self.sections.get(fragment, 'index')}.md", ""
        elif file in self.files:
            to = self.files[file]
        else:
            return BLOB + file.relative_to(REPO).as_posix() + (f"#{fragment}" if fragment else "")
        return posixpath.relpath(to, posixpath.dirname(page)) + (f"#{fragment}" if fragment else "")


def shipped(path: Path, page: str, targets: Targets | None) -> str:
    """The text of a source as it ships in `page`. Without `targets` every link
    goes to the repository: the file is copied out of the directory."""
    text = at_release(path.read_text(encoding="utf-8"))

    def relink(match: re.Match) -> str:
        target, _, fragment = match.group(1).partition("#")
        if not target or re.match(r"[a-z]+:|/", target):
            return match.group(0)
        file = Path(posixpath.normpath((path.parent / target).as_posix()))
        if not file.exists():
            return match.group(0)      # not a link: `[f](x)` in a code span
        return f"]({(targets or Targets({})).link(file, fragment, page)})"

    return without_comments(text, lambda part: LINK.sub(relink, part))


def without_comments(text: str, change=lambda part: part) -> str:
    text = outside_fences(text, lambda part: change(COMMENT.sub("", part)))
    return re.sub(r"\n{3,}", "\n\n", text).strip("\n") + "\n"


# ── Signatures ──────────────────────────────────────────────────────────────

FUNC = re.compile(r"^\s*(?:pub\s+)?(?:(?:static|readonly|pure|threadsafe)\s+)*func\b")
BLOCK = re.compile(r"^\s*(?:init|drop|copy)\b[^:=]*\{")
DECL_NAME = re.compile(
    r"^\s*(?:pub\s+)?(?:(?:static|readonly|pure|threadsafe|extern|patch|nocopy)\s+)*"
    r"(?:func(?:\s*\[[^\]]*\]\s*\.)?|object|enum|interface|val|var)\s+(\w+)")


def private_names() -> tuple[set[str], set[tuple[str, str]]]:
    """What the compiler refuses to a program (src/analyzer/stdlib_private.c)."""
    table = (REPO / "src" / "analyzer" / "stdlib_private.c").read_text(encoding="utf-8")
    decls = table.split("BEGIN PRIVATE DECLS")[1].split("END PRIVATE DECLS")[0]
    fields = table.split("BEGIN PRIVATE FIELDS")[1].split("END PRIVATE FIELDS")[0]
    return (set(re.findall(r'"(\w+)"', decls)),
            set(re.findall(r'"(\w+)",\s*"(\w+)"', fields)))


def scan(line: str) -> tuple[int, int]:
    """(change of brace depth, position of the first `{` outside parentheses or -1);
    strings and comments do not count."""
    depth = parens = 0
    first = -1
    i = 0
    while i < len(line):
        c = line[i]
        if c == '"':
            i += 1
            while i < len(line) and line[i] != '"':
                i += 2 if line[i] == "\\" else 1
        elif line.startswith("//", i) or line.startswith("--", i):
            break
        elif c in "([":
            parens += 1
        elif c in ")]":
            parens -= 1
        elif c == "{":
            if first < 0 and parens <= 0:
                first = i
            depth += 1
        elif c == "}":
            depth -= 1
        i += 1
    return depth, first


def signatures(source: str) -> str:
    """A module's public declarations: bodies, private names and compiler hints removed."""
    private, private_fields = private_names()
    out: list[str] = []
    notes: list[str] = []      # comments waiting for the declaration they describe
    owner = ""                 # the object the lines are in
    depth = 0
    lines = iter(source.splitlines())
    for line in lines:
        stripped = line.strip()
        if stripped.startswith("//iron:"):
            continue
        if stripped.startswith("--"):
            line = line.replace("--", "//", 1)
        if not stripped or line.lstrip().startswith("//"):
            notes.append(line.rstrip())
            continue
        named = DECL_NAME.match(line)
        name = named.group(1) if named else ""
        # `JsonNative` and its like are the C entry points of a module.
        hidden = (name.startswith("_") or name.endswith("Native") or name in private
                  or (owner, name) in private_fields)
        is_func = FUNC.match(line) is not None
        change, brace = scan(line)
        if is_func or BLOCK.match(line) or hidden:
            head = [line.rstrip()]
            # A parameter list may go over several lines before the body opens.
            opens = brace >= 0
            level = change
            parens = line.count("(") - line.count(")")
            while (level > 0 or parens > 0) and (following := next(lines, None)) is not None:
                more, at = scan(following)
                if not opens:
                    head.append(following.rstrip())
                    parens += following.count("(") - following.count(")")
                    if at >= 0:
                        opens, brace = True, at
                level += more
            if hidden or not is_func and re.match(r"\s*(drop|copy)\b", line):
                # Its comment goes with it, not the paragraph before that.
                while notes and notes[-1]:
                    notes.pop()
                continue
            if opens:
                head[-1] = head[-1][:brace].rstrip()
            out += notes + head
            notes = []
            continue
        if depth == 0:
            owner = name
        depth += change
        if stripped == "}":
            while notes and not notes[-1]:
                notes.pop()
        out += notes + [line.rstrip()]
        notes = []
    text = "\n".join(out + notes)
    text = re.sub(r"\n[ \t]*//[ ─-]*──[^\n]*", "", text)          # section rules
    return re.sub(r"\n{3,}", "\n\n", text).strip("\n") + "\n"


def std_modules() -> dict[str, tuple[str, str]]:
    """module: (how to get it, one line) for every module of src/stdlib."""
    lists = {**build_llms.PRIMARY_MODULES, **build_llms.CORE_MODULES, **build_llms.OPTIONAL_MODULES}
    found = {}
    for path in sorted(build_llms.STDLIB_DIR.glob("*.iron")):
        name = path.stem
        if name not in lists:
            fail(f"src/stdlib/{path.name} is in no module list of scripts/build_llms.py: "
                 "add it there with one line that says what it is for")
        part = re.match(r"(\w+): ", lists[name])
        if "(no declarations to call)" in lists[name]:
            how = "internal"
        elif name in build_llms.CORE_MODULES:
            how = "built in"
        elif part and build_llms.module_path(part.group(1)).is_file():
            how = f"import {part.group(1)}"      # it comes with that module
        else:
            how = f"import {name}"
        found[name] = (how, lists[name])
    return found


def std_page(name: str, how: str, line: str) -> str:
    if how == "internal":
        return f"# {name}\n\n{line}\n"
    use = "No import is needed." if how == "built in" else f"Use it with `{how}`."
    return (f"# {name}\n\n{line}\n\n{use} These are the public declarations of this version, without bodies.\n\n"
            f"```text\n{signatures((build_llms.STDLIB_DIR / f'{name}.iron').read_text(encoding='utf-8'))}```\n")


# ── The files ───────────────────────────────────────────────────────────────

def topics() -> list[tuple[str, Path, str, str, str]]:
    """(name, source, aliases, one line, group) of every topic but the manual."""
    lines = cards()
    for name in ALIASES.keys() - lines.keys():
        fail(f"ALIASES names {name}, which is not a card of docs/guide/index.md")
    rows = [(name, CARDS / f"{name}.md", ALIASES.get(name, ""), line, "card") for name, line in lines.items()]
    rows += [(name, DOCS / source, aliases, line, "long") for name, (source, aliases, line) in GUIDES.items()]

    words = {"std": "the standard library", "manual": "the manual"}
    for name, path, aliases, _, _ in rows:
        for word in [name, *filter(None, (a.strip() for a in aliases.split(",")))]:
            if word == name and not NAME.match(word):
                fail(f"{path.relative_to(REPO)}: {word!r} cannot name a topic")
            if word in words:
                fail(f"{path.relative_to(REPO)}: the topic word {word!r} is already that of {words[word]} "
                     "(docs/guide/index.md, ALIASES and GUIDES of scripts/build_docs.py share one list)")
            words[word] = name
    return rows


def pages(version: str) -> dict[str, str]:
    """relative path: text, of everything that ships."""
    rows = topics()
    targets = Targets({**{path: f"topics/{name}.md" for name, path, _, _, _ in rows},
                       **{path: f"diagnostics/{path.name}" for path in entries()}})
    out = {"VERSION": version + "\n"}
    table = []
    for name, path, aliases, line, group in rows:
        out[f"topics/{name}.md"] = shipped(path, f"topics/{name}.md", targets)
        table.append((name, f"topics/{name}.md", ",".join(a.strip() for a in aliases.split(",")), line, group))
    table.append(("manual", "manual/index.md", "reference,spec", MANUAL_LINE, "long"))
    out["topics.tsv"] = "".join("\t".join(row) + "\n" for row in table)

    for name, text in split_manual.pages(at_release(MANUAL.read_text(encoding="utf-8"))).items():
        out[f"manual/{name}"] = without_comments(text)

    modules = std_modules()
    for name, (how, line) in modules.items():
        out[f"std/{name}.md"] = std_page(name, how, line)
    out["std.tsv"] = "".join(f"{name}\t{how}\t{line}\n" for name, (how, line) in modules.items())

    for path in entries():
        page = f"diagnostics/{path.name}"
        # What a program is compiled with is a comment in the source: say it
        # when it is not what a build does by itself.
        flags = FLAGS.search(path.read_text(encoding="utf-8"))
        text = shipped(path, page, targets)
        if flags and flags.group(1) != "--borrow-check=on":
            text = text.replace("```iron\n", f"Compiled with `{flags.group(1)}`:\n\n```iron\n", 1)
        out[page] = text

    out["AGENTS.md"] = shipped(AGENTS, "AGENTS.md", None)
    return out


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--out", type=Path)
    parser.add_argument("--version")
    parser.add_argument("--sources", action="store_true", help="list the Markdown files that ship")
    args = parser.parse_args()
    if args.sources:
        for path in sources():
            print(path.relative_to(REPO).as_posix())
        return 0
    if not args.out or not args.version:
        parser.error("--out and --version are required")
    written = pages(args.version)
    # A file whose source is gone must not stay behind.
    if args.out.exists():
        if any(args.out.iterdir()) and not (args.out / "VERSION").is_file():
            fail(f"{args.out} exists and is not a documentation directory")
        shutil.rmtree(args.out)
    for relative, text in written.items():
        path = args.out / relative
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding="utf-8", newline="\n")
    print(f"build_docs: {len(written)} files for {args.version}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
