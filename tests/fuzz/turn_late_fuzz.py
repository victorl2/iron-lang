#!/usr/bin/env python3
"""Late rounds of long loops, and tasks that start late, before a parallel `for` (#4223).

Two kinds of random programs. In the one a turn, or the `copy` block of a value, has a loop
of many rounds, and writes a page that every turn has a handle to in rounds that conditions
on the number of the round choose. The program is run in Python, each turn alone: two turns
race when both write. In the other one `main` and tasks set and read atomics and numbers in
locks, and hand the handles of the tasks on. Every order of their steps is followed for what
`n` may be, and two turns race when it may be more than 1.

A correct program that is refused fails the test, and so does a race in a late round that is
accepted. `--list` prints the other races that are accepted, too.

Usage: turn_late_fuzz.py IRONC OUT_DIR FIRST LAST [-jN] [--list]
"""
import argparse
import concurrent.futures
import os
import random
import re
import subprocess
import sys

MISSED = 8      # races of a hundred that may be accepted: a task that is interrupted between two of its steps (#4223)

HEAD = '''import time
import atomic
object Page {
    var n: Int
    init() { self.n = 0 }
}
object W {
    val p: shared Page
    init(p: shared Page) { self.p = p }
    %s
}
'''


class Rounds:
    """A long loop, in a turn or in the block."""
    def __init__(self, r):
        self.r = r
        self.count = r.choice([300, 1000, 5000, 50000])
        self.turns = r.choice([2, 4, 8])
        self.in_block = r.random() < .4
        self.names = 0
        self.sums = ["t"] if r.random() < .5 else []
        self.loop = r.choice(["for", "for", "while"])
        self.body = [self.statement(0) for _ in range(r.choice([1, 2, 2, 3]))]

    def number(self):
        r, n = self.r, self.count
        return r.choice([0, 3, 5, n // 2, n // 2 + 1, n - 2, n - 1, n - 1, n, n + 1])

    def condition(self, depth=0):
        r = self.r
        k = r.random()
        if k < .5:
            return ("k", r.choice(["==", "==", ">", ">=", "<"]), self.number())
        if k < .6:
            return ("mod", r.choice([2, 3, 100, self.count // 2]), r.choice([0, 1, 1]))
        if k < .7 and not self.in_block:
            return ("k+i", "==", self.number())
        if k < .8 and not self.in_block:
            return ("i", r.choice(["==", "<", ">"]), r.choice([0, 1, 2]))
        if k < .85 and self.sums:
            return ("t", r.choice([">", "=="]), r.choice([0, 1, 5]))
        if depth < 2:
            return (r.choice(["and", "and", "or"]), self.condition(depth + 1), self.condition(depth + 1))
        return ("k", "==", self.number())

    def statement(self, depth):
        r = self.r
        k = r.random()
        if depth and k < .6:
            return ("write",)
        if depth and k < .65:
            return ("break",)
        if depth and k < .7 and self.loop == "for":
            return ("continue",)
        if self.sums and k < .8:
            return ("sum", r.choice(["1", "k", "2"]))
        if depth > 2:
            return ("write",)
        els = [self.statement(depth + 1)] if r.random() < .15 else []
        return ("if", self.condition(), [self.statement(depth + 1) for _ in range(r.choice([1, 1, 2]))], els)

    def cond(self, c):
        if c[0] == "k":
            return "k %s %d" % c[1:]
        if c[0] == "mod":
            return "k %% %d == %d" % c[1:]
        if c[0] == "k+i":
            return "k + i == %d" % c[2]
        if c[0] in "it":
            return "%s %s %d" % c
        return "(%s) %s (%s)" % (self.cond(c[1]), c[0], self.cond(c[2]))

    def text(self, body, by):
        pad, out = " " * by, ""
        for s in body:
            if s[0] == "write":
                self.names += 1
                out += pad + ("self.p.n += 1\n" if self.in_block else "{ val c%d = b }\n" % self.names)
            elif s[0] in ("break", "continue"):
                out += pad + s[0] + "\n"
            elif s[0] == "sum":
                out += "%st += %s\n" % (pad, s[1])
            else:
                out += "%sif %s {\n%s%s}" % (pad, self.cond(s[1]), self.text(s[2], by + 4), pad)
                out += " else {\n%s%s}\n" % (self.text(s[3], by + 4), pad) if s[3] else "\n"
        return out

    def program(self):
        pad = " " * 8
        loop = (pad + "var t = 0\n" if self.sums else "")
        if self.loop == "for":
            loop += "%sfor k in range(%d) {\n%s%s}\n" % (pad, self.count, self.text(self.body, 12), pad)
        else:
            loop += "%svar k = 0\n%swhile k < %d {\n%s%s    k += 1\n%s}\n" % (pad, pad, self.count, self.text(self.body, 12), pad, pad)
        block = "copy {\n%s    }" % loop if self.in_block else "copy { self.p.n += 1 }"
        turn = pad + "val c = b\n" if self.in_block else loop
        return HEAD % block + "func work(b: W) {\n    for i in range(%d) parallel {\n%s    }\n}\nfunc main() { work(W(shared Page())) }\n" % (self.turns, turn)

    def holds(self, c, k, i, t):
        ops = {"==": lambda a, b: a == b, ">": lambda a, b: a > b, ">=": lambda a, b: a >= b, "<": lambda a, b: a < b}
        if c[0] == "and":
            return self.holds(c[1], k, i, t) and self.holds(c[2], k, i, t)
        if c[0] == "or":
            return self.holds(c[1], k, i, t) or self.holds(c[2], k, i, t)
        if c[0] == "mod":
            return k % c[1] == c[2]
        return ops[c[1]]({"k": k, "i": i, "t": t, "k+i": k + i}[c[0]], c[2])

    def writes(self, i):
        t = 0

        def run(body, k):
            nonlocal t
            for s in body:
                if s[0] == "write":
                    raise StopIteration
                if s[0] in ("break", "continue"):
                    return s[0]
                if s[0] == "sum":
                    t += k if s[1] == "k" else int(s[1])
                else:
                    go = run(s[2] if self.holds(s[1], k, i, t) else s[3], k)
                    if go:
                        return go
            return None
        try:
            for k in range(self.count):
                if run(self.body, k) == "break":
                    break
        except StopIteration:
            return True
        return False

    def races(self):
        return self.writes(0) if self.in_block else sum(self.writes(i) for i in range(self.turns)) > 1


class Tasks:
    """What `main` and its tasks do before the loop."""
    def __init__(self, r):
        self.r = r
        self.names = 0
        self.main = self.steps()

    def name(self, letter):
        self.names += 1
        return "%s%d" % (letter, self.names)

    def change(self):
        r = self.r
        return r.choice([("set", r.choice([1, 2])), ("set", 1), ("add", 1), ("put", r.choice([1, 2])), ("raise", 1)])

    def steps(self):
        r, out, live = self.r, [], []
        for _ in range(r.choice([1, 1, 2])):
            h = self.name("h")
            body = [self.change() for _ in range(r.choice([0, 1, 1, 2]))]
            out.append(("spawn", h, body, r.choice(["get", "look", "1"])))
            for _ in range(r.choice([0, 0, 1])):
                out.append(self.ask())
            k = r.random()
            if k < .2:
                moved = self.name("h")
                out.append(("take", moved, h))
                h = moved
            elif k < .4:
                out.append(("push", h))
                h = None
            if h:
                live.append(h)
        for _ in range(r.choice([1, 2, 3])):
            k = r.random()
            if live and k < .25:
                q, h = self.name("q"), live.pop()
                out.append(("await", q, h))
                out.append(("if", q, r.choice(["==", ">"]), r.choice([0, 1, 2]), 1))
            elif k < .4:
                out.append(self.change())
            else:
                out.append(self.ask())
        if r.random() < .3:
            at = r.randrange(len(out) + 1)
            names = {s[1] for s in out[:at] if s[0] in ("spawn", "take")}
            inner = out[:at]
            if inner:
                rest, gone = [], set(names)     # what has a name of the block is not there after it
                for s in out[at:]:
                    if s[0] in ("take", "push", "await") and s[-1] in gone or s[0] == "if" and s[1] in gone:
                        gone.add(s[1])
                    else:
                        rest.append(s)
                asked = {s[1] for s in rest if s[0] == "await"}
                out = [("block", inner)] + [s for s in rest if s[0] != "if" or s[1] in asked]
        return out

    def ask(self):
        r = self.r
        v = self.name("v")
        return ("ask", v, r.choice(["get", "look"]), r.choice(["==", ">", "=="]), r.choice([0, 0, 1, 2]), r.choice([1, 1, 2]))

    def text(self, steps, by):
        pad, out = " " * by, ""
        say = {"set": "f.set(%d)", "add": "f.add(%d)", "put": "m.lock().set(%d)"}
        read = {"get": "f.get()", "look": "m.lock().get()", "1": "1"}
        for s in steps:
            if s[0] in say:
                out += pad + (say[s[0]] % s[1]) + "\n" if s[0] != "add" else "%sval %s = f.add(%d)\n" % (pad, self.name("x"), s[1])
            elif s[0] == "raise":
                g = self.name("g")
                out += "%s{\n%s    val %s = m.lock()\n%s    %s.set(%s.get() + 1)\n%s}\n" % (pad, pad, g, pad, g, g, pad)
            elif s[0] == "spawn":
                out += "%sval %s = spawn(\"t\") {\n%s%s    return %s\n%s}\n" % (pad, s[1], self.text(s[2], by + 4), pad, read[s[3]], pad)
            elif s[0] == "take":
                out += "%sval %s = %s.take()\n" % (pad, s[1], s[2])
            elif s[0] == "push":
                out += "%shs.push(%s.take())\n" % (pad, s[1])
            elif s[0] == "await":
                out += "%sval %s = await %s\n" % (pad, s[1], s[2])
            elif s[0] == "if":
                out += "%sif %s %s %d { n += %d }\n" % (pad, s[1], s[2], s[3], s[4])
            elif s[0] == "ask":
                out += "%sif %s %s %d { n += %d }\n" % (pad, read[s[2]], s[3], s[4], s[5])
            else:
                out += "%sif true {\n%s%s}\n" % (pad, self.text(s[1], by + 4), pad)
        return out

    def program(self):
        return HEAD % "copy { self.p.n += 1 }" + '''func work(on: AtomicInt, b: W, n: Int) {
    for i in range(4) parallel {
        if n > i { val c = b }
        val z = on.add(1)
    }
}
func main() {
    val f = AtomicInt.new(0)
    val m = Mutex(0)
    var n = 0
    var hs: [Task[Int]] = []
%s    work(AtomicInt.new(0), W(shared Page()), n)
}
''' % self.text(self.main, 4)

    def flat(self, steps, out):
        mine = []
        for s in steps:
            if s[0] == "block":
                self.flat(s[1], out)
                continue
            if s[0] == "raise":
                out += [("raise", 1)]
                continue
            if s[0] == "spawn":
                mine.append(s[1])
            if s[0] == "take":
                mine = [h for h in mine if h != s[2]] + [s[1]]
                self.same[s[1]] = self.same.get(s[2], s[2])
                continue
            if s[0] == "push":
                mine = [h for h in mine if h != s[1]]
                continue
            out.append(s)
        out += [("join", self.same.get(h, h)) for h in mine]      # a handle that ends waits
        return out

    def most(self):
        self.same = {}
        main = self.flat(self.main, [])
        first = (0, (), 0, 0, 0, ())      # where `main` is, its names, n, f, m, tasks: (name, steps, at, result)
        seen, todo, most = {first}, [first], 0
        ops = {"==": lambda a, b: a == b, ">": lambda a, b: a > b}
        while todo:
            at, names, n, f, m, tasks = todo.pop()
            then = []
            if at >= len(main):
                most = max(most, n)     # (the loop is come to here, whatever the tasks do after)
            else:
                s = main[at]
                done = {t[0]: t[3] for t in tasks}
                if s[0] == "spawn":
                    then.append((at + 1, names, n, f, m, tasks + ((s[1], tuple(s[2]) + ((s[3],),), 0, None),)))
                elif s[0] == "await":
                    h = self.same.get(s[2], s[2])
                    if done[h] is not None:
                        then.append((at + 1, names + ((s[1], done[h]),), n, f, m, tasks))
                elif s[0] == "join":
                    if done[s[1]] is not None:
                        then.append((at + 1, names, n, f, m, tasks))
                elif s[0] == "if":
                    then.append((at + 1, names, n + s[4] * ops[s[2]](dict(names)[s[1]], s[3]), f, m, tasks))
                elif s[0] == "ask":
                    then.append((at + 1, names, n + s[5] * ops[s[3]](f if s[2] == "get" else m, s[4]), f, m, tasks))
                else:
                    then.append((at + 1, names, n) + self.changed(s, f, m) + (tasks,))
            for i, (h, steps, k, gave) in enumerate(tasks):
                if gave is not None:
                    continue
                s = steps[k]
                if k + 1 == len(steps):
                    now, left = {"get": f, "look": m, "1": 1}[s[0]], (f, m)
                else:
                    now, left = None, self.changed(s, f, m)
                then.append((at, names, n) + left + (tasks[:i] + ((h, steps, k + 1, now),) + tasks[i + 1:],))
            for t in then:
                if t not in seen:
                    seen.add(t)
                    todo.append(t)
        return most

    @staticmethod
    def changed(s, f, m):
        return {"set": (s[1], m), "add": (f + s[1], m), "put": (f, s[1]), "raise": (f, m + 1)}[s[0]]

    def races(self):
        return min(self.most(), 4) > 1


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ironc")
    ap.add_argument("out")
    ap.add_argument("first", type=int)
    ap.add_argument("last", type=int)
    ap.add_argument("-j", type=int, default=2)
    ap.add_argument("--list", action="store_true")
    a = ap.parse_args()
    ironc = os.path.abspath(a.ironc)
    os.makedirs(a.out, exist_ok=True)

    def one(seed):
        r = random.Random("late %d" % seed)
        what = Rounds(r) if seed % 2 else Tasks(r)
        text, race = what.program(), what.races()
        path = os.path.join(a.out, "%d.iron" % seed)
        with open(path, "w") as f:
            f.write(text)
        p = subprocess.run([ironc, "check", "--borrow-check=off", path], capture_output=True, text=True, timeout=120)
        codes = set(re.findall(r"error\[(E\d+)\]", p.stdout + p.stderr))
        if (p.returncode != 0) != bool(codes) or not codes <= {"E0379"}:
            return seed, "bad", "%s\n%s" % (codes, (p.stdout + p.stderr)[-500:])
        if codes and not race:
            return seed, "strict", text.split("init(p:")[1]
        if race and not codes:
            return seed, "missed", text.split("init(p:")[1]
        os.remove(path)
        return seed, "refused" if codes else "accepted", ""

    with concurrent.futures.ThreadPoolExecutor(a.j) as ex:
        found = list(ex.map(one, range(a.first, a.last + 1)))
    n = {how: [x for x in found if x[1] == how] for how in ("refused", "accepted", "missed", "strict", "bad")}
    late = [x for x in n["missed"] if x[0] % 2]     # (of a long loop none may be)
    many = len(n["missed"]) * 100 > MISSED * (len(n["missed"]) + len(n["refused"]))
    for how in ("bad", "strict", "missed"):
        for seed, _, why in n[how]:
            if how != "missed" or many or seed % 2 or a.list:
                print("seed %d %s: %s" % (seed, how, why))
    wrong = len(n["bad"]) + len(n["strict"]) + len(late) + many
    print("turn_late_fuzz %s: %d races refused, %d accepted, %d correct programs accepted, %d refused, %d bad"
          % ("FAILED" if wrong else "OK", len(n["refused"]), len(n["missed"]), len(n["accepted"]), len(n["strict"]), len(n["bad"])))
    return 1 if wrong else 0


if __name__ == "__main__":
    sys.exit(main())
