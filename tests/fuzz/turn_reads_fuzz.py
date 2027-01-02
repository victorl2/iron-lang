#!/usr/bin/env python3
"""Turns of a parallel `for` that read what other turns write in a `copy` or a `drop` block (#4251).

Each turn of these random loops copies `b` or a value like it, whose block writes a page, or
reads a page: as a field, in a method or a function, by its list, as a part that is copied,
in a loop. It may hold a lock while it does. Nothing that a turn does is up to what another
one did, so they race when two of them come to one place without a lock that both hold, and
one of them writes it.

  - a loop in which no two turns race is accepted;
  - one in which they do is refused, with E0379 or E0380.

With `--modes` each program is checked with the checker on and in strict mode too, where a race
is refused as well. `--tsan` builds the correct programs and runs them under ThreadSanitizer.

Usage: turn_reads_fuzz.py IRONC OUT_DIR FIRST LAST [-jN] [--modes] [--tsan] [--list]
"""
import argparse
import concurrent.futures
import os
import random
import re
import subprocess
import sys

PROGRAM = '''import time
import atomic
object Part {
    var a: Int
    var s: String
    init() {
        self.a = 0
        self.s = "s"
    }
}
object Page {
    var n: Int
    var k: Int
    var box: Part
    var xs: [Int]
    var m: Map[Int, Int]
    val name: String
    init() {
        self.n = 0
        self.k = 0
        self.box = Part()
        self.xs = [1, 2, 3]
        self.m = Map()
        self.m.put(1, 1)
        self.name = "page"
    }
    readonly func number() -> Int { return self.n }
    readonly func total() -> Int {
        var t = 0
        for x in self.xs { t += x }
        return t
    }
    readonly func seen() -> Int { return self.k }
}
%s
func number_of(p: shared Page) -> Int { return p.n }
func part_of(p: shared Page) -> Part { return p.box }
func twice(p: shared Page) -> Int { return number_of(p) * 2 }
%s%s'''

# What a block writes, and the places: of the page `self.p`.
WRITES = {"self.p.n += 1": "n", "self.p.k = 4": "k", "self.p.box.a += 1": "a", 'self.p.box.s = "t"': "s",
          "self.p.xs.push(1)": "#", "self.p.xs[1] = 5": "[1]", "self.p.m.put(2, 2)": "m"}
# What a turn reads, in the page `@`, and as what it is named.
READS = {"println(\"{@.n}\")": "n", "val V = @.n": "n", "if @.n > 100000 { println(\"much\") }": "n", "val V = @.number()": "n", "val V = number_of(@)": "n",
         "val V = twice(@)": "n", "val V = @.k + 1": "k", "val V = @.seen()": "k", "val V = @.box.a": "a", "println(@.box.s)": "s",
         "val V = @.box": "as", "val V = part_of(@)": "as", "val V = @.xs.len()": "#", "val V = @.xs[1]": "#1", "val V = @.xs[0]": "#0", "val V = @.total()": "#012",
         "for x in @.xs { println(\"{x}\") }": "#012", "val V = @.xs.copy()": "#012", "val V = @.xs.contains(9)": "#012", "val V = @.xs.sum()": "#012", "val V = @.xs.contains(1)": "#0",
         "val V = @.m.len()": "m", "val V = @.m.has(1)": "m", "val V = @.m.get(1)": "m", "println(@.name)": ""}


def places(kind):
    if kind.startswith("#"):
        return {"#"} | {"[%s]" % c for c in kind[1:]}
    return set(kind) if kind != "[1]" else {"[1]"}


