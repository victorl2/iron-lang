#!/usr/bin/env python3
"""The documentation as the site publishes it: what the latest release does.

docs/ on main describes main. ironlang.dev describes the latest release, so a
passage about something merged after that release is marked in the Markdown
source, and the site, the llms files and the released-compiler doc tests
leave it out until the next release is cut (docs/dev/site-and-releases.md):

  <!-- unreleased -->            text, code blocks, table cells or part of a
  ...                            line: on main only. The markers may sit on
  <!-- /unreleased -->           their own lines or inside one.

  <!-- released: old text -->    what the release does where main differs:
                                 hidden on GitHub, shown on the site. It may
                                 hold a code block that is not ```iron (the
                                 doc tests of main would compile that one);
                                 ```released iron is shown as ```iron.

A passage that opens after text on one line and closes before text on a
later line leaves that text as one line, so the sentence goes on where the
passage was.

A line that is left with nothing but table bars and spaces after its marked
part is removed, so a whole table row can be marked from inside its cells.

Usage:
  released_docs.py view FILE [--keep-lines]   the released view on stdout;
                                              for a site sample (.iron), the
                                              file as of the release tag
  released_docs.py check [FILE...]            markers are well formed
  released_docs.py list [FILE...]             every marked passage
  released_docs.py release [FILE...]          at a release: keep what was
                                              unreleased, drop the released
                                              alternatives, remove the markers
  released_docs.py tag                        the latest release tag
  released_docs.py lock [--update]            the published text is the text
                                              docs/site/released-text.lock
                                              holds (--update: record it)

The lock holds a hash of the released view of every site source. A passage
marked unreleased does not change it; a change to what the site publishes
does, so a pull request shows that change in the lock's diff and is checked
for it (docs/dev/site-and-releases.md, "What checks it").

Without FILE the commands cover every Markdown source the site renders.
"""

from __future__ import annotations

import argparse
import difflib
import hashlib
import re
import subprocess
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
LOCK = REPO / "docs" / "site" / "released-text.lock"

OPEN = "<!-- unreleased -->"
CLOSE = "<!-- /unreleased -->"
RELEASED = re.compile(r"<!-- released:[ \n](.*?)[ \n]?-->", re.DOTALL)
TOKEN = re.compile(r"<!-- /?unreleased -->")
# A marker written almost right would be an ordinary comment: shown nowhere,
# and its passage published.
NEAR_MISS = re.compile(r"<!--\s*/?\s*(?:unreleased|released)\b[^>]*-->", re.IGNORECASE)
FENCE = re.compile(r"^(```|~~~)")
IRON_FENCE = re.compile(r"^(```|~~~)\s*iron\b")
# An Iron block of the release, inside <!-- released: -->.
RELEASED_IRON = re.compile(r"^(```|~~~)released iron\b", re.MULTILINE)
ONLY_BARS = re.compile(r"^[|\s]*$")


def site_sources() -> list[Path]:
    """Every Markdown file the site or the llms files publish.

    The pages are read from the site's own table (docs/site/src/site.ts), so
    a page added there is checked without being listed here as well.
    """
    docs = REPO / "docs"
    table = (docs / "site" / "src" / "site.ts").read_text(encoding="utf-8")
    names = re.findall(r"^\s*source: '([^']+\.md)'", table, re.MULTILINE)
    if not names:
        raise SystemExit("released_docs: docs/site/src/site.ts names no page source")
    names.append("llms/iron.md")
    names += sorted(f"guide/{p.name}" for p in (docs / "guide").glob("*.md"))
    names += sorted(str(p.relative_to(docs)) for p in docs.glob("*.md")
                    if OPEN in p.read_text(encoding="utf-8") and str(p.relative_to(docs)) not in names)
    missing = [name for name in names if not (docs / name).is_file()]
    if missing:
        raise SystemExit(f"released_docs: docs/site/src/site.ts names {', '.join(missing)}, which docs/ does not have")
    files = [docs / name for name in names]
    files += sorted((docs / "site" / "content" / "raylib-reference").glob("*.md"))
    return files


def latest_release_tag() -> str:
    """The release main descends from, as pages.yml names it."""
    result = subprocess.run(
        ["git", "describe", "--first-parent", "--tags", "--match", "v[0-9]*.[0-9]*.[0-9]*", "--abbrev=0"],
        cwd=REPO, capture_output=True, text=True)
    if result.returncode != 0:
        raise SystemExit("released_docs: no release tag is reachable (a shallow clone? fetch the tags)")
    return result.stdout.strip()


