#!/usr/bin/env python3
"""Can two turns of a parallel `for` write one global at once (#3829)?

Writes random bodies: the turns take locks (a `Mutex`, an `RWLock`, one of
their own), one inside another too, ask what a lock holds, change it, hand a
flag on under a lock, choose by their number, and run functions that write a
global. The truth is a model of the same body: three turns are stepped
through every order they can run in, from every value that the locks may hold
at the start, and a race is a state in which two turns are each about to
write one global.

The answer is a check of the program without the borrow checker. A report
that names two turns comes from following them (borrow_turn_run.c), and the
model must have a race of that global: that is what fails. A race that is
accepted is counted only, and so is a refusal by the rule that reads no
values, which counts what one path writes (`if i == 0 { bump() }`).

Usage: turn_lock_fuzz.py IRONC WORKDIR FIRST COUNT [-jN]
"""
import concurrent.futures
import itertools
import os
import random
import re
import subprocess
import sys

CASES = 40          # loops in one program
TURNS = 3
STATES = 60000      # of the model for one body, then it is left out
LOCKS = ("A", "B", "C", "R")     # R is an RWLock

# A statement of a body:
#   ("bump", g)                    a function writes the global g
#   ("with", l, mode, body)        a block that holds the lock
#   ("own", body)                  a block that holds a lock the turn made
#   ("turn", k, c, a, b)           if i % k == c
#   ("ask", l, v, a, b)            if what the lock holds is v
#   ("times", l, body)             for k in range(what the lock holds)
#   ("count", n, body)             for k in range(n), n given to a function
#   ("set", l, v)                  the lock holds v from now on
#   ("first", l, how, a, b)        the first turn to ask under the lock, by
#                                  what it holds or by a global that it guards


def draw(r, depth, held, quiet):
    """A body; `held`: locks that are held around it, which it may not take."""
    out = []
    for _ in range(r.choice((1, 1, 2, 2, 3) if depth else (1, 2, 2, 3))):
        free = [x for x in LOCKS if x not in held]
        kinds = ["bump"] * 4
        if depth < 3:
            kinds += ["turn"] * 3 + ["own", "count"]
            if free:
                kinds += ["with"] * 5 + ["ask", "times", "first"]
        if free and not quiet:
            kinds += ["set"]
        kind = r.choice(kinds)
        sub = lambda more=(): draw(r, depth + 1, held | set(more), quiet)
        if kind == "bump":
            out.append(("bump", r.randrange(2)))
        elif kind == "with":
            l = r.choice(free)
            out.append(("with", l, r.choice(("read", "write", "write")) if l == "R" else "lock", sub([l])))
        elif kind == "own":
            out.append(("own", sub()))
        elif kind == "turn":
            k = r.choice((2, 2, 3))
            out.append(("turn", k, r.randrange(k), sub(), sub() if r.random() < 0.7 else []))
        elif kind == "ask":
            out.append(("ask", r.choice(free), r.randrange(2), sub(), sub() if r.random() < 0.5 else []))
        elif kind == "times":
            out.append(("times", r.choice(free), sub()))
        elif kind == "count":
            out.append(("count", r.choice((1, 1, 2)), sub()))
        elif kind == "set":
            out.append(("set", r.choice(free), r.randrange(2)))
        else:
            if quiet:
                out.append(("bump", 0))
                continue
            out.append(("first", r.choice(free), r.choice(("held", "global")), sub(), sub() if r.random() < 0.5 else []))
    return out


