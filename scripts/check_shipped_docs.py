#!/usr/bin/env python3
"""Check the documentation that ships with the compiler, as a user has it (#3247).

Runs `iron` against the documentation it finds (a build tree or an installed
prefix) and fails when

  - the documentation is not that of `iron --version`;
  - a module of src/stdlib has no signature file, or a file has no module;
  - a diagnostic code has no `iron explain` entry, or an entry has no code;
  - a topic, a module or an entry is listed and does not print;
  - the shipped text names a command, a flag, a topic, a module, a section of
    the manual or a code that does not exist, or links a file that is not there;
  - `iron init` does not write AGENTS.md, or a line AGENTS.md says not to write
    compiles.

Usage: check_shipped_docs.py IRON [IRONC] [--docs DIR]
  --docs: read the files from here instead of `iron guide --path` (for a test
  that breaks a copy).
"""

from __future__ import annotations

import argparse
import os
import re
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
FENCE = re.compile(r"^```(\w*)\n(.*?)^```", re.MULTILINE | re.DOTALL)
SPAN = re.compile(r"`([^`\n]+)`")
# A word in place of an argument: TOPIC, <module>, NAME.
PLACEHOLDER = re.compile(r"[A-Z][A-Z_.]*\Z|<.*|\[.*|\.\.\.")
# Words the text puts after `iron` that are not commands: a thread's name, and
# the command of a package manager, said not to exist.
NOT_COMMANDS = {("iron", "pool"), ("iron", "add")}

failures: list[str] = []


def run(*args: str | Path, cwd: str | Path | None = None) -> subprocess.CompletedProcess:
    return subprocess.run([str(a) for a in args], capture_output=True, text=True, encoding="utf-8",
                          errors="replace", cwd=cwd, timeout=120)


def rows(path: Path) -> list[list[str]]:
    return [line.split("\t") for line in path.read_text(encoding="utf-8").splitlines()]


class Commands:
    """What `iron` and `ironc` accept, from their own help."""

    def __init__(self, iron: Path, ironc: Path):
        self.subs: dict[str, set[str]] = {}
        self.flags: dict[tuple[str, str], set[str]] = {}
        for prog, binary in (("iron", iron), ("ironc", ironc)):
            text = run(binary, "--help").stdout
            listed = text.split("Subcommands:\n")[1].split("\n\n")[0]
            self.subs[prog] = {line.split()[0] for line in listed.splitlines()}
            shared = set(re.findall(r"^  (-[-\w]+)", text.split("Global flags:\n")[1].split("\n\n")[0], re.MULTILINE))
            for sub in self.subs[prog]:
                block = re.search(rf"^{prog} {sub}:\n((?:  .*\n?)*)", text, re.MULTILINE)
                self.flags[prog, sub] = shared | set(re.findall(r"^  (-[-\w]+)", block.group(1) if block else "", re.MULTILINE))
            self.flags[prog, ""] = shared | {"--json"}

    def problem(self, words: list[str], topics: set[str], modules: set[str], sections: set[str],
                codes: set[str]) -> str | None:
        prog, rest = words[0], words[1:]
        if not rest or PLACEHOLDER.match(rest[0]):
            return None
        sub = "" if rest[0].startswith("-") else rest.pop(0)
        if sub.endswith(".iron"):
            return f"`{prog}` takes a subcommand before a file"
        if (prog, sub) in NOT_COMMANDS:
            return None
        if sub and sub not in self.subs[prog]:
            return f"{prog} has no command '{sub}'"
        for word in rest:
            if word == "--":
                break
            flag = re.match(r"(-[-\w]+)", word)
            # -L<dir> and -l<name> go to the linker and are not in the help.
            if flag and not re.match(r"-[Ll]", word) and flag.group(1) not in self.flags[prog, sub]:
                return f"{prog} {sub} has no flag '{flag.group(1)}'"
        plain = [w for w in rest if not w.startswith("-")]
        if not plain or PLACEHOLDER.match(plain[0]):
            return None
        if sub == "explain" and plain[0] not in codes:
            return f"there is no diagnostic '{plain[0]}'"
        if sub == "guide":
            if plain[0] == "std":
                if len(plain) > 1 and not PLACEHOLDER.match(plain[1]) and plain[1] not in modules:
                    return f"the standard library has no module '{plain[1]}'"
            elif plain[0] == "manual" and len(plain) > 1 and not PLACEHOLDER.match(plain[1]):
                if plain[1] not in sections:
                    return f"the manual has no section '{plain[1]}'"
            elif plain[0] not in topics:
                return f"the guide has no topic '{plain[0]}'"
        return None


def commands_in(text: str) -> list[list[str]]:
    """Every `iron ...` and `ironc ...` a reader could type: in code spans and in
    the lines of sh and powershell blocks."""
    found = []
    for language, body in FENCE.findall(text):
        if language in ("sh", "bash", "powershell", "console"):
            found += [line.split("#")[0].strip() for line in body.splitlines()]
    found += [span.strip() for span in SPAN.findall(FENCE.sub("", text))]
    out = []
    for line in found:
        for part in re.split(r"&&|;|\|(?!\|)", line):
            part = re.sub(r"^(?:\$ |> )", "", part.strip())
            # `IRON_OFFLINE=1 iron build`
            part = re.sub(r"^(?:\w+=\S* +)+", "", part)
            words = part.split()
            # `iron = ">= 10"` is a line of iron.toml.
            if words and words[0] in ("iron", "ironc") and words[1:2] != ["="]:
                out.append(words)
    return out


