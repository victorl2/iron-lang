#!/usr/bin/env python3
"""Does every C file of the Windows build still compile for Windows?

The Windows job of CI takes most of an hour and pull requests merge without
it, so a change that only breaks the Windows build is found on main (#1904:
a unit test was given a pthread condition variable, which the pthread shim
for Windows does not have). This check is the cheap part of that job: it
configures the tree for Windows with the MinGW-w64 cross compiler, which
makes CMake take every `if(WIN32)` branch and write the compile command of
every file the Windows build compiles, and then runs each command with
-fsyntax-only. Nothing is built or linked; with the two passes below about
forty seconds on the hosted runner.

What it finds: a name the Windows shims (src/util/os.h,
src/util/pthread_compat.h, tests/support/posix_test.h) do not provide, a
POSIX header included without its guard, and a syntax or type error inside
an `#ifdef _WIN32` branch. A second pass finds the keywords of a compiler
extension (`__int64`, `__ptr64`, `_inline`, `__forceinline` and their like)
in a file of the repository: the Windows build compiles with clang for the
MSVC target and -Wpedantic -Werror, which refuses them ("extension used"),
while MinGW-w64 defines most of them as macros, so its compiler never sees
them (#2250: `(__int64)offset` stopped the Windows build of main). That
pass runs the pinned clang for the Windows target as a preprocessor over
every compile command, with the MinGW-w64 headers to satisfy #include, so
clang itself decides what is an extension, in the branches the real build
takes; first it proves on probe files that it reports each keyword
MinGW-w64 hides. A third pass finds what the C library headers of MinGW-w64
have and the Windows SDK of the real build does not (<strings.h> and
strncasecmp stopped the Windows build of main for two days, #3054): it
compiles every C file of the repository again with those headers and names
(mingw_only_names.txt, measured against the SDK by mingw_only_names.py)
taken away, so the compiler says who still uses one, and it refuses a
parameter, a variable or a function that only the Windows branches leave
unused. What the check cannot
find: anything about linking or running, other warnings of the real build,
a name MinGW-w64 has and the SDK lacks outside the C library headers, and a
function both have with different parameters.
Other warnings are not looked at: the real build has its own.

usage: windows_syntax.py REPO_ROOT WORK_DIR [--unity DIR] [--jobs N]

  WORK_DIR     where the Windows configuration is written (kept between
               runs; it holds no build products)
  --unity DIR  the Unity sources of an existing build directory
               (<build>/_deps/unity-src), so that configuring downloads
               nothing
  --jobs N     compilers at a time (default 4)
  --clang PATH the clang of the extension keyword pass (default: the
               pinned one, at $IRON_TOOLCHAIN or ~/.iron/toolchain)

environment:
  IRON_MINGW_CC               the cross compiler
                              (default x86_64-w64-mingw32-gcc)
  IRON_REQUIRE_WINDOWS_SYNTAX=1  a missing cross compiler is a failure, not
                              a skipped check, and so is a missing pinned
                              clang (the pull request check sets it)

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

from mingw_only_names import LIBRARY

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


# The keywords of a compiler extension (Microsoft's `__int64`, `__ptr64`,
# `_inline`, `__forceinline` and their like, GNU's `typeof` and `asm` in a
# strict mode). The Windows build compiles with clang for the MSVC target
# and -Wpedantic -Werror, which refuses each of them ("extension used
# [-Wlanguage-extension-token]"); MinGW-w64 defines most of them as macros
# and its gcc accepts the rest, so the pass above never sees them (#2250).
# A list of names would trail what clang decides, so clang decides: it
# issues this diagnostic while preprocessing, which needs no Windows SDK,
# only headers to satisfy #include; the MinGW-w64 ones do. The target
# defines _WIN32 and _MSC_VER, so the same #if branches are taken as in
# the real build, and comments, strings and inactive branches are not
# looked at.
EXTENSION_FLAG = "-Wlanguage-extension-token"
EXTENSION_ADVICE = ("a keyword of a Microsoft or GNU extension, refused under "
                    "-Wpedantic -Werror on Windows; write the standard form "
                    "(long long or a <stdint.h> type, inline, a macro of "
                    "src/util/os.h)")

# One token of each kind that MinGW-w64 hides from its own compiler. The
# check proves on every run that it still reports each of them, so that a
# new clang or MinGW-w64 cannot turn it into a check that passes without
# looking.
HIDDEN_TOKENS = {
    "__int8": "__int8 a;",
    "__int16": "__int16 a;",
    "__int32": "__int32 a;",
    "__int64": "__int64 a;",
    "__ptr32": "int *__ptr32 a;",
    "__ptr64": "int *__ptr64 a;",
    "__w64": "typedef int __w64 a;",
    "__unaligned": "int *__unaligned a;",
    "__forceinline": "static __forceinline int a(void) { return 0; }",
    "_cdecl": "int _cdecl a(void);",
    "_stdcall": "int _stdcall a(void);",
    "_fastcall": "int _fastcall a(void);",
    "_inline": "static _inline int a(void) { return 0; }",
}
QUIET_PROBE = """#include <windows.h>
/* __int64 in a comment */
// __ptr64 in a line comment
static const char *a = "__int64 _inline in a string";
#ifndef _WIN32
__int64 b;
#endif
#if 0
static _inline int c(void) { return 0; }
#endif
int d(void) { return a[0]; }
"""


# What the Windows SDK lacks. The list has the headers and the names of
# MinGW-w64's C library that the SDK does not have. A directory searched
# first answers each such header with an error, and a file included before
# everything else reads the C library headers and then takes the names away:
# a macro is undefined, a function or a type gets a name nothing declares.
# A file or a shim that defines such a name itself (src/util/os.h has
# clock_gettime) defines and uses it under the new name and compiles. That
# file also hides a missing #include, which the first pass finds.
SDK_LIST = "mingw_only_names.txt"
SDK_SUFFIX = "_is_not_in_the_Windows_SDK"

# Not read before the file: a file that does not include them may use their
# names (`access` of io.h, which the MinGW-w64 sys/stat.h and fcntl.h
# include) for its own functions.
SDK_LATE = {"conio", "direct", "io", "process", "sys/stat", "fcntl"}

# What -Wall -Wextra -Werror of the real build refuses and only the branches
# Windows takes leave behind (`cut` of invoke_clang, #3513).
UNUSED = ["-Werror=unused-parameter", "-Werror=unused-variable", "-Werror=unused-function"]

# Each must be reported and the last must not, or the pass does not look.
SDK_PROBES = {
    "header": "#include <strings.h>\nint a;\n",
    "macro": "#include <string.h>\nint a(const char *b) { return strncasecmp(b, b, 1); }\n",
    "function": "#include <string.h>\nchar *a(char *b, char **c) { return strtok_r(b, b, c); }\n",
    "type": "#include <sys/types.h>\nssize_t a;\n",
    "unused": "int a(int b) {\n#ifndef _WIN32\n    return b;\n#endif\n    return 1;\n}\n",
    "quiet": """#include <string.h>
