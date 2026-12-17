#!/usr/bin/env python3
"""Does every C file of the Windows build still compile for Windows?

The Windows job of CI takes most of an hour and pull requests merge without
it, so a change that only breaks the Windows build is found on main (#1904:
a unit test was given a pthread condition variable, which the pthread shim
for Windows does not have). This check is the cheap part of that job: it
configures the tree for Windows with the MinGW-w64 cross compiler, which
makes CMake take every `if(WIN32)` branch and write the compile command of
every file the Windows build compiles, and then runs each command with
-fsyntax-only. Nothing is built or linked; about fifteen seconds.

What it finds: a name the Windows shims (src/util/os.h,
src/util/pthread_compat.h, tests/support/posix_test.h) do not provide, a
POSIX header included without its guard, a syntax or type error inside an
`#ifdef _WIN32` branch, and a type keyword of the Microsoft extension
(`__int64` and its like) in a file of the repository: the Windows build
compiles with -Wpedantic -Werror, where clang refuses the token ("extension
used"), and MinGW-w64 defines it as a macro, so its compiler never sees it
(#2250: `(__int64)offset` stopped the Windows build of main). What it
cannot find: anything about linking or
running, and a difference between the MinGW-w64 headers and the Windows
SDK the real build uses (MinGW-w64 has a few POSIX names the SDK lacks).
Warnings are not looked at: the real build has its own.

usage: windows_syntax.py REPO_ROOT WORK_DIR [--unity DIR] [--jobs N]

  WORK_DIR     where the Windows configuration is written (kept between
               runs; it holds no build products)
  --unity DIR  the Unity sources of an existing build directory
               (<build>/_deps/unity-src), so that configuring downloads
               nothing
  --jobs N     compilers at a time (default 4)

environment:
  IRON_MINGW_CC               the cross compiler
                              (default x86_64-w64-mingw32-gcc)
  IRON_REQUIRE_WINDOWS_SYNTAX=1  a missing cross compiler is a failure, not
                              a skipped check (the pull request check sets
                              it)

Exit status: 0 every file compiles; 1 a file does not, or the tree cannot
be configured for Windows; 77 skipped, there is no cross compiler; 2 usage.
"""
import argparse
import concurrent.futures
import json
import os
from pathlib import Path
import shlex
import re
import shutil
import subprocess
import sys

# Arguments of a compile command that name outputs, or turn warnings into
# errors: the check writes nothing and judges errors only.
DROP_WITH_VALUE = {"-o", "-MF", "-MT", "-MQ"}
DROP = {"-c", "-MD", "-MMD", "-MP", "-pedantic", "-pedantic-errors"}


def syntax_command(command):
    out = []
    skip = False
    for arg in shlex.split(command):
        if skip:
            skip = False
            continue
        if arg in DROP_WITH_VALUE:
            skip = True
            continue
        if arg in DROP or arg.startswith("-Werror") or arg.startswith("-W"):
            continue
        out.append(arg)
    return out[:1] + ["-fsyntax-only", "-w"] + out[1:]


# The type keywords of the Microsoft extension. clang for Windows reports
# each use under -Wpedantic ("extension used
# [-Wlanguage-extension-token]"), an error in this build; `long long` and
# the <stdint.h> types are the same types.
EXTENSION_TYPE = re.compile(r"\b__int(8|16|32|64)\b")
COMMENT_OR_STRING = re.compile(
    r"/\*.*?\*/|//[^\n]*|\"(?:\\.|[^\"\\\n])*\"|'(?:\\.|[^'\\\n])*'", re.S)


def extension_tokens(text):
    """(line, token) of each Microsoft type keyword in C source text,
    comments and string literals aside."""
    blank = COMMENT_OR_STRING.sub(lambda m: re.sub(r"[^\n]", " ", m.group(0)), text)
    return [(blank.count("\n", 0, m.start()) + 1, m.group(0))
            for m in EXTENSION_TYPE.finditer(blank)]


def own_file(file, repo):
    """A file of the repository that is ours to change: not vendored, not
    fetched into a build directory."""
    try:
        relative = Path(file).resolve().relative_to(repo)
    except ValueError:
        return False
    parts = relative.parts
    return parts[0] in ("src", "tests") and "vendor" not in parts and "_deps" not in parts


