#!/usr/bin/env python3
"""C that builds on Linux and stops the build on macOS or Windows.

    portable_c.py ROOT

A pull request is built on Linux only, so these reached main and nothing
built there until the next Full CI:

- sprintf and vsprintf: Apple's SDK marks them deprecated, and a warning is
  an error (#3288, #3413). Use snprintf.
- a name the Windows SDK defines as a macro, such as `small` (char), in a
  file that includes its headers, directly or through a header of ours
  (#3647). Use another name.

The vendored sources are not looked at."""
import os
import re
import sys

DEPRECATED = re.compile(r"\bv?sprintf\s*\(")
# <rpcndr.h>, <minwindef.h>
MACRO = re.compile(r"\b(?:small|hyper|near|far)\b")
SDK = re.compile(r'#\s*include\s*<(?:winsock2|windows|ws2tcpip)\.h>', re.I)
OURS = re.compile(r'#\s*include\s*"([^"]+)"')
SKIP = re.compile(r'//[^\n]*|/\*.*?\*/|"(?:\\.|[^"\\\n])*"|\'(?:\\.|[^\'\\\n])*\'', re.S)


def blanked(text):
    """The code alone: comments and literals are spaces, lines are kept."""
    return SKIP.sub(lambda m: re.sub(r"[^\n]", " ", m.group(0)), text)


def findings(files):
    """files: {path below src: text} -> ["path:line: what"]"""
    has_sdk = {}

    def sdk(path):
        if path not in has_sdk:
            has_sdk[path] = False
            text = files[path]
            has_sdk[path] = bool(SDK.search(text)) or any(
                sdk(p) for name in OURS.findall(text)
                for p in (name, os.path.normpath(os.path.join(os.path.dirname(path), name))) if p in files)
        return has_sdk[path]

    out = []
    for path in sorted(files):
        for n, line in enumerate(blanked(files[path]).split("\n"), 1):
            if DEPRECATED.search(line):
                out.append(f"{path}:{n}: sprintf does not build on macOS; use snprintf")
            word = MACRO.search(line)
            if word and sdk(path):
                out.append(f"{path}:{n}: '{word.group(0)}' is a macro of the Windows SDK; use another name")
    return out


def main():
    src = os.path.join(sys.argv[1], "src")
    files = {}
    for d, subdirs, names in os.walk(src):
        subdirs[:] = [s for s in subdirs if s != "vendor"]
        for name in names:
            if name.endswith((".c", ".h")):
                path = os.path.join(d, name)
                with open(path, encoding="utf-8", errors="replace") as f:
                    files[os.path.relpath(path, src).replace(os.sep, "/")] = f.read()
    # The check itself: the two lines that stopped the builds, and near misses.
    probe = {"a.h": "#include <winsock2.h>\n", "x/a.c": '#include "a.h"\nuint8_t small[4096]; // small\n',
             "b.c": 'char *small; sprintf(o, "x");\nsnprintf(o, 2, "sprintf(small)");\n'}
    got = [f.split(": ")[0] for f in findings(probe)]
    if got != ["b.c:1", "x/a.c:2"]:
        sys.exit(f"portable_c: the check of the check found {got}")
    found = findings(files)
    print("\n".join(found) or f"portable_c OK ({len(files)} files)")
    return 1 if found or len(files) < 300 else 0


if __name__ == "__main__":
    sys.exit(main())
