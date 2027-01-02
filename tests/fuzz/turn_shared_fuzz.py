#!/usr/bin/env python3
"""Turns of a parallel `for` that ask what other turns change (#4203).

`if i == 6 { on.set(2) }` and `if i < 2 { if on.get() > i { val c = b } }`: whether
two turns come to the copy at once is up to the order that they run in. The turns of
these random loops set, add to and read an atomic `on` and a number in a lock `m`, and
copy `b`, whose block writes a page that every turn has a handle to. What the two hold
at first is a number, or what a clock says, and `work` may be called twice.

What is right is not told by rules but tried: every order of the steps of all turns is
followed, from everything that may be there at first, and they race when two of them can
be about to write at once.

  - a loop in which no two turns race is accepted;
  - one in which they do is refused with E0379. Up to MISSED of a hundred may be accepted.

STRICTER are seeds of correct loops that are refused: a turn asks for a value that the
atomic or the lock never has, and it is not shown that no caller puts it there
(never_together in borrow_turn_run.c).

Usage: turn_shared_fuzz.py IRONC OUT_DIR FIRST LAST [-jN] [--mode off|on|strict] [--list]
"""
import argparse
import concurrent.futures
import os
import random
import re
import subprocess
import sys

MISSED = 1      # of a hundred
STRICTER = {1208, 1422, 1573, 1672, 1771, 1978, 2622, 2974, 3213, 3813, 4275, 4420, 4520, 4628, 4644}
STATES = 60000  # of the turns, for one start; a loop with more is left out
BLOCKS = ["copy { self.p.n += 1 }", "drop { self.p.n += 1 }", "copy { for k in range(200000) { self.p.n = (self.p.n * 3 + 1) % 1000003 } }"]
OPERATORS = {"<": lambda a, b: a < b, ">": lambda a, b: a > b, "==": lambda a, b: a == b, "!=": lambda a, b: a != b, ">=": lambda a, b: a >= b}

PROGRAM = '''import time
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
func work(on: AtomicInt, m: Mutex[Int], b: W) {
    for i in range(%d) parallel {
%s    }
}
func main() {
    val on = AtomicInt.new(%s)
    val m = Mutex(%s)
    val b = W(shared Page())
%s}
'''


class Loop:
    def __init__(self, seed):
        self.r = r = random.Random("shared %d" % seed)
        self.block = r.choice(BLOCKS)
        self.turns = r.choice([2, 3, 4, 6, 8, 8])
        self.names = 0
        self.first = [r.choice([("0", (0,)), ("0", (0,)), ("1", (1,)), ("3", (3,)), ("Time.now_ms() % 3", (0, 1, 2))]) for _ in range(2)]
        self.calls = 2 if r.random() < .2 else 1
        self.body = []
        for _ in range(r.choice([2, 2, 3])):     # each for a turn or a few, so that not all orders are too many
            to = r.choice([("i == %d" % k, lambda i, k=k: i == k) for k in range(self.turns)] + [("i < 2", lambda i: i < 2)] * 4 +
                          ([("i >= %d" % (self.turns - 2), lambda i, k=self.turns - 2: i >= k)] * 2 if self.turns > 3 else []) + ([("", lambda i: True)] if self.turns < 4 else []))
            steps = self.steps(0, False, None)
            self.body += [("turn", to, steps)] if to[0] else steps

    def name(self, letter):
        self.names += 1
        return "%s%d" % (letter, self.names)

    def steps(self, depth, held, known):
        r, out = self.r, []
        for _ in range(r.choice([1, 2]) if depth else r.choice([1, 1, 2])):
            k = r.random()
            number = r.choice([0, 1, 1, 2, 3])
            if depth and k < .5 or depth > 2:
                out.append(("write", self.name("c")))
            elif k < .15:
                out.append(("set", number))
            elif k < .45:
                v = self.name("v")
                how = r.choice([("get",), ("get",), ("add", r.choice([1, 1, -1])), ("swap", number)])
                out.append(("atomic", v, how))
                out.append(self.ask(v, depth, held))
            elif k < .55:
                out.append(("cas", number, r.choice([0, 1, 2]), self.steps(depth + 1, held, None)))
            elif held:
                out.append(r.choice([("put", held, number), ("raise", held, 1), ("write", self.name("c"))]))
            else:
                g, v = self.name("g"), self.name("v")
                inside = [("look", v, g)]
                if r.random() < .5:
                    inside.append(r.choice([("put", g, number), ("raise", g, 1)]))
                if r.random() < .5:      # what was found decides inside the lock, or after it
                    out.append(("lock", g, inside + [self.ask(v, depth, g)], None))
                else:
                    out.append(("lock", g, inside, v))
                    out.append(self.ask(v, depth, held))
        return out

    def ask(self, v, depth, held):
        op, (bound, at) = self.r.choice(list(OPERATORS)), self.r.choice([("i", lambda i: i)] + [(str(k), lambda i, k=k: k) for k in (0, 1, 1, 2, 3)])
        return ("if", v, op, bound, at, self.steps(depth + 1, held, v))


