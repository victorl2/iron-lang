"""Every dynamic import() in the repository's JavaScript and TypeScript
takes a string literal or a file:// URL made by pathToFileURL.

Node's ESM loader reads the argument of import() as a URL. A POSIX
absolute path happens to work; a Windows path such as C:\\Users\\...\\x.mjs
is read as a URL with the scheme "c:" and refused
(ERR_UNSUPPORTED_ESM_URL_SCHEME). editors/vscode/test/vsix.test.mjs did
this, passed on Linux, and failed only in the Windows job of the release
workflow after the merge, so no development release was published (#2170).

A path computed at run time is imported as
`import(pathToFileURL(path).href)`, as docs/site/scripts/prerender.mjs does.

The scanner skips comments and the contents of strings, follows an
argument over several lines to its closing parenthesis, and runs its own
cases before it scans the repository.

Usage: test_node_import_paths.py REPO_ROOT"""
from pathlib import Path
import subprocess
import sys

EXTENSIONS = ("*.mjs", "*.cjs", "*.js", "*.jsx", "*.ts", "*.tsx", "*.mts", "*.cts")
# The previous significant character after which "/" starts a regular
# expression rather than a division.
REGEX_AFTER = set("(,=:[!&|?{};+-*%<>~^") | {""}


def _skip_string(text, i):
    """Index just past the string that starts at text[i] (a quote)."""
    quote = text[i]
    i += 1
    while i < len(text):
        c = text[i]
        if c == "\\":
            i += 2
            continue
        if c == quote:
            return i + 1
        if quote != "`" and c == "\n":
            return i + 1
        if quote == "`" and text.startswith("${", i):
            i = _skip_balanced(text, i + 2, "}")
            continue
        i += 1
    return i


def _skip_regex(text, i):
    i += 1
    in_class = False
    while i < len(text):
        c = text[i]
        if c == "\\":
            i += 2
            continue
        if c == "\n":
            return i
        if c == "[":
            in_class = True
        elif c == "]":
            in_class = False
        elif c == "/" and not in_class:
            return i + 1
        i += 1
    return i


def _skip_comment(text, i):
    """Index past the comment at text[i], or None when there is none."""
    if text.startswith("//", i):
        end = text.find("\n", i)
        return len(text) if end < 0 else end
    if text.startswith("/*", i):
        end = text.find("*/", i + 2)
        return len(text) if end < 0 else end + 2
    return None


def _skip_balanced(text, i, close):
    """Index just past the `close` that balances an opener before text[i]."""
    depth = 1
    while i < len(text):
        end = _skip_comment(text, i)
        if end is not None:
            i = end
            continue
        c = text[i]
        if c in "'\"`":
            i = _skip_string(text, i)
            continue
        if c in "([{":
            depth += 1
        elif c in ")]}":
            depth -= 1
            if depth == 0:
                return i + 1
        i += 1
    return i


def dynamic_imports(text):
    """Yield (line, argument) for every import(...) outside comments and strings."""
    i = 0
    prev = ""
    n = len(text)
    while i < n:
        end = _skip_comment(text, i)
        if end is not None:
            i = end
            continue
        c = text[i]
        if c in "'\"`":
            i = _skip_string(text, i)
            prev = c
            continue
        if c == "/" and prev in REGEX_AFTER:
            i = _skip_regex(text, i)
            prev = "/"
            continue
        if c.isalpha() or c in "_$":
            j = i
            while j < n and (text[j].isalnum() or text[j] in "_$"):
                j += 1
            word = text[i:j]
            before = text[i - 1] if i > 0 else ""
            if word == "import" and before != ".":
                k = j
                while k < n and text[k] in " \t\r\n":
                    k += 1
                if k < n and text[k] == "(":
                    close = _skip_balanced(text, k + 1, ")")
                    yield text.count("\n", 0, i) + 1, text[k + 1:close - 1].strip()
                    i = close
                    prev = ")"
                    continue
            # After a keyword such as return or typeof a "/" starts a regex.
            prev = "" if word in ("return", "typeof", "case", "do", "else", "in", "of", "void") else "a"
            i = j
            continue
        if not c.isspace():
            prev = c
        i += 1


