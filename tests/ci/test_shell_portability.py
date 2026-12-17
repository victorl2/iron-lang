#!/usr/bin/env python3
"""No shell script of the repository uses a spelling only GNU tools take (#2243).

The macOS job runs in Full CI only, hours after a pull request merged, and
the tools of macOS are the BSD ones. A script written on Linux with a
spelling they refuse fails there, or worse: `paste -sd' '` with no file
prints its usage on macOS and nothing else, so nine scripts that compared
two texts made that way compared an empty text with an empty text and
passed for weeks, and the tenth (test_match_value, which runs with
`set -e`) stopped the release. This check is the cheap part of the macOS
job: it reads every tracked `.sh` file and fails on a spelling of this
list, each of which has a spelling both families take.

  paste with no file    BSD paste requires a file; write `paste -sd' ' -`
  sed -i with no suffix BSD sed takes the next word as the suffix; write
                        to a second file and move it
  grep -P               BSD grep has no Perl expressions; use -E

What it cannot find: a difference in what a tool prints, and anything in a
script that is not a `.sh` file.

Usage: test_shell_portability.py SOURCE_DIR
"""

import re
import subprocess
import sys
from pathlib import Path

SKIPPED = ("src/vendor/", "node_modules/")


def commands(text, name):
    """The words after each command `name` in a script, one list for each
    use: up to the end of the command (an unquoted `|`, `;`, `&`, newline
    or the `)` that closes the substitution it is in)."""
    text = text.replace("\r\n", "\n").replace("\\\n", "\1")    # a continued line, still counted
    found = []
    for match in re.finditer(r"(?<![\w./$\-{'\"])" + re.escape(name) + r"(?=[ \t])", text):
        start = match.start()
        line_start = text.rfind("\n", 0, start) + 1
        before = text[line_start:start]
        if "#" in before and before.count("'") % 2 == 0 and before.count('"') % 2 == 0:
            continue    # in a comment
        # A command word: at the start of a line or after an operator.
        if before.strip("\1 \t") and not re.search(r"(\||;|&|\(|`|\bthen|\bdo|\belse|\bif|\belif|\bwhile|\buntil|\{|!)[\s\1]*$", before):
            continue
        words, word, quote, depth = [], "", None, 0
        i = match.end()
        while i < len(text):
            c = text[i]
            if quote:
                if c == quote:
                    quote = None
                else:
                    word += c
                    if c == "\\" and quote == '"' and i + 1 < len(text):
                        i += 1
                        word += text[i]
            elif c in "'\"":
                quote = c
                word += "\0"    # a quoted empty word is still a word
            elif c == "(":
                depth += 1
                word += c
            elif c == ")" and depth > 0:
                depth -= 1
                word += c
            elif depth == 0 and c in "|;&)\n`":
                break
            elif depth == 0 and c in " \t\1":
                if word:
                    words.append(word.replace("\0", ""))
                word = ""
            else:
                word += c
            i += 1
        if word:
            words.append(word.replace("\0", ""))
        found.append((text.count("\n", 0, start) + text.count("\1", 0, start) + 1, words))
    return found


def paste_without_file(words):
    i = 0
    while i < len(words):
        w = words[i]
        if re.match(r"[0-9]*[<>]", w):
            # A redirection is not a file operand, nor is its target.
            i += 1 if re.fullmatch(r"[0-9]*(<|>|>>)&?", w) is None else 2
            continue
        if w == "-" or not w.startswith("-"):
            return False
        if w == "--":
            return i + 1 >= len(words)
        if re.fullmatch(r"-s*d", w):
            i += 1      # the list of delimiters is the next word
        i += 1
    return True


def sed_in_place_without_suffix(words):
    return any(re.fullmatch(r"-[a-zA-Z]*i", w) for w in words) or "--in-place" in words


def grep_perl(words):
    for w in words:
        if w == "--":
            break
        if w == "--perl-regexp" or re.fullmatch(r"-[a-zA-Z]*P[a-zA-Z]*", w):
            return True
        if not w.startswith("-"):
            break
    return False


RULES = (
    ("paste", paste_without_file,
     "paste has no file: BSD paste prints its usage; write `paste ... -`"),
    ("sed", sed_in_place_without_suffix,
     "sed -i has no suffix: BSD sed takes the next word as one; write to a second file"),
    ("grep", grep_perl,
     "grep -P: BSD grep has no Perl expressions; use -E"),
)


def problems(text):
    found = []
    for name, rule, message in RULES:
        for line, words in commands(text, name):
            if rule(words):
                found.append((line, message))
    return sorted(found)


SELF_TEST = (
    # (script, the lines that must be reported)
    ("x=$(grep -o a f | paste -sd' ')\n", [1]),
    ("x=$(grep -o a f | paste -sd' ' \\\n  | sed 's/a/b/')\n", [1]),
    ("f | sort | paste -sd' '\n", [1]),
    ("x=$(a \\\n  | b \\\n  | paste -sd' ')\n", [3]),
    ("paste -s -d ' '\n", [1]),
    ("x=\"$(sort f | paste -sd' ')\"\n", [1]),
    ("x=$(grep -o a f | paste -sd' ' -)\n", []),
    ("regex=\"^($(paste -sd'|' \"$names_file\"))\\$\"\n", []),
    ("x=$(printf '%s' \"$a\" | paste -sd, -)\n", []),
    ("paste a b > c\n", []),
    ("paste -sd' ' < f\n", [1]),
    ("# copy and paste the line\necho 'paste -sd'\n", []),
    ("sed -i 's/a/b/' f\n", [1]),
    ("sed -E -i 's/a/b/' f\n", [1]),
    ("sed -i.bak 's/a/b/' f\nsed 's/-i/x/' f\n", []),
    ("if grep -qP '\\d+' f; then :; fi\n", [1]),
    ("pgrep -P \"$1\"\ngrep -q -- -P f\ngrep -E 'a|b' -P\n", []),
)


def self_test():
    wrong = []
    for script, expected in SELF_TEST:
        got = [line for line, _ in problems(script)]
        if got != expected:
            wrong.append(f"self-test: {script!r}: reported lines {got}, expected {expected}")
    return wrong


def main(argv):
    if len(argv) != 1:
        print(__doc__)
        return 2
    root = Path(argv[0])
    wrong = self_test()
    listed = subprocess.run(["git", "-C", str(root), "ls-files", "-z", "--", "*.sh"],
                            stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
    if listed.returncode == 0 and listed.stdout:
        names = [n for n in listed.stdout.decode().split("\0") if n]
    else:
        # A source tree that is not a checkout (a release archive).
        names = sorted(p.relative_to(root).as_posix() for p in root.rglob("*.sh")
                       if "build" not in p.relative_to(root).parts[0])
    names = [n for n in names if not any(part in n for part in SKIPPED)]
    count = 0
    for name in names:
        path = root / name
        if not path.is_file():
            continue
        count += 1
        for line, message in problems(path.read_text(encoding="utf-8", errors="replace")):
            wrong.append(f"{name}:{line}: {message}")
    if count < 100:
        wrong.append(f"only {count} shell scripts were read")
    if wrong:
        print("\n".join(wrong))
        print(f"shell_portability FAILED: {len(wrong)} problems (tests/ci/test_shell_portability.py says why)")
        return 1
    print(f"shell_portability OK: {count} scripts, {len(SELF_TEST)} self-test cases")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
