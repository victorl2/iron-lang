#!/usr/bin/env python3
"""Loops whose rounds are in no order that the language says, against the
program that is run (#3937).

A turn of a parallel `for` goes over a map of six entries, or lets six values
with a `drop` block end in one. Each round reads and writes an object that is
the turn's own, behind a global. One round, that with a number of its own,
writes an element that every turn has when it finds the object as it was
before the loop. Whether it does is up to the order, which the pass must not
pretend to know: it goes over the entries as they were put in, and the program
does not. The compiled program says whether it happens, and a program is
refused only when it does.

Usage: turn_rounds_fuzz.py IRONC WORKDIR [--seed N] [--count N] [--jobs N]
"""
import argparse
import concurrent.futures
import os
import random
import re
import subprocess
import sys

PER_PROGRAM = 40
HEAD = """import atomic
object Page { var n: Int
    init() { self.n = 0 } }
object Num { var n: Int
    init() { self.n = 0 } }
object St { var n: Int
    var on: Bool
    var o: Int?
    var v: Num
    var h: shared Num
    var m: Map[Int, Int]
    var xs: [Int]
    init() { self.n = 0
        self.on = false
        self.o = null
        self.v = Num()
        self.h = shared Num()
        self.m = Map()
        self.xs = [0, 0] }
    func bump(k: Int) { self.n += k }
    readonly func sum() -> Int { return self.n + self.v.n } }
val COUNT = AtomicInt.new(0)
val HITS = AtomicInt.new(0)
func put(p: shared Page) { p.n += 1 }
func read(v: Num) -> Int { return v.n }
func behind(h: shared Num) -> Int { return h.n }
func bump_in(s: shared St, k: Int) { s.v.n += k }
func of_bool(b: Bool) -> Int { if b { return 1 }
    return 0 }
func of_opt(o: Int?) -> Int { if o == null { return 0 }
    return o }
"""
# What writes a part of the object, and what reads it: 0 before the loop.
PAIRS = [
    (["s.n = 7", "s.n += 2", "s.bump(2)"], ["s.n", "s.sum()"]),
    (["s.v.n = 7", "s.v.n += 2", "bump_in(s, 3)"], ["s.v.n", "read(s.v)", "cp.n", "s.sum()"]),
    (["s.h.n += 2", "hh.n = 5"], ["s.h.n", "hh.n", "behind(s.h)"]),
    (["s.m.put(9, 3)"], ["s.m.len()", "s.m.get_or(9, 0)", "s.m.values().len()", "s.m.copy().len()", "of_bool(s.m.has(9))"]),
    (["s.xs.push(7)"], ["s.xs.len() - 2", "s.xs.view().len() - 2"]),
    (["s.xs[0] = 7", "s.xs[0] += 3"], ["s.xs[0]", "s.xs.view()[0]", "s.xs.copy()[0]"]),
    (["s.on = true"], ["of_bool(s.on)"]),
    (["s.o = 5"], ["of_opt(s.o)"]),
    (["s.v = Num()", "s.h = shared Num()"], ["s.v.n", "s.h.n"]),
]


