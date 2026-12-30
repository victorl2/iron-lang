#!/usr/bin/env python3
"""A handle counted for an object or a list, then held for a call (#3930).

A count taken and given back in one block is left out when the handle stays
for as long as the function runs. The count an object or a list takes for
itself is given back where that owner is dropped, so it must not be paired
with the release of a later hold. Each program puts the handle in one owner,
ends the owner, then holds the handle for a call: it must read no freed
memory, lose none, and print the number the source gives.

    count_pairs_matrix.py IRONC [--jobs N]
"""
import os, re, subprocess, sys, tempfile
from concurrent.futures import ThreadPoolExecutor

HEAD = """object Log { var n: Int
    init() { self.n = 0 }
    func add(k: Int) { self.n = self.n + k } }
interface Sh { readonly func id() -> Int }
object Row impl Sh { val c: shared Log
    readonly func id() -> Int { return 1 } }
object Loud impl Sh { val c: shared Log
    readonly func id() -> Int { return 1 }
    drop { self.c.add(1000) } }
object Pair { val c: shared Log
    val k: Int
    init(c: shared Log, k: Int) { self.c = c
        self.k = k } }
func size(rows: [Row]) -> Int { return rows.len() }
func sizes(rows: [Sh]) -> Int { return rows.len() }
func one(r: Row) -> Int { return 1 }
func loud(r: Loud) -> Int { return 1 }
func held(r: shared Row) -> Int { return 1 }
func iface(r: Sh) -> Int { return r.id() }
func maybe(r: Row?) -> Int { return 1 }
func handles(xs: [shared Log]) -> Int { return xs.len() }
func same(rows: [Row]) -> [Row] { return rows.copy() }
func read(p: Pair) -> Int { p.c.add(10)
    return p.k }
func both(c: shared Log, k: Int) -> Int { c.add(k)
    return k }
func reads(p: shared Pair) -> Int { p.c.add(10)
    return p.k }
"""

# How the handle gets an owner that ends: statements, and what they add.
OWNERS = {
    "list": ("c.add(size([Row(c)]))", 1),
    "object": ("c.add(one(Row(c)))", 1),
    "drop block": ("c.add(loud(Loud(c)))", 1001),
    "interface list": ("c.add(sizes([Row(c), Loud(c)]))", 1002),
    "interface value": ("c.add(iface(Row(c)))", 1),
    "optional": ("c.add(maybe(Row(c)))", 1),
    "shared object": ("c.add(held(shared Row(c)))", 1),
    "list of handles": ("c.add(handles([c, c]))", 2),
    "copied list": ("c.add(same([Row(c)]).len())", 1),
    "cleared list": ("var xs: [Row] = [Row(c), Row(c)]\n    xs.clear()\n    c.add(xs.len())", 0),
    "replaced": ("var r = Pair(c, 1)\n    r = Pair(c, 2)\n    c.add(r.k)", 2),
    "none": ("c.add(1)", 1),
}

# The holds after it: the handle is an operand, and a later one runs code.
HOLDS = {
    "init": ("c.add(Pair(c, read(Pair(c, 8))).k)", 18),
    "shared init": ("c.add(reads(shared Pair(c, read(Pair(c, 8)))))", 28),
    "function": ("c.add(both(c, read(Pair(c, 8))))", 26),
    "two holds": ("c.add(both(c, both(c, read(Pair(c, 8)))))", 34),
    "owner inside": ("c.add(Pair(c, size([Row(c)]) + read(Pair(c, 8))).k)", 19),
}


def build_and_run(ironc, where, name, src, mode):
    path = os.path.join(where, name + ".iron")
    with open(path, "w") as f:
        f.write(src)
    exe = os.path.join(where, name)
    b = subprocess.run([ironc, "build", "--borrow-check=" + mode, path, "-o", exe],
                       capture_output=True, text=True, timeout=300)
    if b.returncode:
        return "does not build: " + (b.stderr + b.stdout)[:400]
    r = subprocess.run(["valgrind", "-q", "--error-exitcode=9", "--leak-check=full",
                        "--errors-for-leak-kinds=definite", exe],
                       capture_output=True, text=True, timeout=300)
    if r.returncode:
        return "exit %d: %s" % (r.returncode, r.stderr[:600])
    return r.stdout.strip()


def main():
    ironc = os.path.abspath(sys.argv[1])
    jobs = int(sys.argv[sys.argv.index("--jobs") + 1]) if "--jobs" in sys.argv else 4
    cells = []
    for h, (hold, adds) in HOLDS.items():
        # One function for each owner; each has a log of its own.
        fns, calls, want = [], [], []
        for i, (o, (owner, first)) in enumerate(OWNERS.items()):
            fns.append("func f%d(c: shared Log) {\n    %s\n    %s\n}\n" % (i, owner, hold))
            fns.append("func t%d() {\n    val c = shared Log()\n    f%d(c)\n    println(\"{c.n}\")\n}\n" % (i, i))
            calls.append("    t%d()" % i)
            want.append(str(first + adds))
        src = HEAD + "".join(fns) + "func main() {\n" + "\n".join(calls) + "\n}\n"
        cells.append((h, src, "\n".join(want)))
    bad = 0
    with tempfile.TemporaryDirectory() as where, ThreadPoolExecutor(jobs) as pool:
        runs = [(h, m, want, pool.submit(build_and_run, ironc, where,
                                         re.sub(r"\W", "_", h) + "_" + m, src, m))
                for h, src, want in cells for m in ("off", "strict")]
        for h, m, want, run in runs:
            got = run.result()
            if got != want:
                bad += 1
                print("FAIL hold '%s', --borrow-check=%s\n  want %s\n  got  %s"
                      % (h, m, want.split("\n"), got.split("\n")))
    if bad:
        print("count_pairs: %d of %d programs wrong" % (bad, len(runs)))
        return 1
    print("count_pairs OK: %d owners, %d holds, 2 modes" % (len(OWNERS), len(HOLDS)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