def text(steps, by):
    out, pad = "", " " * by
    for s in steps:
        if s[0] == "turn":
            out += "%sif %s {\n%s%s}\n" % (pad, s[1][0], text(s[2], by + 4), pad)
        elif s[0] == "write":
            out += "%s{ val %s = b }\n" % (pad, s[1])
        elif s[0] == "set":
            out += "%son.set(%d)\n" % (pad, s[1])
        elif s[0] == "atomic":
            out += "%sval %s = on.%s(%s)\n" % (pad, s[1], s[2][0], "".join(map(str, s[2][1:])))
        elif s[0] == "cas":
            out += "%sif on.compare_and_set(%d, %d) {\n%s%s}\n" % (pad, s[1], s[2], text(s[3], by + 4), pad)
        elif s[0] == "if":
            out += "%sif %s %s %s {\n%s%s}\n" % (pad, s[1], s[2], s[3], text(s[5], by + 4), pad)
        elif s[0] == "put":
            out += "%s%s.set(%d)\n" % (pad, s[1], s[2])
        elif s[0] == "raise":
            out += "%s%s.set(%s.get() + %d)\n" % (pad, s[1], s[1], s[2])
        elif s[0] == "look":
            out += "%sval %s = %s.get()\n" % (pad, s[1], s[2])
        elif s[0] == "lock":
            inner = text(s[2], by + 4)
            if s[3]:
                out += "%svar %s = 0\n" % (pad, s[3])
                inner = inner.replace("val %s = " % s[3], "%s = " % s[3])
            out += "%s{\n%s    val %s = m.lock()\n%s%s}\n" % (pad, pad, s[1], inner, pad)
    return out


def flat(steps, i, out):
    """The steps of the turn `i`, one after the other, with jumps."""
    for s in steps:
        if s[0] == "turn":
            if s[1][1](i):
                flat(s[2], i, out)
        elif s[0] == "if":
            at = len(out)
            out.append(None)
            flat(s[5], i, out)
            out[at] = ("unless", s[1], OPERATORS[s[2]], s[4](i), len(out))
        elif s[0] == "cas":
            at = len(out)
            out.append(None)
            flat(s[3], i, out)
            out[at] = ("cas", s[1], s[2], len(out))
        elif s[0] == "lock":
            out.append(("take",))
            flat(s[2], i, out)
            out.append(("leave",))
        else:
            out.append(s)
    return out


def step(op, at, known, on, m, owner, turn):
    """What is there after it, or None when the turn has to wait."""
    name = op[0]
    if name == "take":
        return None if owner is not None else (at + 1, known, on, m, turn)
    if name == "leave":
        return at + 1, known, on, m, None
    if name == "unless":
        return (at + 1 if op[2](dict(known)[op[1]], op[3]) else op[4]), known, on, m, owner
    if name == "cas":
        return (at + 1, known, op[2], m, owner) if on == op[1] else (op[3], known, on, m, owner)
    if name == "set":
        return at + 1, known, op[1], m, owner
    if name == "atomic":
        how = op[2]
        now = on if how[0] == "get" else on + how[1] if how[0] == "add" else how[1]
        gives = now if how[0] == "add" else on
        return at + 1, known + ((op[1], gives),), now, m, owner
    if name == "look":
        return at + 1, known + ((op[1], m),), on, m, owner
    if name == "put":
        return at + 1, known, on, op[2], owner
    if name == "raise":
        return at + 1, known, on, m + op[2], owner
    return at + 1, known, on, m, owner      # a write