def is_literal(argument):
    arg = argument.rstrip(",").strip()
    if len(arg) < 2 or arg[0] not in "'\"`" or arg[-1] != arg[0]:
        return False
    if _skip_string(arg, 0) != len(arg):
        return False
    return not (arg[0] == "`" and "${" in arg)


def accepted(argument):
    return is_literal(argument) or "pathToFileURL(" in argument


def rejected_sites(text):
    return [(line, arg) for line, arg in dynamic_imports(text) if not accepted(arg)]


CASES = [
    # (source, number of import() calls found, number rejected)
    ("const m = await import(outfile);", 1, 1),
    ("const m = await import(join(a, b));", 1, 1),
    ("const m = await import(\n  join(dir,\n       'x.mjs'));", 1, 1),
    ("const m = await import(`${dir}/x.mjs`);", 1, 1),
    ("const m = await import(\"./x.js\");", 1, 0),
    ("const m = await import('./x.js');", 1, 0),
    ("const m = await import(`./x.js`);", 1, 0),
    ("type T = import('vscode').Uri;", 1, 0),
    ("const m = await import(pathToFileURL(p).href);", 1, 0),
    ("const m = await import(\n  pathToFileURL(join(a, 'b.js')).href);", 1, 0),
    ("// const m = await import(x);", 0, 0),
    ("/* await import(x) */ const y = 1;", 0, 0),
    ("/** @type {import(x).T} */", 0, 0),
    ("const s = 'await import(x)';", 0, 0),
    ("const s = `call import(x) later`;", 0, 0),
    ("const here = import.meta.url;", 0, 0),
    ("import { a } from './a.js';\nimport b from 'b';", 0, 0),
    ("obj.import(x);", 0, 0),
    ("const r = /import\\(x\\)/; await import(y);", 1, 1),
    ("const q = a / 2; const s = 'b'; await import(z);", 1, 1),
]


def self_test():
    failed = []
    for source, found, rejected in CASES:
        got_found = len(list(dynamic_imports(source)))
        got_rejected = len(rejected_sites(source))
        if (got_found, got_rejected) != (found, rejected):
            failed.append(f"  {source!r}: found {got_found}, rejected {got_rejected}; "
                          f"expected {found} and {rejected}")
    if failed:
        print("FAIL: the scanner is wrong on its own cases:")
        print("\n".join(failed))
        sys.exit(1)


def main():
    root = Path(sys.argv[1]).resolve()
    self_test()
    names = subprocess.run(["git", "-C", str(root), "ls-files", "-z", "--", *EXTENSIONS],
                           check=True, capture_output=True, text=True).stdout.split("\0")
    files = [name for name in names if name]
    sites = 0
    found = []
    for name in files:
        path = root / name
        if not path.is_file():
            continue
        text = path.read_text(encoding="utf-8", errors="replace")
        lines = text.splitlines()
        for line, arg in dynamic_imports(text):
            sites += 1
            if not accepted(arg):
                found.append(f"{name}:{line}: {lines[line - 1].strip()}")
    if len(files) < 40 or sites < 5:
        print(f"FAIL: only {len(files)} files and {sites} dynamic imports under {root}; "
              "the check would pass without checking")
        sys.exit(1)
    if found:
        print("\n".join(found))
        print(f"FAIL: {len(found)} of {sites} dynamic imports take a path that is not a string "
              "literal; Node refuses a Windows absolute path there. Use "
              "import(pathToFileURL(path).href) (see tests/ci/test_node_import_paths.py)")
        sys.exit(1)
    print(f"node_import_paths OK: {sites} dynamic imports in {len(files)} files")


if __name__ == "__main__":
    main()
