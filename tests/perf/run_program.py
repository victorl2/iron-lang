"""Builds one Iron program with `ironc build --release` and runs it; the
output goes to standard output for the test's PASS_REGULAR_EXPRESSION.
What run_program.sh does, for the checks that also run on Windows.

Usage: run_program.py IRONC FILE.iron
"""
import os
from pathlib import Path
import subprocess
import sys
import tempfile


def main():
    ironc, source = (Path(arg).resolve() for arg in sys.argv[1:3])
    with tempfile.TemporaryDirectory(prefix="iron-perf-") as work:
        exe = Path(work) / (source.stem + (".exe" if os.name == "nt" else ""))
        built = subprocess.run([str(ironc), "build", "--release", "--borrow-check=off", str(source), "-o", str(exe)], cwd=work)
        if built.returncode != 0:
            return built.returncode
        return subprocess.run([str(exe)], cwd=work).returncode


if __name__ == "__main__":
    sys.exit(main())