def released_sample(path: Path) -> str:
    """A sample of the site (docs/site/content/samples), or an example
    (docs/examples) that llms/examples.md prints, as the release has it.

    A .iron file cannot carry markers, and after a breaking library change no
    one text builds with both main and the release, so the site shows the
    file as of the latest release tag, as build_llms.py does for the stdlib.
    A sample the tag does not have, or a checkout without the tag, gives the
    working tree's text.
    """
    path = path.resolve()
    text = path.read_text(encoding="utf-8")
    try:
        tag = latest_release_tag()
    except SystemExit as error:
        print(f"{error}; {path.name} is shown as the working tree has it", file=sys.stderr)
        return text
    relative = path.relative_to(REPO).as_posix()
    shown = subprocess.run(["git", "show", f"{tag}:{relative}"], cwd=REPO, capture_output=True, text=True)
    return shown.stdout if shown.returncode == 0 else text


def problems(text: str) -> list[str]:
    """What is wrong with the markers of a document, by line."""
    errors = []
    depth_line = 0
    in_fence = False
    in_released = 0
    for number, line in enumerate(text.split("\n"), 1):
        if FENCE.match(line) and not in_released:
            in_fence = not in_fence
            continue
        if in_released:
            inside = line.split("-->")[0]
            if IRON_FENCE.match(line):
                errors.append(f"{number}: an iron block inside <!-- released: --> is compiled by the doc tests of main: "
                              "write ```released iron, which the released view shows as ```iron")
            if TOKEN.search(inside):
                errors.append(f"{number}: a marker inside <!-- released: -->")
            if "-->" not in line:
                continue
            # The rest of the line after the comment is ordinary text.
            in_released = 0
            line = line[line.find("-->") + 3:]
        if in_fence:
            if TOKEN.search(line):
                errors.append(f"{number}: a marker inside a code block is shown as code: mark the whole block")
            continue
        for near in NEAR_MISS.finditer(line):
            word = near.group(0)
            if word not in (OPEN, CLOSE) and not word.startswith("<!-- released:"):
                errors.append(f"{number}: {word} is not a marker: write {OPEN}, {CLOSE} or <!-- released: text -->")
        for token in TOKEN.finditer(line):
            if token.group(0) == OPEN:
                if depth_line:
                    errors.append(f"{number}: {OPEN} inside the passage opened on line {depth_line}")
                depth_line = number
            else:
                if not depth_line:
                    errors.append(f"{number}: {CLOSE} without {OPEN}")
                depth_line = 0
        start = line.rfind("<!-- released:")
        if start >= 0 and "-->" not in line[start:]:
            in_released = number
        if "<!-- released:" in line and depth_line and line.find("<!-- released:") > line.rfind(OPEN) > line.rfind(CLOSE):
            errors.append(f"{number}: <!-- released: --> inside an unreleased passage would never be shown")
    if depth_line:
        errors.append(f"{depth_line}: {OPEN} is never closed")
    if in_released:
        errors.append(f"{in_released}: <!-- released: is never closed")
    return errors


def _outside_fences(text: str):
    """Yield (is_code, part): fenced blocks whole, the text between them whole.

    A block inside <!-- released: --> is part of the text: it is the
    comment's, shown only by the released view.
    """
    part: list[str] = []
    in_fence = False
    in_released = False
    for line in text.split("\n"):
        if in_released:
            part.append(line)
            in_released = "-->" not in line
            continue
        if not in_fence:
            start = line.rfind("<!-- released:")
            if start >= 0 and "-->" not in line[start:]:
                part.append(line)
                in_released = True
                continue
        if FENCE.match(line):
            if not in_fence:
                if part:
                    yield False, "\n".join(part)
                part = [line]
                in_fence = True
            else:
                part.append(line)
                yield True, "\n".join(part)
                part = []
                in_fence = False
            continue
        part.append(line)
    if part:
        yield in_fence, "\n".join(part)


