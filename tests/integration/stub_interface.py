#!/usr/bin/env python3
"""A library states the version of its C interface, and a program refuses another (#2824).

usage: stub_interface.py IRON IRONC CLANG SOURCE [--write]

1. The record. stub_interface/lib.iron is built as a library. The C prototypes
   of its functions and the layouts of the types they name are compared with
   stub_interface/interface.txt. A difference means that an archive built
   before the change does not fit a program built after it: raise
   IRON_LIBRARY_INTERFACE_VERSION (src/hir/stdlib_origin.h) by one, then
   write the record again with --write. When only lib.iron changed, the
   version stays.
   Not in the record: the functions of the runtime library that an archive
   calls. A change of their parameters needs a new version as well.
2. The refusal. A program is built with the stub as it is, with one that
   states no version, and with ones that state an older and a newer version.
"""
import os
import re
import shutil
import subprocess
import sys
import tempfile

args = [a for a in sys.argv[1:] if a != "--write"]
WRITE = "--write" in sys.argv
IRON, IRONC, CLANG, SOURCE = (os.path.abspath(a) for a in args)
HERE = os.path.join(SOURCE, "tests/integration/stub_interface")
RECORD = os.path.join(HERE, "interface.txt")
NAME = re.compile(r"\bIron_\w+")
# The functions of lib.iron, and not those of the standard library beside them.
OWN = re.compile(r"[\w\s*]*[ *]Iron_(_iron_lib|order|cased_)_\w+\(")


def fail(text):
    print(f"FAIL: {text}")
    sys.exit(1)


def run(cmd, cwd):
    p = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, errors="replace")
    return p.returncode, p.stdout + p.stderr


def built(cmd, cwd):
    rc, out = run(cmd, cwd)
    if rc:
        fail(f"{' '.join(cmd)}\n{out}")
    return out


def unnamed_structs(text):
    """The names that `typedef struct { ... } Name;` gives."""
    for at in re.finditer(r"\btypedef\s+(?:struct|union)\s*\{", text):
        depth, i = 1, at.end()
        while depth:
            depth += {"{": 1, "}": -1}.get(text[i], 0)
            i += 1
        name = re.match(r"\s*(Iron_\w+)\s*;", text[i:i + 200])
        if name:
            yield name.group(1)


def record(c_file, cwd):
    """The prototypes of the library, then every type they reach."""
    text = open(c_file).read()
    protos = set()
    for line in re.findall(r"^[A-Za-z].*[ *]Iron_\w+\(.*\);$", text, re.M):
        # How a body is compiled is not part of the call (iron_runtime.h).
        line = re.sub(r"\bIRON_NO_TRE(_WASM)? ", "", line)
        if OWN.match(line) and not re.match(r"(static|typedef|IRON_ARCHIVE_LOCAL)\b", line):
            protos.add(line)
    flags = ["-std=gnu17", "-w", f"-I{SOURCE}/src", f"-I{SOURCE}/src/vendor", c_file]
    plain = built([CLANG, "-E", "-P"] + flags, cwd)
    # clang prints the layout of a struct under its tag: one without a tag is
    # the only field of a struct made here.
    with open(c_file, "a") as f:
        f.write("".join(f"struct Of_{n} {{ {n} v; }};\n" for n in sorted(set(unnamed_structs(plain)))))
    dump = built([CLANG, "-Xclang", "-fdump-record-layouts-complete", "-fsyntax-only"] + flags, cwd)
    types = {}
    for block in dump.split("*** Dumping AST Record Layout\n")[1:]:
        lines = [l.rstrip() for l in block.split("\n") if re.match(r"\s*[\d:-]*\s*\|", l)]
        lines = [re.sub(r" at [^)]*\)", ")", l) for l in lines]
        head = re.search(r"\|\s*(?:struct|union)\s+(?:Of_)?(Iron_\w+)$", lines[0]) if lines else None
        if head:
            types.setdefault(head.group(1), "\n".join(lines))
    for body, name in re.findall(r"typedef\s+(enum\s*\w*\s*\{[^}]*\})\s*(Iron_\w+)\s*;", plain):
        types.setdefault(name, f"{' '.join(body.split())} {name}")
    for body, name in re.findall(r"typedef\s+([^;{}]*?[\s*])(Iron_\w+)\s*;", plain):
        body = " ".join(body.split())
        if body not in (f"struct {name}", f"union {name}"):
            types.setdefault(name, f"{body} {name}")
    wanted, seen = sorted({n for p in protos for n in NAME.findall(p)}), {}
    while wanted:
        name = wanted.pop()
        if name in types and name not in seen:
            seen[name] = types[name]
            wanted += NAME.findall(types[name])
    return "\n".join(sorted(protos)) + "\n\n" + "\n\n".join(seen[n] for n in sorted(seen)) + "\n"


