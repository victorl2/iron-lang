#!/usr/bin/env python3
"""Turns of a parallel `for` that ask different things about one number (#4164).

`if m.len() > i { val c = b }`: turn 0 asks one thing and turn 1 another, and
whether both can be so says whether they race. The turns of these random loops
ask about parameters: a number `n`, what is calculated from it, the length of a
list `m`, a flag `f`, and a clock. They copy `b` there, whose block writes a page
that every turn has a handle to, under a lock or not. How many turns there are
may be said by the same number: `for i in range(n - 1)`.

What is right is not told by rules but tried: for each number, length and flag
the turns are run, and two of them that write without a common lock race.

  - a loop in which no two turns race, whatever the caller gives, is accepted;
  - one in which they do is refused with E0379. The checker does not weigh all
    that is calculated, so up to MISSED of a hundred may be accepted;
  - a condition is taken to be so for some number. So one with a write that no
    turn ever comes to, `if n % 3 == 4 { val c = b }`, may be refused. So may one
    where the number of turns and a condition are calculated from one number in two
    ways, `for i in range(n / 2) { if n == 3 { val c = b } }`, since what the one says
    of the other is not told. These are counted apart.

With --wide (#4173) the turns also ask about an element of their own, `m[i]` or
the `x` of `for x in m`, and about numbers that were calculated before the loop:
`val a = n * 2`, `val z = a + 1`. An element may be any number, whatever the
others are.

Usage: turn_answers_fuzz.py IRONC OUT_DIR FIRST LAST [-jN] [--wide] [--mode off|on|strict] [--list]
"""
import argparse
import concurrent.futures
import os
import random
import re
import subprocess
import sys

MISSED = 15     # of a hundred
NUMBERS = range(-4, 13)
LENGTHS = range(0, 9)
BLOCKS = ["copy { self.p.n += 1 }", "copy { if self.p.n >= 0 { self.p.n += 1 } }",
          "drop { self.p.n += 1 }", "drop { if self.p.n >= 0 { self.p.n += 1 } }"]

PROGRAM = '''import time
object Page {
    var n: Int
    init() { self.n = 0 }
}
val GATE = Mutex(0)
val SIDE = Mutex(0)
object W {
    val p: shared Page
    init(p: shared Page) { self.p = p }
    %s
}
func work(m: [Int], b: W, n: Int, f: Bool) {
%s    for %s parallel {
%s    }
}
func main() {
    var m: [Int] = []
    for i in range(Time.now_ms() %% 9) { m.push(i) }
    work(m, W(shared Page()), Time.now_ms() %% 11 - 2, Time.now_ms() %% 2 == 0)
}
'''


def quotient(a, b):
    return abs(a) // b * (1 if a >= 0 else -1)


# What is asked about: its text, and what it is for `n` and the length.
VALUES = [("n", lambda n, l: n)] * 4 + [("m.len()", lambda n, l: l)] * 4 + [
    ("n + 1", lambda n, l: n + 1), ("n - 1", lambda n, l: n - 1), ("n + 2 - 1", lambda n, l: n + 1), ("2 + n", lambda n, l: n + 2),
    ("m.len() + 1", lambda n, l: l + 1), ("m.len() - 1", lambda n, l: l - 1), ("m.len() - 2", lambda n, l: l - 2),
    ("n * 2", lambda n, l: n * 2), ("n / 2", lambda n, l: quotient(n, 2)), ("n % 3", lambda n, l: n - 3 * quotient(n, 3)),
    ("m.len() * 2", lambda n, l: l * 2), ("n + m.len()", lambda n, l: n + l)]