def shape(rnd, k):
    """The declarations and the turn of one loop; HIT is what one round does."""
    writes, reads = rnd.choice(PAIRS)
    outside = [x for x in reads if x not in ("cp.n", "hh.n")]
    first = ["val p%d = %s" % (n, rnd.choice(outside if rnd.random() < 0.6 else [y for w, x in PAIRS for y in x if y not in ("cp.n", "hh.n")]))
             for n in range(rnd.randrange(3))]
    if rnd.random() < 0.7:
        first.append("val c = COUNT.get()")
    body = ["val cp = s.v", "val hh = s.h",
            "if v == %d and %s %s { HIT } else { put(pages%d[i]) }" % (rnd.choice([0, 0, 0, 0, 1, 3]), rnd.choice(reads), rnd.choice(["== 0", "== 0", "< 2"]), k)]
    for _ in range(rnd.randrange(1, 3)):
        w = rnd.choice(writes if rnd.random() < 0.8 else rnd.choice(PAIRS)[0])
        body.append(w if rnd.random() < 0.85 else "if v == %d {\n%s\n}" % (rnd.randrange(6), w))
    text, decls = "\n".join(body), ""
    if rnd.random() < 0.35:
        decls = ("object D%d { val s: shared St\nval v: Int\nval i: Int\ndrop { val s = self.s\nval v = self.v\nval i = self.i\n%s\n} }\n" % (k, text))
        loop = "var h: Map[Int, D%d] = Map()\nfor k in range(6) { h.put(k * 8 + 3, D%d(s, k, i)) }\nh.clear()" % (k, k)
    else:
        loop = "var m: Map[Int, Int] = Map()\nfor k in range(6) { m.put(k * 8 + 3, k) }\nfor v in m.values() {\n%s\n}" % text
    if rnd.random() < 0.5:
        loop += "\nif COUNT.get() == 5 { put(pages%d[0]) }" % k
    return (decls + "val pages%d: [shared Page] = [shared Page(), shared Page()]\nval sts%d: [shared St] = [shared St(), shared St()]\n"
            "func turn%d(i: Int) {\nval s = sts%d[i]\n%s\n}\nfunc go%d() { for i in range(2) parallel { turn%d(i) } }\n"
            % (k, k, k, k, "\n".join(first + [loop]), k, k))


def judge(args):
    ironc, workdir, seed = args
    rnd = random.Random("rounds%d" % seed)
    shapes = [shape(rnd, k) for k in range(PER_PROGRAM)]
    path = os.path.join(workdir, "rounds%d" % seed)

    def write(end, hit):
        with open(path + end, "w") as f:
            f.write(HEAD + "".join(s.replace("HIT }", "%s }" % (hit % k if "%" in hit else hit)) for k, s in enumerate(shapes)) + "func main() {\n" +
                    "".join('go%d()\nprintln("N%d={HITS.swap(0)}")\n' % (k, k) for k in range(PER_PROGRAM)) + "}\n")
        return path + end
    b = subprocess.run([ironc, "build", "--borrow-check=off", write(".iron", "HITS.add(1)"), "-o", path], capture_output=True, text=True)
    if b.returncode:
        return 0, 0, ["seed %d does not build: %s" % (seed, (b.stdout + b.stderr)[:1500])]
    got = subprocess.run([path], capture_output=True, text=True, timeout=120)
    hits = {int(k): int(n) for k, n in re.findall(r"N(\d+)=(\d+)", got.stdout)}
    if got.returncode or len(hits) != PER_PROGRAM:
        return 0, 0, ["seed %d does not run: %s" % (seed, got.stderr[:500])]
    c = subprocess.run([ironc, "check", "--borrow-check=off", write("_all.iron", "put(pages%d[0])")], capture_output=True, text=True)
    text = c.stdout + c.stderr
    refused = {int(k) for k in re.findall(r"writes the global `pages(\d+)`", text)}
    other = set(re.findall(r"error\[(E\d+)\]", text)) - {"E0380"}
    bad = ["seed %d: go%d is refused, and its turns keep apart" % (seed, k) for k in sorted(refused) if not hits[k]]
    if other or c.returncode not in (0, 1):
        bad.append("seed %d: %s" % (seed, text[:1000]))
    if not bad:
        for end in ("", ".exe", ".iron", "_all.iron"):   # (the program is a .exe on Windows)
            if os.path.exists(path + end):
                os.remove(path + end)
    return PER_PROGRAM, sum(1 for n in hits.values() if not n), bad


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ironc")
    ap.add_argument("workdir")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--count", type=int, default=8)
    ap.add_argument("--jobs", type=int, default=2)
    a = ap.parse_args()
    os.makedirs(a.workdir, exist_ok=True)
    with concurrent.futures.ThreadPoolExecutor(a.jobs) as pool:
        got = list(pool.map(judge, [(os.path.abspath(a.ironc), a.workdir, s) for s in range(a.seed, a.seed + a.count)]))
    bad = [b for x in got for b in x[2]]
    for b in bad:
        print(b)
    print("turn_rounds_fuzz %s: %d loops, %d of them with turns that keep apart, %d wrong"
          % ("FAILED" if bad else "OK", sum(x[0] for x in got), sum(x[1] for x in got), len(bad)))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