#ifndef _WIN32
#include <strings.h>
#endif
typedef long long ssize_t;
#define strcasecmp _stricmp
static char *strtok_r(char *a, const char *b, char **c) { return strtok_s(a, b, c); }
ssize_t a(char *b, char **c) { return strcasecmp(b, strtok_r(b, "strncasecmp", c)); }
""",
}


def sdk_list(repo):
    """(kind, name) of each header, macro and name the SDK does not have."""
    text = (repo / "scripts" / "ci" / SDK_LIST).read_text()
    return [tuple(line.split()) for line in text.splitlines() if not line.startswith("#")]


def sdk_headers(repo, work):
    """The arguments that make the MinGW-w64 headers say what the SDK's do."""
    overlay = work / "sdk-overlay"
    shutil.rmtree(overlay, ignore_errors=True)
    overlay.mkdir(parents=True)
    lines = [f"#include <{h}.h>" for h in LIBRARY if h not in SDK_LATE]
    for kind, name in sdk_list(repo):
        if kind == "header":
            header = overlay / name
            header.parent.mkdir(exist_ok=True)
            header.write_text(f"#error \"the Windows SDK has no <{name}>\"\n")
        elif kind == "macro":
            lines.append(f"#undef {name}")
        else:
            lines.append(f"#define {name} {name}{SDK_SUFFIX}")
    # src/util/os.h leaves out what MinGW-w64 has of its own.
    lines.append("#undef __MINGW32__")
    prelude = work / "sdk-prelude.h"
    prelude.write_text("\n".join(lines) + "\n")
    return ["-isystem", str(overlay), "-include", str(prelude),
            "-Werror=implicit-function-declaration"] + UNUSED