header = open(os.path.join(SOURCE, "src/hir/stdlib_origin.h")).read()
version = int(re.search(r"#define IRON_LIBRARY_INTERFACE_VERSION (\d+)", header).group(1))
work = tempfile.mkdtemp(prefix="iron-stub-interface-")
try:
    lib = os.path.join(work, "lib")
    os.makedirs(os.path.join(lib, "src"))
    shutil.copy(os.path.join(HERE, "lib.iron"), os.path.join(lib, "src/lib.iron"))
    with open(os.path.join(lib, "iron.toml"), "w") as f:
        f.write('[package]\nname = "iface"\nversion = "0.1.0"\ntype = "lib"\n')
    built([IRON, "build", "--emit-c"], lib)
    now = f"version {version}\n\n" + record(os.path.join(lib, ".iron-build/libiface.a.c"), work)
    if now.count(");\n") < 30 or now.count("sizeof=") < 14:
        fail(f"the record is too small to be one:\n{now}")
    if WRITE:
        with open(RECORD, "w") as f:
            f.write(now)
    else:
        was = open(RECORD).read()
        if was != now:
            with open(os.path.join(work, "now.txt"), "w") as f:
                f.write(now)
            print(run(["diff", "-u", RECORD, os.path.join(work, "now.txt")], work)[1])
            fail("the C interface of a library is not the one on record. Raise "
                 "IRON_LIBRARY_INTERFACE_VERSION by one if it is the record's version, and write "
                 "the record with --write (see the head of this file)")

    built([IRON, "build"], lib)
    stub = open(os.path.join(lib, "target/iface.iron-stub")).read()
    line = f"-- iron-stub-abi: {version}\n"
    if stub.count(line) != 1:
        fail(f"the stub does not state its version:\n{stub[:300]}")
    program = 'func main() {\n    println("{text(\\"four\\")} {order(first())}")\n}\n'

    def verdict(what, text, want):
        name = os.path.join(work, "packed.iron")
        with open(name, "w") as f:
            f.write(f'-- @file: "iface.iron-stub" @line: 1 @lines: {text.count(chr(10))}\n{text}'
                    f'-- @file: "app.iron" @line: 1\n{program}')
        exe = os.path.join(work, "app")
        for mode in ("on", "off"):
            rc, out = run([IRONC, "build", f"--borrow-check={mode}", "--packed-source", name,
                           f"-L{lib}/target", "-liface", "-o", exe], work)
            if want is None:
                if rc:
                    fail(f"{what}, {mode}: refused\n{out}")
                if run([exe], work) != (0, "4 2\n"):
                    fail(f"{what}, {mode}: {run([exe], work)}")
            elif rc == 0 or len(re.findall(r"^error\[E0404\]", out, re.M)) != 1 or want not in out:
                fail(f"{what}, {mode}: not refused with E0404 and `{want}`\n{out}")

    verdict("the stub as built", stub, None)
    verdict("no version", stub.replace(line, ""), "does not state the version of the C interface")
    verdict("a newer version", stub.replace(line, f"-- iron-stub-abi: {version + 1}\n"),
            f"states version {version + 1} of the C interface")
    if version > 1:
        verdict("an older version", stub.replace(line, f"-- iron-stub-abi: {version - 1}\n"),
                "build the library again with this compiler")
    print("stub_interface OK")
finally:
    shutil.rmtree(work, ignore_errors=True)