class Writer:
    """The body as Iron, with some of its blocks in functions."""

    def __init__(self, r, case):
        self.r, self.c, self.funcs, self.n, self.before = r, case, [], 0, []
        self.in_function = 0

    def name(self, what):
        self.n += 1
        return "%s%d_%d" % (what, self.c, self.n)

    def take(self, l, mode):
        return "%s%d.%s()" % (l, self.c, mode)

    def lines(self, body, turn="i"):
        out = []
        for s in body:
            out += self.maybe_function(self.one(s, turn), turn)
        return out

    def maybe_function(self, lines, turn):
        if self.r.random() > 0.3 or any(re.search(r"\bown\d", x) for x in lines):
            return lines                # (a closure is a local of `main`)
        name = self.name("step")
        self.funcs.append(["func %s(i: Int) {" % name] + ["    " + x for x in lines] + ["}"])
        return ["%s(i)" % name]

    def block(self, head, body, turn, more=()):
        return [head] + ["    " + x for x in list(more) + (self.lines(body, turn) or ["pass()"])] + ["}"]

    def choice(self, cond, a, b, turn):
        out = self.block("if %s {" % cond, a, turn)
        if b:
            rest = self.block("} else {", b, turn)
            out = out[:-1] + rest
        return out

    def one(self, s, turn):
        kind = s[0]
        if kind == "bump":
            return ["bump%d_%d()" % (self.c, s[1])]
        if kind == "with":
            return self.block("if true {", s[3], turn, ["val g = " + self.take(s[1], s[2])])
        if kind == "own":
            if self.r.random() < 0.4 and not self.in_function:
                f = self.name("own")
                inner = ["    " + x for x in self.lines(s[1], turn)]
                self.before.append(["val %s = func(i: Int) {" % f, "    val m = Mutex(0)", "    val g = m.lock()"] + inner + ["}"])
                return ["%s(i)" % f]
            return self.block("if true {", s[1], turn, ["val m = Mutex(0)", "val g = m.lock()"])
        if kind == "turn":
            return self.choice("i %% %d == %d" % (s[1], s[2]), s[3], s[4], turn)
        if kind == "ask":
            return self.choice("%s.get() == %d" % (self.take(s[1], "read" if s[1] == "R" else "lock"), s[2]), s[3], s[4], turn)
        if kind == "times":
            return self.block("for k in range(%s.get()) {" % self.take(s[1], "read" if s[1] == "R" else "lock"), s[2], turn)
        if kind == "count":
            f = self.name("count")
            self.in_function += 1
            loop = self.block("for k in range(n) {", s[2], turn)
            self.in_function -= 1
            self.funcs.append(["func %s(i: Int, n: Int) {" % f] + ["    " + x for x in loop] + ["}"])
            return ["%s(i, %d)" % (f, s[1])]
        if kind == "set":
            return ["%s.set(%d)" % (self.take(s[1], "write" if s[1] == "R" else "lock"), s[2])]
        l, how, a, b = s[1:]
        got = self.name("got")
        mode = "write" if l == "R" else "lock"
        if how == "held":
            ask = ["    if g.get() == 0 {", "        g.set(1)"]
        else:
            ask = ["    if seen%d%s == 0 {" % (self.c, l), "        seen%d%s = 1" % (self.c, l)]
        f = self.name("first")
        self.funcs.append(["func %s() -> Bool {" % f, "    val g = " + self.take(l, mode)] + ask +
                          ["        return true", "    }", "    return false", "}"])
        return ["val %s = %s()" % (got, f)] + self.choice(got, a, b, turn)


