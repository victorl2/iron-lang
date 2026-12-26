#!/usr/bin/env python3
"""Writes scripts/ci/mingw_only_names.txt: what the C library headers of
MinGW-w64 have and those of the Windows SDK do not (#3054).

test_windows_syntax compiles with the MinGW-w64 headers; the real Windows
build uses the SDK's. The list is what the check takes away from the first
to make them say what the second say. It changes when a header of either
side does, which is rare, so it is written by hand-run and committed. The
SDK side needs a Windows machine with the Visual Studio build tools:

  1. on Linux:    mingw_only_names.py probe OUT_DIR --clang CLANG
     writes OUT_DIR/probe.c (one line for each name MinGW-w64 declares) and
     OUT_DIR/names.json
  2. on Windows, in a Developer Command Prompt, with clang:
       clang -std=gnu17 -w -ferror-limit=0 -D_CRT_NONSTDC_NO_DEPRECATE
             -D_CRT_SECURE_NO_WARNINGS -fsyntax-only probe.c 2> probe.log
  3. on Linux:    mingw_only_names.py list OUT_DIR PROBE_LOG > the list
"""
import argparse
import json
from pathlib import Path
import re
import subprocess
import sys

# The C library of the SDK (the UCRT and the CRT headers beside it).
LIBRARY = """assert complex ctype errno fcntl fenv float inttypes io limits
locale malloc math process direct search setjmp share signal stdarg stdbool
stddef stdint stdio stdlib string sys/locking sys/stat sys/timeb sys/types
sys/utime time uchar wchar wctype conio memory""".split()
# POSIX headers MinGW-w64 has beside it. None of them is in the SDK.
POSIX = """dirent ftw getopt libgen pthread sched semaphore strings
sys/file sys/param sys/time sys/unistd unistd utime""".split()


def includes(headers):
    return "".join(f"#include <{h}.h>\n" for h in headers)


def run_clang(clang, root, source, *args):
    p = subprocess.run([clang, "--target=x86_64-w64-mingw32", "-std=gnu17", "-w",
                        "-isystem", root, *args, "-x", "c", "-"],
                       input=source, capture_output=True, text=True)
    if p.returncode:
        sys.exit(p.stderr)
    return p.stdout


def probe(out, clang, root):
    names = {}
    tree = json.loads(run_clang(clang, root, includes(LIBRARY + POSIX),
                                "-fsyntax-only", "-Xclang", "-ast-dump=json"))
    for d in tree["inner"]:
        name = d.get("name", "")
        kind = {"FunctionDecl": "value", "VarDecl": "value",
                "TypedefDecl": "type", "RecordDecl": "struct"}.get(d["kind"])
        # An identifier with a leading underscore is the implementation's.
        if name and kind and not name.startswith("_"):
            names.setdefault(name, kind)
    macros = run_clang(clang, root, includes(LIBRARY + POSIX), "-E", "-dM")
    plain = run_clang(clang, root, "", "-E", "-dM")
    for name in re.findall(r"^#define ([A-Za-z]\w*)", macros, re.M):
        # Include guards and settings of the headers themselves stay.
        own = re.search(r"_H$|^(MINGW|WINPTHREAD|WIN_PTHREADS)|_DEFINED$", name)
        if not own and f"#define {name} " not in plain:
            # A name can be both: strncasecmp is, by the optimization level.
            names[name] = "macro+" + names[name] if name in names else "macro"

    lines = ["#include <winsock2.h>", "#include <ws2tcpip.h>", "#include <windows.h>",
             includes(LIBRARY)]
    for i, (name, kind) in enumerate(sorted(names.items())):
        if kind.startswith("macro"):
            # Known as a macro, or as a function the SDK declares (a macro
            # with arguments may be one there).
            lines.append(f"#ifndef {name}\nvoid p{i}(void) {{ (void)&{name}; }} /*{name}*/\n#endif")
        elif kind == "value":
            lines.append(f"#ifndef {name}\nvoid p{i}(void) {{ (void){name}; }} /*{name}*/\n#endif")
        else:
            spelled = f"struct {name}" if kind == "struct" else name
            lines.append(f"unsigned long long p{i}(void) {{ return sizeof({spelled}); }} /*{name}*/")
    out.mkdir(parents=True, exist_ok=True)
    (out / "probe.c").write_text("\n".join(lines) + "\n")
    (out / "names.json").write_text(json.dumps(names))


def write_list(out, log):
    names = json.loads((out / "names.json").read_text())
    source = (out / "probe.c").read_text().splitlines()
    absent = set()
    for line, message in re.findall(r"probe\.c:(\d+):\d+: error: (.*)", log.read_text()):
        name = re.search(r"/\*(\w+)\*/", source[int(line) - 1])
        if not name:
            sys.exit(f"probe.c:{line}: {message}")
        if re.search(r"undeclared|incomplete type", message):
            absent.add(name.group(1))
    print("# Written by scripts/ci/mingw_only_names.py; do not edit. What the C")
    print("# library headers of MinGW-w64 have and the Windows SDK does not.")
    for h in POSIX:
        print(f"header {h}.h")
    for name in sorted(absent):
        if names[name].startswith("macro"):
            print("macro", name)
        if names[name] != "macro":
            print("name", name)


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="mode", required=True)
    p = sub.add_parser("probe")
    p.add_argument("out", type=Path)
    p.add_argument("--clang", required=True)
    p.add_argument("--headers", default="/usr/x86_64-w64-mingw32/include")
    p = sub.add_parser("list")
    p.add_argument("out", type=Path)
    p.add_argument("log", type=Path)
    a = ap.parse_args()
    if a.mode == "probe":
        probe(a.out, a.clang, a.headers)
    else:
        write_list(a.out, a.log)


if __name__ == "__main__":
    main()
