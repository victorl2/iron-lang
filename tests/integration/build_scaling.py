"""Checks that the work of `ironc build` follows the size of the program.

    python3 tests/integration/build_scaling.py build/ironc [--functions N] [--max-ratio R]

Generates a program of N functions that call each other and one of 2N, writes
the C of each (`--emit-c`, no C compiler) under callgrind, and compares the
instructions. Twice the functions are twice the work: a lookup that walks
every function of the program for each call takes four times (#3489).
A ratio of runs of one binary does not move with load. Exits with 77 when valgrind is not installed.
"""
import argparse
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path


def program(n):
    out = ["object Cell {\n    var total: Int\n    init(total: Int) { self.total = total }\n"
           "    func add(by: Int) { self.total = self.total + by }\n}\n"]
    for i in range(n):
        call = f"f{i - 1}(x - 1)" if i % 50 else "x"
        out.append(f"func f{i}(x: Int) -> Int {{\n    if x <= {i % 7} {{ return x }}\n"
                   f"    var c = Cell({i})\n    var a = x * {i + 3}\n    c.add(a)\n"
                   f"    a = a ^ (a >> 7)\n    return c.total + a + {call}\n}}\n")
    calls = "".join(f"    t = t + f{i}(t)\n" for i in range(49, n, 50))
    return "".join(out) + f'func main() {{\n    var t = 1\n{calls}    println("{{t}}")\n}}\n'


def instructions(ironc, n, tmp):
    source = tmp / f"p{n}.iron"
    source.write_text(program(n))
    p = subprocess.run(["valgrind", "--tool=callgrind", f"--callgrind-out-file={tmp}/out.{n}",
                        ironc, "build", str(source), "--emit-c", "--output", str(tmp / f"p{n}")],
                       cwd=tmp, capture_output=True, text=True)
    m = re.search(r"refs:\s+([\d,]+)", p.stderr)
    if p.returncode != 0 or not m:
        sys.exit(f"FAIL: ironc build --emit-c on {n} functions (exit {p.returncode})\n{p.stderr[-2000:]}")
    return int(m.group(1).replace(",", ""))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ironc")
    ap.add_argument("--functions", type=int, default=1000)
    ap.add_argument("--max-ratio", type=float, default=2.2)
    args = ap.parse_args()
    if not shutil.which("valgrind"):
        print("SKIP: valgrind is not installed")
        return 77
    with tempfile.TemporaryDirectory() as d:
        ironc, n = str(Path(args.ironc).resolve()), args.functions
        small, large = (instructions(ironc, k, Path(d)) for k in (n, 2 * n))
    ratio = large / small
    print(f"{n} functions: {small:,} instructions; {2 * n}: {large:,}; ratio {ratio:.2f}")
    if ratio > args.max_ratio:
        print(f"FAIL: ratio {ratio:.2f} > {args.max_ratio}")
        return 1
    print("build_scaling OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