def compiled(body, turn, code):
    """The body as steps of the model, for one turn."""
    def at(op):
        code.append(list(op))
        return len(code) - 1
    for s in body:
        kind = s[0]
        if kind == "bump":
            at(("bump", s[1]))
        elif kind == "with":
            at(("take", s[1], s[2] == "read"))
            compiled(s[3], turn, code)
            at(("drop", s[1], s[2] == "read"))
        elif kind == "own":
            compiled(s[1], turn, code)
        elif kind == "turn":
            compiled(s[3] if turn % s[1] == s[2] else s[4], turn, code)
        elif kind == "count":
            for _ in range(s[1]):
                compiled(s[2], turn, code)
        elif kind == "set":
            at(("take", s[1], False))
            at(("set", s[1], s[2]))
            at(("drop", s[1], False))
        elif kind == "times":
            at(("take", s[1], s[1] == "R"))
            at(("read", s[1]))
            at(("drop", s[1], s[1] == "R"))
            # (a lock in the body may be read: each round has its own number)
            first = at(("switch", None, None))
            compiled(s[2], turn, code)
            e = at(("jump", None))
            code[first][1] = len(code)
            for _ in range(2):
                compiled(s[2], turn, code)
            code[e][1] = code[first][2] = len(code)
        elif kind == "ask":
            want, a, b = s[2], s[3], s[4]
            at(("take", s[1], s[1] == "R"))
            at(("read", s[1]))
            at(("drop", s[1], s[1] == "R"))
            j = at(("unless", want, None))
            compiled(a, turn, code)
            e = at(("jump", None))
            code[j][2] = len(code)
            compiled(b, turn, code)
            code[e][1] = len(code)
        else:
            cell = s[1] if s[2] == "held" else "seen" + s[1]
            at(("take", s[1], False))
            at(("claim", cell))
            at(("drop", s[1], False))
            j = at(("unless", 0, None))
            compiled(s[3], turn, code)
            e = at(("jump", None))
            code[j][2] = len(code)
            compiled(s[4], turn, code)
            code[e][1] = len(code)
    return code


def races(body):
    """The globals two turns can be about to write at once; None: too many states."""
    codes = [tuple(map(tuple, compiled(body, t, []))) for t in range(TURNS)]
    cells = LOCKS + tuple("seen" + l for l in LOCKS)
    ix = {c: k for k, c in enumerate(cells)}
    out, seen, work = set(), set(), []
    asked = {op[1] for code in codes for op in code if op[0] == "read"}
    claimed = {op[1] for code in codes for op in code if op[0] == "claim"}      # (a program may declare it as taken)
    for start in itertools.product(*((0, 1, 2) if l in asked else (0, 1) if l in claimed else (0,) for l in LOCKS)):
        work.append(((0,) * TURNS, (0,) * TURNS, start + (0,) * len(LOCKS), (0,) * len(LOCKS)))
    seen.update(work)
    while work:
        pcs, regs, mem, held = work.pop()       # held: -1 a writer, n readers
        about = {}
        for t in range(TURNS):
            if pcs[t] < len(codes[t]) and codes[t][pcs[t]][0] == "bump":
                about.setdefault(codes[t][pcs[t]][1], []).append(t)
        out.update(g for g, ts in about.items() if len(ts) > 1)
        if len(out) == 2:
            return out
        for t in range(TURNS):
            pc = pcs[t]
            if pc >= len(codes[t]):
                continue
            op, reg, m, h, to = codes[t][pc], regs[t], mem, held, pc + 1
            if op[0] == "take":
                k = ix[op[1]]
                if h[k] < 0 or (h[k] > 0 and not op[2]):
                    continue
                h = h[:k] + ((h[k] + 1) if op[2] else -1,) + h[k + 1:]
            elif op[0] == "drop":
                k = ix[op[1]]
                h = h[:k] + ((h[k] - 1) if op[2] else 0,) + h[k + 1:]
            elif op[0] == "read":
                reg = m[ix[op[1]]]
            elif op[0] in ("set", "claim"):
                k = ix[op[1]]
                reg = m[k]
                new = op[2] if op[0] == "set" else reg or 1
                m = m[:k] + (new,) + m[k + 1:]
            elif op[0] == "unless":
                if reg != op[1]:
                    to = op[2]
            elif op[0] == "switch":          # once, twice or not at all
                to = pc + 1 if reg == 1 else op[1] if reg == 2 else op[2]
            elif op[0] == "jump":
                to = op[1]
            state = (pcs[:t] + (to,) + pcs[t + 1:], regs[:t] + (reg,) + regs[t + 1:], m, h)
            if state not in seen:
                seen.add(state)
                work.append(state)
                if len(seen) > STATES:
                    return None
    return out


