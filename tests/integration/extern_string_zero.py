#!/usr/bin/env python3
"""A String that holds a zero byte stops the program when it is passed to
an `extern func` (#2448, #2489).

The C function takes a `const char *` and reads up to the first zero byte.
Before, a string with one inside arrived cut short and nothing said so:
`cLen("a\\0b")` answered 1 for a string of 3 bytes. Now the call panics
with the Iron line, the position of the zero byte and the length, in the
development, release and debug builds, wherever the string comes from (a
literal, a string built at run time, short or long, a parameter, a field,
the second String argument, a call through a function value). A string
without a zero byte is passed as before.

Usage: extern_string_zero.py IRONC
"""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent / "extern_string_zero"
TIMEOUT = 600
MESSAGE = "iron: a String that holds a zero byte was passed to an extern func"

# (case, the line of zero.iron that makes the call, offset of the zero byte, length)
STOPS = [
    ("literal", 30, 1, 3),
    ("first", 32, 0, 3),
    ("last", 34, 2, 3),
    ("heap", 37, 97, 102),
    ("built", 39, 2, 5),
    ("second", 41, 1, 3),
    ("param", 19, 1, 3),
    ("field", 46, 2, 5),
    # Through a function value the call is made by the function the compiler
    # wrote for the value: the site is where that value was first made.
    ("value", 27, 1, 3),
]

failures = []


def fail(what, run=None):
    failures.append(what)
    print(f"FAIL: {what}")
    if run is not None:
        print(run.stdout[-2000:], run.stderr[-2000:])


def sh(command, cwd, env=None):
    return subprocess.run([str(c) for c in command], cwd=cwd, capture_output=True, text=True,
                          encoding="utf-8", errors="replace", timeout=TIMEOUT, env=env)


def main():
    ironc = Path(sys.argv[1]).resolve()
    exe = ".exe" if os.name == "nt" else ""
    tc = Path(subprocess.check_output([str(ironc), "toolchain", "path"], text=True).strip()) / "bin"
    with tempfile.TemporaryDirectory(prefix="iron-extern-zero-") as temp:
        work = Path(temp).resolve()
        for command in ([tc / f"clang{exe}", "-std=gnu17", "-O2", "-c", HERE / "len.c", "-o", "len.o"],
                        [tc / f"llvm-ar{exe}", "rcs", "liblen.a", "len.o"]):
            run = sh(command, work)
            if run.returncode != 0:
                fail("building len.c", run)
                return
        for mode in ([], ["--release"], ["--debug"]):
            name = (mode[0][2:] if mode else "development")
            program = work / f"zero_{name}{exe}"
            run = sh([ironc, "build", *mode, f"-L{work}", "-llen", HERE / "zero.iron", "-o", program], work)
            if run.returncode != 0:
                fail(f"{name}: zero.iron does not build", run)
                continue
            run = sh([program, "plain"], work)
            if run.returncode != 0 or run.stdout != "3 97 0 6 201\n4 4\n":
                fail(f"{name}: strings without a zero byte", run)
            for case, line, offset, length in STOPS:
                run = sh([program, case], work)
                want = [MESSAGE, f"zero.iron:{line}", f"zero byte at: {offset} length: {length}"]
                if run.returncode == 0 or run.stdout or any(w not in run.stderr for w in want):
                    fail(f"{name} {case}: expected a stop with {want[1:]}", run)
            run = sh([program, "literal"], work, env={**os.environ, "IRON_PANIC_FORMAT": "json"})
            try:
                report = json.loads(run.stderr.strip().splitlines()[-1])
            except (ValueError, IndexError):
                report = {}
            if (report.get("panic") != "extern_string_zero_byte" or report.get("offset") != 1
                    or report.get("length") != 3 or report.get("site", {}).get("line") != 30):
                fail(f"{name}: the JSON form of the panic", run)
    if failures:
        print(f"extern_string_zero: {len(failures)} failure(s)")
        return 1
    print(f"extern_string_zero OK ({len(STOPS)} stops in each of 3 builds)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
