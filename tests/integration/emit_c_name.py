#!/usr/bin/env python3
"""build --emit-c writes .iron-build/<name>.c on every system (#2025).

The C was named after the file the program is linked into. On Windows that
is <name>.exe, so `ironc build --emit-c probe.iron` wrote
.iron-build/probe.exe.c, and a test that read .iron-build/probe.c (as the
help and the manual name it) found nothing while the compiler had
succeeded. The name is the program's: the last component of the output,
without `.exe`.

Usage: emit_c_name.py IRONC
"""
import os
import subprocess
import sys
import tempfile

PROGRAM = 'func main() {\n    println("named")\n}\n'

# (arguments after `build --emit-c`, the one file .iron-build then holds)
CASES = [
    (["probe.iron"], "probe.c"),
    (["-o", "tool", "probe.iron"], "tool.c"),
    (["-o", "tool.exe", "probe.iron"], "tool.c"),
    (["-o", os.path.join("out", "Tool.EXE"), "probe.iron"], "Tool.c"),
    # A name that only ends like the suffix, and one that is nothing else.
    (["-o", "toolexe", "probe.iron"], "toolexe.c"),
    (["-o", ".exe", "probe.iron"], ".exe.c"),
]


def main():
    ironc = os.path.abspath(sys.argv[1])
    failures = 0
    for args, want in CASES:
        with tempfile.TemporaryDirectory(prefix="iron-emit-c-name-") as work:
            with open(os.path.join(work, "probe.iron"), "w", encoding="utf-8") as f:
                f.write(PROGRAM)
            os.mkdir(os.path.join(work, "out"))
            run = subprocess.run([ironc, "build", "--emit-c"] + args, cwd=work,
                                 capture_output=True, text=True,
                                 encoding="utf-8", errors="replace")
            build_dir = os.path.join(work, ".iron-build")
            wrote = sorted(os.listdir(build_dir)) if os.path.isdir(build_dir) else []
            if run.returncode != 0 or wrote != [want]:
                failures += 1
                print(f"FAIL: build --emit-c {' '.join(args)}: exit status "
                      f"{run.returncode}, .iron-build holds {wrote}, expected ['{want}']")
                print(run.stdout[-2000:], run.stderr[-2000:])
    if failures:
        return 1
    print(f"emit_c_name OK: {len(CASES)} outputs")
    return 0


if __name__ == "__main__":
    sys.exit(main())