def sdk_pass(repo, work, args, cc, entries):
    """The number of files that use what the Windows SDK does not have;
    None when the pass misses its probes."""
    extra = sdk_headers(repo, work)
    probes = work / "sdk-probes"
    probes.mkdir(exist_ok=True)
    jobs = {}
    for name, text in SDK_PROBES.items():
        f = probes / f"{name}.c"
        f.write_text(text)
        jobs[name] = {"file": str(f), "directory": str(probes),
                      "command": f"{shlex.quote(cc)} -std=gnu17 -c {shlex.quote(str(f))}"}
    own = [e for e in entries.values()
           if e["file"].endswith(".c") and own_file(e["file"], repo)]
    failed = 0
    with concurrent.futures.ThreadPoolExecutor(max(1, args.jobs)) as pool:
        for name, (_, status, errors) in zip(jobs, pool.map(lambda e: check(e, extra), jobs.values())):
            if (status == 0) != (name == "quiet"):
                print(f"    probe {name}: " + ("; ".join(errors) or "not reported"))
                print("windows_syntax FAIL: the Windows SDK pass misses its probes; "
                      "the check would pass without checking")
                return None
        for file, status, errors in pool.map(lambda e: check(e, extra), own):
            if status == 0:
                continue
            failed += 1
            print(f"{os.path.relpath(file, repo)}: does not build with the Windows SDK")
            for line in errors[:8]:
                print("    " + line.replace(str(repo) + os.sep, "").replace(SDK_SUFFIX, ""))
    return failed


def find_clang(repo, given):
    """The pinned clang: the oracle is the compiler the Windows build uses."""
    if given:
        return given if Path(given).is_file() else None
    exe = ".exe" if os.name == "nt" else ""
    if os.environ.get("IRON_TOOLCHAIN"):
        bundle = Path(os.environ["IRON_TOOLCHAIN"])
    else:
        pins = (repo / "src" / "cli" / "toolchain_pins.h").read_text()
        llvm = re.search(r'#define IRON_TOOLCHAIN_LLVM +"([^"]+)"', pins)
        bundle_no = re.search(r'#define IRON_TOOLCHAIN_BUNDLE +"([^"]+)"', pins)
        if not llvm or not bundle_no:
            return None
        bundle = (Path.home() / ".iron" / "toolchain"
                  / f"{llvm.group(1)}-{bundle_no.group(1)}")
    clang = bundle / "bin" / ("clang" + exe)
    return str(clang) if clang.is_file() else None


def mingw_headers(cc):
    """The C library headers of MinGW-w64, without gcc's own intrinsics
    headers, which clang has its own of."""
    p = subprocess.run([cc, "-E", "-Wp,-v", "-x", "c", os.devnull],
                       capture_output=True, text=True)
    dirs, inside = [], False
    for line in p.stderr.splitlines():
        if line.startswith("#include <...> search starts here"):
            inside = True
        elif line.startswith("End of search list"):
            inside = False
        elif inside and line.startswith(" "):
            d = os.path.normpath(line.strip())
            parts = Path(d).parts
            if "include-fixed" in parts or ("lib" in parts and "gcc" in parts):
                continue
            dirs.append(d)
    return dirs


def extension_command(clang, headers, command):
    """The compile command as a preprocessing run of clang for Windows that
    reports extension keywords and nothing else."""
    args = syntax_command(command)[1:]
    args = [a for a in args if a not in ("-fsyntax-only", "-w")
            and not a.startswith("-O") and not a.startswith("-f")]
    out = [clang, "--target=x86_64-pc-windows-msvc", "-E", "-o", os.devnull,
           "-Wno-everything", EXTENSION_FLAG]
    for d in headers:
        out += ["-isystem", d]
    return out + args


DIAGNOSTIC = re.compile(r"^(.*?):(\d+):(\d+): (?:warning|error): .*\[" + EXTENSION_FLAG + r"\]")


def extension_hits(clang, headers, entry):
    """(file, line, column) of each extension keyword clang reports for one
    compile command, and the run's error lines when it did not preprocess."""
    p = subprocess.run(extension_command(clang, headers, entry["command"]),
                       cwd=entry["directory"], capture_output=True, text=True)
    hits = []
    for line in p.stderr.splitlines():
        m = DIAGNOSTIC.match(line)
        if m:
            path = Path(m.group(1))
            if not path.is_absolute():
                path = Path(entry["directory"]) / path
            hits.append((str(path), int(m.group(2)), int(m.group(3))))
    errors = []
    if p.returncode != 0:
        errors = [line for line in p.stderr.splitlines() if "error" in line][:5] \
            or p.stderr.splitlines()[-5:] or [f"clang exited with {p.returncode}"]
    return entry["file"], hits, errors