class Loop:
    def __init__(self, seed):
        self.r = r = random.Random("reads %d" % seed)
        self.names = 0
        self.kinds = []          # of the objects with a block: what it writes, and is it a `drop`?
        text = ""
        for k in range(r.choice([1, 1, 2])):
            does = r.choice(list(WRITES))
            drop = r.random() < .25
            self.kinds.append((WRITES[does], drop))
            text += "object W%d {\n    val p: shared Page\n    init(p: shared Page) { self.p = p }\n    %s { %s }\n}\n" % (k, "drop" if drop else "copy", does)
        # the values around the loop: of a kind, with a page, in a shape
        self.values = []
        pages = r.choice([1, 1, 2])
        for v in range(r.choice([1, 2, 2])):
            self.values.append((r.randrange(len(self.kinds)), r.randrange(pages), r.choice(["W", "W", "W", "list", "map", "nullable"])))
        self.in_global = r.random() < .35
        self.turns = r.choice([2, 2, 3, 4])
        made = ["    val p%d = shared Page()\n" % k for k in range(pages)]
        types = {"W": "W%d", "list": "[W%d]", "map": "Map[Int, W%d]", "nullable": "W%d?"}
        params, args, build, global_text = ["m: Mutex[Int]", "l: RWLock[Int]"], ["Mutex(0)", "RWLock(0)"], "", ""
        for v, (kind, page, shape) in enumerate(self.values):
            one = "W%d(p%d)" % (kind, page)
            if self.in_global:
                one = "W%d(P%d)" % (kind, page)
            at = ("V%d" if self.in_global else "v%d") % v
            how = {"W": one, "nullable": one, "list": "[%s]" % one, "map": None}[shape]
            if self.in_global:
                if shape == "map" or self.kinds[kind][1]:
                    shape = "W"
                    self.values[v] = (kind, page, shape)
                    how = one
                global_text += "val V%d%s = %s\n" % (v, ": W%d?" % kind if shape == "nullable" else "", how)
            else:
                if shape == "map":
                    build += "    var v%d: Map[Int, W%d] = Map()\n    v%d.put(1, %s)\n" % (v, kind, v, one)
                else:
                    build += "    val v%d: %s = %s\n" % (v, types[shape] % kind, how)
                params.append("v%d: %s" % (v, types[shape] % kind))
                args.append("v%d" % v)
        if self.in_global:
            global_text = "".join("val P%d = shared Page()\n" % k for k in range(pages)) + global_text
        else:
            for k in range(pages):
                params.append("p%d: shared Page" % k)
                args.append("p%d" % k)
        self.acts = [[] for _ in range(self.turns)]       # of each turn: (page, place, writes, locks)
        body = ""
        for _ in range(r.choice([2, 2, 3, 4])):
            who, cond = self.who()
            steps = self.steps(who)
            body += "        if %s {\n%s        }\n" % (cond, steps) if cond else "        if true {\n%s        }\n" % steps
        work = "func work(%s) {\n    for i in range(%d) parallel {\n        Time.sleep(3)\n%s    }\n}\n" % (", ".join(params), self.turns, body)
        main = "func main() {\n%s%s    work(%s)\n}\n" % ("" if self.in_global else "".join(made), build, ", ".join(args))
        self.text = PROGRAM % (text + global_text, work, main)

    def who(self):
        r = self.r
        k = r.randrange(self.turns)
        return r.choice([({k}, "i == %d" % k)] * 4 + [(set(range(k, self.turns)), "i >= %d" % k), (set(range(self.turns)) - {k}, "i != %d" % k),
                        ({i for i in range(self.turns) if i % 2 == 0}, "i % 2 == 0"), (set(range(self.turns)), None)])

    def name(self):
        self.names += 1
        return "x%d" % self.names

    def steps(self, who):
        r = self.r
        lock = r.choice([None, None, None, "m", "m", "read", "write"])
        out, pad = "", " " * 12
        if lock:
            out += pad + "val g%d = %s\n" % (self.names, {"m": "m.lock()", "read": "l.read()", "write": "l.write()"}[lock])
            self.names += 1
        for _ in range(r.choice([1, 1, 2])):
            v = r.randrange(len(self.values))
            kind, page, shape = self.values[v]
            at = ("V%d" if self.in_global else "v%d") % v
            if r.random() < .5:
                does, drop = self.kinds[kind]
                copy = "%s" % at
                if shape in ("list", "map"):
                    copy += ".copy()"
                elif shape == "W" and r.random() < .3:
                    copy += ".copy()"
                out += pad + "{ val %s = %s }\n" % (self.name(), copy)
                self.act(who, page, places(does), True, lock)
            else:
                how = r.choice(list(READS))
                direct = {"W": "%s.p" % at, "list": "%s[0].p" % at}.get(shape)
                if not direct or r.random() < .3:
                    direct = ("P%d" if self.in_global else "p%d") % page
                out += pad + how.replace("@", direct).replace("val V", "val " + self.name()) + "\n"
                self.act(who, page, places(READS[how]), False, lock)
        return out

    def act(self, who, page, at, writes, lock):
        for t in who:
            for p in at:
                self.acts[t].append((page, p, writes, lock))

    def races(self):
        def apart(x, y):
            return (x == "m" and y == "m") or (x in ("read", "write") and y in ("read", "write") and "write" in (x, y))
        for a in range(self.turns):
            for b in range(a + 1, self.turns):
                for x in self.acts[a]:
                    for y in self.acts[b]:
                        if x[:2] == y[:2] and (x[2] or y[2]) and not apart(x[3], y[3]):
                            return True
        return False


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ironc")
    ap.add_argument("out")
    ap.add_argument("first", type=int)
    ap.add_argument("last", type=int)
    ap.add_argument("-j", type=int, default=2)
    ap.add_argument("--modes", action="store_true")
    ap.add_argument("--tsan", action="store_true")
    ap.add_argument("--list", action="store_true")
    a = ap.parse_args()
    ironc = os.path.abspath(a.ironc)
    os.makedirs(a.out, exist_ok=True)

    def one(seed):
        loop = Loop(seed)
        race, path, wrong = loop.races(), os.path.join(a.out, "r%d.iron" % seed), []
        with open(path, "w") as f:
            f.write(loop.text)
        for mode in ["off"] + (["on", "strict"] if a.modes and race else []):
            p = subprocess.run([ironc, "check", "--borrow-check=" + mode, path], capture_output=True, text=True, timeout=120)
            codes = set(re.findall(r"error\[(E\d+)\]", p.stdout + p.stderr))
            if codes - {"E0379", "E0380"} and mode == "off" or (p.returncode and not codes):
                wrong.append("%d is no program: %s" % (seed, (p.stdout + p.stderr)[:600]))
            elif bool(codes) != race:
                wrong.append("%d [%s]: %s" % (seed, mode, "a race that is accepted" if race else "a correct loop that is refused"))
        if a.tsan and not race and not wrong:
            exe = os.path.join(a.out, "x%d" % seed)
            b = subprocess.run([ironc, "build", "--borrow-check=off", path, "-o", exe], capture_output=True, text=True, timeout=300,
                               env=dict(os.environ, IRON_CFLAGS="-fsanitize=thread -g -O1"))
            if b.returncode:
                wrong.append("%d does not build: %s" % (seed, (b.stdout + b.stderr)[:600]))
            else:
                p = subprocess.run([exe], capture_output=True, text=True, timeout=120)
                if "data race" in p.stderr or p.returncode:
                    wrong.append("%d is called correct and fails: %s" % (seed, p.stderr[:1500]))
                os.remove(exe)
        if not wrong:
            os.remove(path)
        return race, wrong

    with concurrent.futures.ThreadPoolExecutor(a.j) as ex:
        got = list(ex.map(one, range(a.first, a.last + 1)))
    races, wrong = sum(r for r, _ in got), [w for _, ws in got for w in ws]
    for w in wrong if a.list else wrong[:10]:
        print(w)
    print("turn_reads_fuzz %s: %d races, %d correct loops, %d wrong" % ("FAILED" if wrong else "OK", races, len(got) - races, len(wrong)))
    return 1 if wrong else 0


if __name__ == "__main__":
    sys.exit(main())