def orders(codes, on, m):
    """(do two turns come to a write at once?, what is there at the end); None: too many."""
    first = (tuple((0, ()) for _ in codes), on, m, None)
    seen, todo, ends = {first}, [first], set()
    while todo:
        turns, on, m, owner = todo.pop()
        if sum(1 for t, (at, _) in enumerate(turns) if at < len(codes[t]) and codes[t][at][0] == "write") > 1:
            return True, ends
        done = True
        for t, (at, known) in enumerate(turns):
            if at >= len(codes[t]):
                continue
            done = False
            then = step(codes[t][at], at, known, on, m, owner, t)
            if then is None:
                continue
            state = (turns[:t] + ((then[0], then[1]),) + turns[t + 1:],) + then[2:]
            if state not in seen:
                if len(seen) > STATES:
                    return None, ends
                seen.add(state)
                todo.append(state)
        if done:
            ends.add((on, m))
    return False, ends


def races(loop):
    codes = [c for c in (flat(loop.body, i, []) for i in range(loop.turns)) if c]
    starts = {(on, m) for on in loop.first[0][1] for m in loop.first[1][1]}
    many = False
    for _ in range(loop.calls):
        after = set()
        for on, m in starts:
            race, ends = orders(codes, on, m)
            if race:
                return True
            many |= race is None
            after |= ends
        starts = after
    return None if many else False


def program(loop):
    return PROGRAM % (loop.block, loop.turns, text(loop.body, 8), loop.first[0][0], loop.first[1][0], "    work(on, m, b)\n" * loop.calls)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ironc")
    ap.add_argument("out")
    ap.add_argument("first", type=int)
    ap.add_argument("last", type=int)
    ap.add_argument("-j", type=int, default=2)
    ap.add_argument("--mode", default="off")
    ap.add_argument("--list", action="store_true", help="the seeds of the races that are accepted")
    a = ap.parse_args()
    ironc = os.path.abspath(a.ironc)
    os.makedirs(a.out, exist_ok=True)

    def one(seed):
        loop = Loop(seed)
        race = races(loop)
        if race is None:
            return seed, "many", ""
        path = os.path.join(a.out, "%d.iron" % seed)
        with open(path, "w") as f:
            f.write(program(loop))
        p = subprocess.run([ironc, "check", "--borrow-check=" + a.mode, path], capture_output=True, text=True, timeout=120)
        codes = set(re.findall(r"error\[(E\d+)\]", p.stdout + p.stderr))
        if (p.returncode != 0) != bool(codes) or not codes <= {"E0379"}:
            return seed, "bad", (p.stdout + p.stderr)[:600]
        if codes and not race and a.mode == "off":
            return seed, "known" if seed in STRICTER else "bad", "a correct program is refused:\n" + program(loop).split("func work")[1]
        os.remove(path)
        return seed, "refused" if codes else "missed" if race else "accepted", ""

    with concurrent.futures.ThreadPoolExecutor(a.j) as ex:
        found = list(ex.map(one, range(a.first, a.last + 1)))
    bad = ["seed %d: %s" % (seed, why) for seed, how, why in found if how == "bad"]
    n = {how: [seed for seed, h, _ in found if h == how] for how in ("refused", "missed", "accepted", "many", "known")}
    if len(n["missed"]) * 100 > MISSED * (len(n["missed"]) + len(n["refused"])) and a.mode == "off":
        bad.append("too many races are accepted: seeds %s" % n["missed"])
    if a.list:
        print("accepted races:", *n["missed"])
    for b in bad:
        print(b)
    print("turn_shared_fuzz %s: %d races refused, %d accepted, %d correct loops accepted, %d wrong, %d refused that are known, %d left out"
          % ("FAILED" if bad else "OK", len(n["refused"]), len(n["missed"]), len(n["accepted"]), len(bad), len(n["known"]), len(n["many"])))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