def check_agents(iron: Path, ironc: Path, docs: Path, work: Path) -> None:
    made = run(iron, "init", "demo", cwd=work)
    written = work / "demo" / "AGENTS.md"
    shipped = (docs / "AGENTS.md").read_text(encoding="utf-8")
    if made.returncode != 0 or not written.is_file() or written.read_text(encoding="utf-8") != shipped:
        failures.append(f"iron init does not write the AGENTS.md that ships: {made.stderr.strip()}")
    program = next((body for language, body in FENCE.findall(shipped) if language == "iron"), "")
    lines = program.splitlines()
    marked = [i for i, line in enumerate(lines) if "// not: " in line]
    if len(marked) != 10:
        failures.append(f"AGENTS.md: {len(marked)} lines with `// not:`, the file promises ten")

    def refused(i: int) -> str | None:
        wrong = [*lines]
        wrong[i] = wrong[i].split("// not: ")[1]
        path = work / f"not_{i}.iron"
        path.write_text("\n".join(wrong) + "\n", encoding="utf-8")
        checked = run(ironc, "check", path)
        return None if checked.returncode != 0 else f"AGENTS.md says not to write `{wrong[i]}`, and it compiles"

    with ThreadPoolExecutor(4) as pool:
        failures.extend(filter(None, pool.map(refused, marked)))


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("iron", type=Path)
    parser.add_argument("ironc", type=Path, nargs="?", help="default: beside iron")
    parser.add_argument("--docs", type=Path)
    args = parser.parse_args()
    iron = args.iron.resolve()
    ironc = (args.ironc or iron.with_name("ironc" + iron.suffix)).resolve()

    where = run(iron, "guide", "--path")
    if where.returncode != 0:
        print(f"FAIL iron guide --path: {where.stderr.strip()}")
        return 1
    docs = (args.docs or Path(where.stdout.strip())).resolve()

    version = run(iron, "--version").stdout.split()[1]
    shipped_version = (docs / "VERSION").read_text(encoding="utf-8").strip()
    if version != shipped_version:
        failures.append(f"iron --version says {version} and the documentation {shipped_version}")

    modules = {path.stem for path in (ROOT / "src" / "stdlib").glob("*.iron")}
    pages = {path.stem for path in (docs / "std").glob("*.md")}
    listed = {row[0] for row in rows(docs / "std.tsv")}
    failures.extend(f"std: src/stdlib/{m}.iron has no signature file" for m in sorted(modules - pages))
    failures.extend(f"std: {m}.md is not a module of src/stdlib" for m in sorted(pages - modules))
    failures.extend(f"std: {m} is in only one of std.tsv and std/" for m in sorted(pages ^ listed))

    header = (ROOT / "src" / "diagnostics" / "diagnostics.h").read_text(encoding="utf-8")
    codes = {("W" if kind == "WARN" else "E") + f"{int(number):04d}"
             for kind, number in re.findall(r"^#define\s+IRON_(ERR|WARN)_[A-Z0-9_]+\s+(\d+)\b", header, re.MULTILINE)}
    entries = {path.stem for path in (docs / "diagnostics").glob("*.md")}
    failures.extend(f"explain: {c} has no entry (docs/diagnostics/)" for c in sorted(codes - entries))
    failures.extend(f"explain: {c} is not a code of the compiler" for c in sorted(entries - codes))

    topic_rows = rows(docs / "topics.tsv")
    names = {row[0]: row[1] for row in topic_rows}
    topics = set(names) | {alias for row in topic_rows for alias in row[2].split(",") if alias}

    # What is listed prints, whole.
    asked = [(("guide", name), docs / file) for name, file in names.items()]
    asked += [(("guide", "std", name), docs / "std" / f"{name}.md") for name in sorted(listed & pages)]
    sections = {path.stem for path in (docs / "manual").glob("*.md")} - {"index"}
    asked += [(("guide", "manual", number), docs / "manual" / f"{number}.md") for number in sorted(sections)]
    asked += [(("explain", code), docs / "diagnostics" / f"{code}.md") for code in sorted(entries & codes)]
    if args.docs is None:
        with ThreadPoolExecutor(4) as pool:
            for (words, path), got in zip(asked, pool.map(lambda a: run(iron, *a[0]), asked)):
                if got.returncode != 0 or got.stderr or got.stdout != path.read_text(encoding="utf-8"):
                    failures.append(f"iron {' '.join(words)} does not print {path.name}: {got.stderr.strip()}")

    # What the text names exists.
    commands = Commands(iron, ironc)
    texts = {str(path.relative_to(docs)): path.read_text(encoding="utf-8") for path in sorted(docs.rglob("*.md"))}
    screen = run(iron, "guide").stdout
    # There a command ends at two spaces.
    texts["the screen of iron guide"] = "\n".join(f"`{found}`" for found in re.findall(r"\biron(?: \S+)+", screen))
    count = 0
    for name, text in texts.items():
        for words in commands_in(text):
            count += 1
            problem = commands.problem(words, topics, modules, sections, codes)
            if problem:
                failures.append(f"{name}: `{' '.join(words)}`: {problem}")

    for name, text in texts.items():
        for link in re.findall(r"\]\(([\w./-]+\.md)(?:#[^)\s]*)?\)", FENCE.sub("", text)):
            if not (docs / name).parent.joinpath(link).is_file():
                failures.append(f"{name}: the link {link} has no file")

    with tempfile.TemporaryDirectory(prefix="iron-shipped-docs-") as work:
        check_agents(iron, ironc, docs, Path(work))

    for failure in failures:
        print(f"FAIL {failure}")
    print(f"check_shipped_docs: {len(names)} topics, {len(pages)} modules, {len(sections)} sections of the manual, {len(entries)} codes, "
          f"{count} commands named, {len(failures)} failures")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