def released_view(text: str, keep_lines: bool = False) -> str:
    """The document as the release has it.

    With keep_lines every line keeps its number (removed lines are left
    empty), so a doc test reports the line of the source.
    """
    errors = problems(text)
    if errors:
        raise ValueError("; ".join(errors))
    out: list[str] = []
    hidden = False
    for is_code, part in _outside_fences(text):
        lines = part.split("\n")
        if is_code:
            out += [""] * len(lines) if hidden and keep_lines else ([] if hidden else lines)
            continue
        # The released alternatives first: their text is ordinary text from here on.
        if keep_lines:
            part = RELEASED.sub(lambda found: found.group(0)[len("<!-- released:"):-len("-->")], part)
        else:
            part = RELEASED.sub(lambda found: found.group(1), part)
        part = RELEASED_IRON.sub(r"\1iron", part)
        kept: list[str] = []
        # The kept line a passage opened in after text, while it is open.
        join_to: int | None = None
        for line in part.split("\n"):
            marked = hidden or TOKEN.search(line) is not None
            started_hidden = hidden
            pieces = []
            position = 0
            for token in TOKEN.finditer(line):
                if not hidden:
                    pieces.append(line[position:token.start()])
                hidden = token.group(0) == OPEN
                position = token.end()
            if not hidden:
                pieces.append(line[position:])
            rest = "".join(pieces)
            if marked and ONLY_BARS.match(rest):
                if keep_lines:
                    kept.append("")
                if not hidden:
                    join_to = None
                continue
            if started_hidden and join_to is not None:
                # The sentence goes on after the passage: one line, so that
                # "panics" and ". Map keys" read "panics. Map keys", and a
                # list item keeps its text.
                after = rest.lstrip()
                kept[join_to] = kept[join_to].rstrip() + ("" if after[:1] in ".,;:!?)]" else " ") + after
                if keep_lines:
                    kept.append("")
                if not hidden:
                    join_to = None
                continue
            kept.append(rest.rstrip() if marked else rest)
            join_to = len(kept) - 1 if hidden else None
        out += kept
    return "\n".join(out)


def at_release(text: str) -> str:
    """The source once the release is cut: everything in it is released."""
    errors = problems(text)
    if errors:
        raise ValueError("; ".join(errors))
    out: list[str] = []
    for is_code, part in _outside_fences(text):
        if is_code:
            out.append(part)
            continue
        part = re.sub(r"^[ \t]*" + RELEASED.pattern + r"[ \t]*\n", "", part, flags=re.DOTALL | re.MULTILINE)
        part = RELEASED.sub("", part)
        lines = []
        for line in part.split("\n"):
            if TOKEN.search(line):
                line = TOKEN.sub("", line)
                if not line.strip():
                    continue
                line = line.rstrip()
            lines.append(line)
        out.append("\n".join(lines))
    return "\n".join(out)


def marked_passages(text: str) -> list[tuple[int, str, str]]:
    """(line, kind, first words) of every marked passage."""
    found = []
    in_fence = False
    lines = text.split("\n")
    for number, line in enumerate(lines, 1):
        if FENCE.match(line):
            in_fence = not in_fence
        if in_fence:
            continue
        for token in TOKEN.finditer(line):
            if token.group(0) == OPEN:
                after = line[token.end():].split(CLOSE)[0].strip()
                if not after:
                    after = next((later.strip() for later in lines[number:number + 4] if later.strip()), "")
                found.append((number, "unreleased", after[:70]))
        for released in RELEASED.finditer(line):
            found.append((number, "released", released.group(1).strip()[:70]))
        if "<!-- released:" in line and not RELEASED.search(line):
            found.append((number, "released", line.split("<!-- released:")[1].strip()[:70]))
    return found


def _for_lock(view: str) -> str:
    """The view as the lock sees it: a marked paragraph leaves an empty line
    behind, and runs of empty lines (and spaces at the end of a line) render
    as one, so they do not count."""
    lines = [line.rstrip() for line in view.split("\n")]
    return re.sub(r"\n{3,}", "\n\n", "\n".join(lines)).strip("\n") + "\n"


def lock_text(files: list[Path] | None = None, repo: Path = REPO) -> str:
    """The lock of the published text: `sha256  path` of each released view."""
    lines = []
    for path in files if files is not None else site_sources():
        view = _for_lock(released_view(path.read_text(encoding="utf-8")))
        lines.append(f"{hashlib.sha256(view.encode('utf-8')).hexdigest()}  {path.relative_to(repo).as_posix()}")
    return "\n".join(lines) + "\n"


def _base_view(relative: str, repo: Path) -> tuple[str, str] | None:
    """The released view of a file at the merge base with origin/main, if that is here."""
    base = subprocess.run(["git", "merge-base", "HEAD", "origin/main"], cwd=repo, capture_output=True, text=True)
    if base.returncode != 0:
        return None
    commit = base.stdout.strip()
    old = subprocess.run(["git", "show", f"{commit}:{relative}"], cwd=repo, capture_output=True, text=True)
    if old.returncode != 0:
        return commit[:10], ""
    try:
        return commit[:10], released_view(old.stdout)
    except ValueError:
        return commit[:10], old.stdout