def self_check(clang, headers, work):
    """None when the pass reports every hidden token and nothing in a
    comment, a string or an inactive branch; otherwise what went wrong."""
    probes = work / "extension-probes"
    probes.mkdir(parents=True, exist_ok=True)
    jobs = []
    for token, line in HIDDEN_TOKENS.items():
        f = probes / f"probe{token}.c"
        f.write_text(f"#include <windows.h>\n#ifdef _WIN32\n{line}\n#endif\n")
        jobs.append((token, f))
    quiet = probes / "probe_quiet.c"
    quiet.write_text(QUIET_PROBE)
    jobs.append((None, quiet))
    problems = []
    for token, f in jobs:
        entry = {"file": str(f), "directory": str(probes),
                 "command": f"cc -std=gnu17 -c {shlex.quote(str(f))}"}
        _, hits, errors = extension_hits(clang, headers, entry)
        if errors:
            problems.append(f"{f.name} does not preprocess: " + "; ".join(errors))
        elif token is not None and not any(Path(h[0]) == f for h in hits):
            problems.append(f"{token} after <windows.h> under _WIN32 is not reported")
        elif token is None and hits:
            problems.append("a comment, a string or an inactive branch is reported: "
                            + ", ".join(f"line {h[1]}" for h in hits))
    return problems or None


def own_file(file, repo):
    """A file of the repository that is ours to change: not vendored, not
    fetched into a build directory."""
    try:
        relative = Path(file).resolve().relative_to(repo)
    except ValueError:
        return False
    parts = relative.parts
    return parts[0] in ("src", "tests") and "vendor" not in parts and "_deps" not in parts


def check(entry, extra=()):
    command = syntax_command(entry["command"])
    if extra:
        command.remove("-w")  # it would silence -Werror=... as well
    p = subprocess.run(command[:1] + list(extra) + command[1:], cwd=entry["directory"],
                       capture_output=True, text=True)
    errors = [line for line in p.stderr.splitlines() if "error" in line]
    if p.returncode != 0 and not errors:
        errors = p.stderr.splitlines()[-5:] or [f"the compiler exited with {p.returncode}"]
    return entry["file"], p.returncode, errors


def extension_pass(repo, work, args, cc, entries):
    """The number of files with an extension keyword or that clang cannot
    preprocess; None when the pass cannot run and must not be skipped."""
    clang = find_clang(repo, args.clang)
    if clang is None:
        if os.environ.get("IRON_REQUIRE_WINDOWS_SYNTAX") == "1":
            print("windows_syntax FAIL: the pinned clang is not installed and "
                  "IRON_REQUIRE_WINDOWS_SYNTAX=1 (scripts/toolchain/install.sh), "
                  "so extension keywords are not looked for")
            return None
        print("windows_syntax: extension keywords not looked for, no pinned "
              "clang (scripts/toolchain/install.sh)")
        return 0
    headers = mingw_headers(cc)
    if not headers:
        print(f"windows_syntax FAIL: {cc} names no C library headers")
        return None
    problems = self_check(clang, headers, work)
    if problems:
        for p in problems:
            print("    " + p)
        print("windows_syntax FAIL: the extension keyword pass misses its probes; "
              "the check would pass without checking")
        return None

    failed = 0
    seen = set()
    with concurrent.futures.ThreadPoolExecutor(max(1, args.jobs)) as pool:
        results = list(pool.map(lambda e: extension_hits(clang, headers, e),
                                entries.values()))
    for file, hits, errors in results:
        if errors:
            failed += 1
            print(f"{os.path.relpath(file, repo)}: clang for Windows cannot "
                  "preprocess it, so extension keywords are not looked for")
            for line in errors:
                print("    " + line.replace(str(repo) + os.sep, ""))
    by_file = {}
    for _, hits, _ in results:
        for path, line, col in hits:
            if (path, line, col) in seen or not own_file(path, repo):
                continue
            seen.add((path, line, col))
            by_file.setdefault(path, []).append((line, col))
    for path in sorted(by_file):
        failed += 1
        lines = Path(path).read_text(encoding="utf-8", errors="replace").splitlines()
        print(f"{os.path.relpath(path, repo)}: does not compile for Windows")
        for line, col in sorted(by_file[path])[:8]:
            text = lines[line - 1] if line <= len(lines) else ""
            token = re.match(r"\w+", text[col - 1:])
            name = token.group(0) if token else "?"
            print(f"    {os.path.relpath(path, repo)}:{line}:{col}: {name} is {EXTENSION_ADVICE}")
    return failed


def main():
    ap = argparse.ArgumentParser(add_help=False)
    ap.add_argument("repo")
    ap.add_argument("work")
    ap.add_argument("--unity")
    ap.add_argument("--jobs", type=int, default=4)
    ap.add_argument("--clang")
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
    tokens = extension_pass(repo, work, args, cc, entries)
    if tokens is None:
        return 1
    failed += tokens
    absent = sdk_pass(repo, work, args, cc, entries)
    if absent is None:
        return 1
    failed += absent
    if failed:
        print(f"windows_syntax FAIL: {failed} of {len(entries)} files do not "
              "compile for Windows (see scripts/ci/windows_syntax.py)")
        return 1
    print(f"windows_syntax OK: {len(entries)} files compile for Windows")
    return 0


if __name__ == "__main__":
    sys.exit(main())