# Numbers that have a name before the loop: how it is calculated, and what it is.
NAMED = [("a", "n * 2", lambda n, l: n * 2), ("z", "a + 1", lambda n, l: n * 2 + 1), ("h", "n / 2", lambda n, l: quotient(n, 2)),
         ("o", "n % 3", lambda n, l: n - 3 * quotient(n, 3)), ("w", "n", lambda n, l: n), ("last", "n - 1", lambda n, l: n - 1),
         ("e", "m.len() / 2", lambda n, l: l // 2), ("t", "10 - n", lambda n, l: 10 - n), ("y", "n + m.len()", lambda n, l: n + l)]
OPERATORS = {"<": lambda a, b: a < b, "<=": lambda a, b: a <= b, ">": lambda a, b: a > b, ">=": lambda a, b: a >= b,
             "==": lambda a, b: a == b, "!=": lambda a, b: a != b}
# The other side, for the turn `i`.
BOUNDS = [("i", lambda i: i)] * 3 + [("i + 1", lambda i: i + 1), ("i + 2", lambda i: i + 2), ("i - 1", lambda i: i - 1),
                                     ("i * 2", lambda i: i * 2), ("3 - i", lambda i: 3 - i)] + [(str(k), lambda i, k=k: k) for k in range(5)]
TURNS = [("range(%d)" % k, lambda n, l, k=k: k) for k in (2, 2, 3, 4, 8)] + [
    ("range(n)", lambda n, l: n), ("range(n)", lambda n, l: n), ("range(n - 1)", lambda n, l: n - 1), ("range(n + 1)", lambda n, l: n + 1),
    ("range(n / 2)", lambda n, l: quotient(n, 2)), ("range(m.len())", lambda n, l: l), ("range(m.len() - 1)", lambda n, l: l - 1)]


ELEMENTS = range(-3, 8)


class Loop:
    def __init__(self, seed, wide=False):
        self.r = random.Random("%s %d" % ("answers wide" if wide else "answers", seed))
        self.wide = wide
        self.block = self.r.choice(BLOCKS)
        self.turns = self.r.choice(TURNS)
        self.own = wide and self.r.random() < .5     # the turns ask about elements of their own
        if self.own:
            self.turns = ("range(m.len())", lambda n, l: l)
        elif wide and self.r.random() < .3:
            name = self.r.choice(NAMED)
            self.turns = ("range(%s)" % name[0], name[2])
        self.names = 0
        self.body = self.statements(0, False)

    def condition(self):
        """Its text, and whether it is so for the turn `i` whose element is `x`."""
        if self.wide and self.r.random() < .6:
            op, (bound, at) = self.r.choice(list(OPERATORS)), self.r.choice(BOUNDS)
            if not self.own:
                name = self.r.choice(NAMED)
                return "%s %s %s" % (name[0], op, bound), lambda i, n, l, f, x: OPERATORS[op](name[2](n, l), at(i))
            value, add = self.r.choice([("m[i]", 0), ("m[i]", 0), ("m[i] + 1", 1)])
            if self.r.random() < .3:
                return "n %s %s" % (op, value), lambda i, n, l, f, x: OPERATORS[op](n, x + add)
            return "%s %s %s" % (value, op, bound), lambda i, n, l, f, x: OPERATORS[op](x + add, at(i))
        k = self.r.random()
        if k < .68:
            value, op, bound = self.r.choice(VALUES), self.r.choice(list(OPERATORS)), self.r.choice(BOUNDS)
            text = "%s %s %s" % (value[0], op, bound[0]) if self.r.random() < .8 else None
            if text is None:    # the other way round
                text = "%s %s %s" % (bound[0], {"<": ">", ">": "<", "<=": ">=", ">=": "<="}.get(op, op), value[0])
            return text, lambda i, n, l, f, x: OPERATORS[op](value[1](n, l), bound[1](i))
        if k < .80:
            at = self.r.randrange(3)
            return "i == %d" % at, lambda i, n, l, f, x: i == at
        if k < .92:
            return ("f", lambda i, n, l, f, x: f) if self.r.random() < .5 else ("not f", lambda i, n, l, f, x: not f)
        return "Time.now_ms() % 2 == 0", None

    def statements(self, depth, held):
        out = []
        for _ in range(self.r.choice([1, 1, 2]) if depth else self.r.choice([1, 2, 2])):
            k = self.r.random()
            if depth > 2 or (depth and k < .4):
                self.names += 1
                out.append(("write", "v%d" % self.names))
            elif k < .82:
                out.append(("if", self.condition(), self.statements(depth + 1, held),
                            self.statements(depth + 1, held) if self.r.random() < .3 else []))
            elif k < .92 and not held:
                self.names += 1
                out.append(("lock", self.r.choice(["GATE", "GATE", "SIDE"]), "g%d" % self.names, self.statements(depth + 1, True)))
            elif not held:
                out.append(("touch", self.r.choice(["GATE", "SIDE"])))
        return out


def program(loop):
    """The program: with the numbers that it names, and `for x in m` where no turn
    asks which one it is."""
    body, before = text(loop.body, 8), ""
    head = "i in " + loop.turns[0]
    used = body + " " + head
    for name, how, _ in reversed(NAMED if loop.wide else []):
        if re.search(r"\b%s\b" % name, used):
            before = "    val %s = %s\n%s" % (name, how, before)
            used += " " + how
    if loop.own and not re.search(r"\bi\b", body.replace("m[i]", "")):
        head, body = "x in m", body.replace("m[i]", "x")
    return PROGRAM % (loop.block, before, head, body)


def text(body, by):
    out = ""
    for s in body:
        pad = " " * by
        if s[0] == "write":
            out += "%s{ val %s = b }\n" % (pad, s[1])
        elif s[0] == "touch":
            out += "%s%s.lock().set(1)\n" % (pad, s[1])
        elif s[0] == "lock":
            out += "%s{\n%s    val %s = %s.lock()\n%s%s}\n" % (pad, pad, s[2], s[1], text(s[3], by + 4), pad)
        else:
            out += "%sif %s {\n%s%s}" % (pad, s[1][0], text(s[2], by + 4), pad)
            out += " else {\n%s%s}\n" % (text(s[3], by + 4), pad) if s[3] else "\n"
    return out


def writes(body, held, world, met):
    """The locks that are held at each write that the turn may do. `met`: the
    writes that any turn came to."""
    out = set()
    for s in body:
        if s[0] == "write":
            out.add(held)
            met.add(s[1])
        elif s[0] == "lock":
            out |= writes(s[3], held | {s[1]}, world, met)
        elif s[0] == "if":
            yes = s[1][1](*world) if s[1][1] else None   # (a clock says what it likes)
            if yes is not False:
                out |= writes(s[2], held, world, met)
            if yes is not True:
                out |= writes(s[3], held, world, met)
    return out


def races(loop, met):
    # What no turn asks about need not be tried. (Of two lists, the longer one has the turns of the other.)
    asked = program(loop).split("func work")[1].split("func main")[0].split("\n", 1)[1]
    numbers = NUMBERS if re.search(r"\bn\b", asked) else (0,)
    lengths = LENGTHS if "m.len()" in asked.replace("range(m.len())", "") or not loop.own else LENGTHS[-1:]
    flags = (False, True) if re.search(r"\bf\b", asked) else (False,)
    for n in numbers:
        for l in lengths:
            for f in flags:
                before = set()
                for i in range(max(0, loop.turns[1](n, l))):
                    now = set()
                    for x in ELEMENTS if loop.own else (0,):
                        now |= writes(loop.body, frozenset(), (i, n, l, f, x), met)
                    if any(not (a & b) for a in before for b in now):
                        return True
                    before |= now
    return False


def told_apart(loop):
    """Are there as many turns as something calculated says of a number that the
    turns ask about, or do they ask about something calculated from it?"""
    asked = " ".join(re.findall(r"if ([^{]*)", text(loop.body, 0)))
    for name in (r"\bn\b", r"\bm\.len\(\)"):
        by = r"%s [*/%%]|\+ %s|%s \+ m" % (name, name, name)
        if re.search(name, loop.turns[0]) and re.search(name, asked) and re.search(by, loop.turns[0] + " " + asked):
            return True
    return False


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ironc")
    ap.add_argument("out")
    ap.add_argument("first", type=int)
    ap.add_argument("last", type=int)
    ap.add_argument("-j", type=int, default=2)
    ap.add_argument("--mode", default="off")
    ap.add_argument("--wide", action="store_true")
    ap.add_argument("--list", action="store_true", help="the seeds of the races that are accepted")
    a = ap.parse_args()
    ironc = os.path.abspath(a.ironc)
    os.makedirs(a.out, exist_ok=True)

    def one(seed):
        loop = Loop(seed, a.wide)
        path = os.path.join(a.out, "%d.iron" % seed)
        with open(path, "w") as f:
            f.write(program(loop))
        p = subprocess.run([ironc, "check", "--borrow-check=" + a.mode, path], capture_output=True, text=True, timeout=120)
        codes = set(re.findall(r"error\[(E\d+)\]", p.stdout + p.stderr))
        met = set()
        race = races(loop, met)
        if (p.returncode != 0) != bool(codes) or not codes <= {"E0379"}:
            return seed, "bad", (p.stdout + p.stderr)[:600]
        if codes and not race and (told_apart(loop) or len(met) < len(re.findall(r"val v", text(loop.body, 0)))):
            return seed, "dead", ""
        if codes and not race:
            return seed, "bad", "a correct program is refused, for i in %s, %s:\n%s" % (loop.turns[0], loop.block, text(loop.body, 4))
        os.remove(path)
        return seed, "refused" if codes else "missed" if race else "accepted", ""

    with concurrent.futures.ThreadPoolExecutor(a.j) as ex:
        found = list(ex.map(one, range(a.first, a.last + 1)))
    bad = ["seed %d: %s" % (seed, why) for seed, how, why in found if how == "bad"]
    n = {how: [seed for seed, h, _ in found if h == how] for how in ("refused", "missed", "accepted", "dead")}
    if len(n["missed"]) * 100 > MISSED * (len(n["missed"]) + len(n["refused"])):
        bad.append("too many races are accepted: seeds %s" % n["missed"])
    if a.list:
        print("accepted races:", *n["missed"])
    for b in bad:
        print(b)
    print("turn_answers_fuzz %s: %d races refused, %d accepted, %d correct loops accepted, %d wrong, %d refused for what is not told"
          % ("FAILED" if bad else "OK", len(n["refused"]), len(n["missed"]), len(n["accepted"]), len(bad), len(n["dead"])))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