def check(entry):
    p = subprocess.run(syntax_command(entry["command"]), cwd=entry["directory"],
                       capture_output=True, text=True)
    errors = [line for line in p.stderr.splitlines() if "error" in line]
    if p.returncode != 0 and not errors:
        errors = p.stderr.splitlines()[-5:] or [f"the compiler exited with {p.returncode}"]
    return entry["file"], p.returncode, errors


def main():
    ap = argparse.ArgumentParser(add_help=False)
    ap.add_argument("repo")
    ap.add_argument("work")
    ap.add_argument("--unity")
    ap.add_argument("--jobs", type=int, default=4)
    try:
        args = ap.parse_args()
    except SystemExit:
        print(__doc__, file=sys.stderr)
        return 2
    repo = Path(args.repo).resolve()
    work = Path(args.work).resolve()

    cc = os.environ.get("IRON_MINGW_CC", "x86_64-w64-mingw32-gcc")
    if not shutil.which(cc):
        if os.environ.get("IRON_REQUIRE_WINDOWS_SYNTAX") == "1":
            print(f"windows_syntax FAIL: {cc} is not installed and "
                  "IRON_REQUIRE_WINDOWS_SYNTAX=1 (install mingw-w64)")
            return 1
        print(f"windows_syntax SKIP: no {cc} (install mingw-w64 to run it)")
        return 77

    work.mkdir(parents=True, exist_ok=True)
    configure = ["cmake", "-S", str(repo), "-B", str(work), "-G", "Ninja",
                 "-DCMAKE_SYSTEM_NAME=Windows", f"-DCMAKE_C_COMPILER={cc}",
                 # The cross compiler, not the pinned toolchain: the bundle
                 # has no Windows headers of its own.
                 "-DIRON_SYSTEM_COMPILER=ON",
                 "-DCMAKE_EXPORT_COMPILE_COMMANDS=ON"]
    if args.unity and (Path(args.unity) / "src" / "unity.h").is_file():
        configure.append(f"-DFETCHCONTENT_SOURCE_DIR_UNITY={Path(args.unity).resolve()}")
    p = subprocess.run(configure, capture_output=True, text=True)
    commands_file = work / "compile_commands.json"
    if p.returncode != 0 or not commands_file.is_file():
        print((p.stdout + p.stderr)[-4000:])
        print("windows_syntax FAIL: the tree does not configure for Windows")
        return 1

    # One command per source file: a file compiled into several programs is
    # compiled the same way in each, up to the program's own definitions.
    entries = {}
    for entry in json.loads(commands_file.read_text()):
        entries.setdefault(entry["file"], entry)
    if len(entries) < 100:
        print(f"windows_syntax FAIL: only {len(entries)} files in the Windows "
              "configuration; the check would pass without checking")
        return 1

    failed = 0
    with concurrent.futures.ThreadPoolExecutor(max(1, args.jobs)) as pool:
        for file, status, errors in pool.map(check, entries.values()):
            if status == 0:
                continue
            failed += 1
            print(f"{os.path.relpath(file, repo)}: does not compile for Windows")
            for line in errors[:8]:
                print("    " + line.replace(str(repo) + os.sep, ""))
            if len(errors) > 8:
                print(f"    ... and {len(errors) - 8} more")
    for file in sorted(entries):
        if not own_file(file, repo):
            continue
        try:
            text = Path(file).read_text(encoding="utf-8", errors="replace")
        except OSError:
            continue
        found = extension_tokens(text)
        if found:
            failed += 1
            print(f"{os.path.relpath(file, repo)}: does not compile for Windows")
            for line, token in found[:8]:
                print(f"    line {line}: {token} is a Microsoft extension, refused "
                      "under -Wpedantic -Werror; write long long or a <stdint.h> type")
    if failed:
        print(f"windows_syntax FAIL: {failed} of {len(entries)} files do not "
              "compile for Windows (see scripts/ci/windows_syntax.py)")
        return 1
    print(f"windows_syntax OK: {len(entries)} files compile for Windows")
    return 0


if __name__ == "__main__":
    sys.exit(main())