def lock_errors(recorded: str, files: list[Path] | None = None, repo: Path = REPO, tag: str | None = None) -> list[str]:
    """What differs between the recorded lock and the published text, with the advice."""
    files = files if files is not None else site_sources()
    want = dict(reversed(line.split("  ", 1)) for line in lock_text(files, repo).strip().split("\n"))
    have = dict(reversed(line.split("  ", 1)) for line in recorded.strip().split("\n") if "  " in line)
    release = tag or "the latest release"
    errors = []
    for relative in sorted(set(want) | set(have)):
        if want.get(relative) == have.get(relative):
            continue
        if relative not in want:
            errors.append(f"{relative} is in the lock and the site publishes no such file: "
                          "python3 scripts/released_docs.py lock --update")
            continue
        message = (f"the text the site publishes for {relative} changed. If it describes something {release} "
                   "does not do, mark it unreleased (docs/dev/site-and-releases.md). If it is a correction that "
                   f"is true of {release}, check it with the released compiler (python3 scripts/check_site_release.py) "
                   "and run python3 scripts/released_docs.py lock --update.")
        base = _base_view(relative, repo)
        if base is not None:
            commit, old = base
            new = released_view((repo / relative).read_text(encoding="utf-8"))
            diff = list(difflib.unified_diff(old.split("\n"), new.split("\n"), f"{relative} at {commit}",
                                             f"{relative} now", lineterm="", n=1))
            if diff:
                message += "\n  What the site would publish now, against the merge base with origin/main:\n" + \
                           "\n".join("    " + line for line in diff[:200])
                if len(diff) > 200:
                    message += f"\n    ... {len(diff) - 200} more lines"
        errors.append(message)
    return errors


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    commands = parser.add_subparsers(dest="command", required=True)
    view = commands.add_parser("view")
    view.add_argument("file", type=Path)
    view.add_argument("--keep-lines", action="store_true")
    for name in ("check", "list", "release"):
        commands.add_parser(name).add_argument("files", nargs="*", type=Path)
    commands.add_parser("tag")
    lock = commands.add_parser("lock")
    lock.add_argument("--update", action="store_true", help="record the published text")
    lock.add_argument("--check", action="store_true", help="compare with the lock (the default)")
    args = parser.parse_args()

    if args.command == "tag":
        print(latest_release_tag())
        return 0
    if args.command == "lock":
        try:
            if args.update:
                LOCK.write_text(lock_text(), encoding="utf-8")
                print(f"released_docs: {LOCK.relative_to(REPO)} records the published text of {len(site_sources())} files")
                return 0
            recorded = LOCK.read_text(encoding="utf-8") if LOCK.is_file() else ""
            try:
                tag = latest_release_tag()
            except SystemExit:
                tag = None
            errors = lock_errors(recorded, tag=tag)
        except ValueError as error:
            print(f"FAIL: released_docs: {error} (python3 scripts/released_docs.py check)", file=sys.stderr)
            return 1
        for error in errors:
            print(f"FAIL: {error}")
        if errors:
            return 1
        print(f"released_docs lock OK: the site publishes the text {LOCK.relative_to(REPO)} records")
        return 0
    if args.command == "view":
        try:
            if args.file.suffix == ".iron":
                sys.stdout.write(released_sample(args.file))
            else:
                sys.stdout.write(released_view(args.file.read_text(encoding="utf-8"), args.keep_lines))
        except ValueError as error:
            print(f"released_docs: {args.file}: {error}", file=sys.stderr)
            return 1
        return 0

    files = [path.resolve() for path in args.files] or site_sources()
    failed = 0
    count = 0
    for path in files:
        text = path.read_text(encoding="utf-8")
        shown = path.relative_to(REPO) if path.is_relative_to(REPO) else path
        errors = problems(text)
        for error in errors:
            print(f"FAIL: {shown}:{error}", file=sys.stderr)
        failed += len(errors)
        if errors:
            continue
        passages = marked_passages(text)
        count += len(passages)
        if args.command == "list":
            for line, kind, words in passages:
                print(f"{shown}:{line}: {kind}: {words}")
        elif args.command == "release" and passages:
            path.write_text(at_release(text), encoding="utf-8")
            print(f"{shown}: {len(passages)} passages are now released")
    if failed:
        return 1
    if args.command == "release":
        # What was unreleased is published from now on: that is the new lock.
        LOCK.write_text(lock_text(), encoding="utf-8")
        print(f"{LOCK.relative_to(REPO)} records the text published from now on")
    if args.command == "check":
        print(f"released_docs OK: {len(files)} files, {count} passages marked")
    elif args.command == "list" and not count:
        print("nothing is marked: the documentation describes the release")
    return 0


if __name__ == "__main__":
    sys.exit(main())