def program(seed):
    r = random.Random(seed)
    head, main, truth = ["func pass() {}"], ["func main() {"], []
    for c in range(CASES):
        body = draw(r, 0, frozenset(), r.random() < 0.6)
        w = Writer(r, c)
        lines = w.lines(body)
        for l in "ABC":
            head.append("val %s%d = Mutex(%d)" % (l, c, r.randrange(2)))
        head.append("val R%d = RWLock(%d)" % (c, r.randrange(2)))
        head += ["var seen%d%s = 0" % (c, l) for l in LOCKS]
        for g in range(2):
            head += ["var T%d_%d = 0" % (c, g), "func bump%d_%d() { T%d_%d += 1 }" % (c, g, c, g)]
        for f in w.funcs:
            head += f
        for f in w.before:
            main += ["    " + x for x in f]
        main += ["    for i in range(%d) parallel {" % TURNS] + ["        " + x for x in lines] + ["    }"]
        truth.append((races(body), body))
    return "\n".join(head + main + ["}"]) + "\n", truth


def judge(args):
    ironc, work, seed = args
    src, truth = program(seed)
    path = os.path.join(work, "turn_lock_%d.iron" % seed)
    with open(path, "w") as f:
        f.write(src)
    p = subprocess.run([ironc, "check", "--borrow-check=off", path], capture_output=True, text=True, timeout=120)
    text = p.stdout + p.stderr
    n = dict(followed=0, read=0, one_path=0, missed=0, right=0, left_out=0)
    bad = []
    other = set(re.findall(r"error\[(E\d+)\]", text)) - {"E0380"}
    if other or (p.returncode and "E0380" not in text):
        return seed, n, ["seed %d: %s: %s" % (seed, sorted(other), text[:600])]
    said = {}
    for m in re.finditer(r"error\[E0380\]: (.*writes the global `T(\d+)_(\d+)`.*)", text):
        said[(int(m.group(2)), int(m.group(3)))] = m.group(1)
    for c, (truth_of, body) in enumerate(truth):
        for g in range(2):
            line = said.get((c, g))
            if truth_of is None:
                n["left_out"] += 1
            elif line and re.search(r"turns \d+ and \d+", line):
                n["followed"] += 1
                if g not in truth_of:
                    bad.append("seed %d: loop %d is refused for T%d_%d and no two turns meet there: %s\n  %s"
                               % (seed, c, c, g, line, body))
            elif line:
                n["read" if g in truth_of else "one_path"] += 1
            else:
                n["missed" if g in truth_of else "right"] += 1
    if not bad:
        os.unlink(path)
    return seed, n, bad


def main():
    args = [a for a in sys.argv[1:] if not a.startswith("-")]
    jobs = next((int(a[2:]) for a in sys.argv[1:] if a.startswith("-j")), 2)
    ironc, work, first, count = args[0], args[1], int(args[2]), int(args[3])
    os.makedirs(work, exist_ok=True)
    total, wrong = {}, []
    with concurrent.futures.ProcessPoolExecutor(jobs) as pool:
        for _, n, bad in pool.map(judge, [(ironc, work, s) for s in range(first, first + count)]):
            wrong += bad
            for k, v in n.items():
                total[k] = total.get(k, 0) + v
    for b in wrong[:20]:
        print(b)
    print("turn_lock_fuzz %s: seeds %d to %d: %d refused by following two turns, %d by the reading; accepted: %d with "
          "no race, %d with one; %d without one refused for what one path writes; %d not modelled; %d wrong"
          % ("FAILED" if wrong else "OK", first, first + count - 1, total["followed"], total["read"], total["right"],
             total["missed"], total["one_path"], total["left_out"], len(wrong)))
    return 1 if wrong else 0


if __name__ == "__main__":
    sys.exit(main())
