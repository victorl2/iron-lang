#!/usr/bin/env python3
"""Late rounds of long loops, and tasks that start late, before a parallel `for` (#4223).

Two kinds of random programs. In the one a turn, or the `copy` block of a value, has a loop
of many rounds, and writes a page that every turn has a handle to in rounds that conditions
on the number of the round choose. The program is run in Python, each turn alone: two turns
race when both write. In the other one `main` and tasks set and read atomics and numbers in
locks, and hand the handles of the tasks on. Every order of their steps is followed for what
`n` may be, and two turns race when it may be more than 1.

With `--more` the first kind is a function with a long loop that changes names of its own and
an object, which `main` and the turns call with different numbers, and in the second kind the
handles end in a list that is cleared, assigned or popped from.

With `--orders` there are up to three tasks, each of which waits for its own moment and may be
interrupted between two steps, with locks that are held over several of them, and handles that
are assigned to other names or come from a function in a list (#4233). Every fourth program is
of the first kind, with a `while` that does not count in the usual way.

A correct program that is refused fails the test, and so does a race in a late round that is
accepted. Of the races that the tasks lead to, MISSED of a hundred may be accepted: the orders
of a program may be too many to follow them all. `--list` prints them.

Usage: turn_late_fuzz.py IRONC OUT_DIR FIRST LAST [-jN] [--list] [--more] [--orders]
"""
import argparse
import concurrent.futures
import os
import random
import re
import subprocess
import sys

MISSED = 1      # races of a hundred that may be accepted: more orders of the steps of the tasks than are followed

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

# The loops of --orders: how long they run is told in other ways.
WHILES = {
    "first": "        var k = -1\n        while k < LAST {\n            k += 1\n",
    "not": "        var k = -1\n        while k != LAST {\n            k += 1\n",
    "true": "        var k = -1\n        while true {\n            k += 1\n            if k >= COUNT { break }\n",
}


class Rounds:
    """A long loop, in a turn or in the block."""
    def __init__(self, r, loops=("for", "for", "while")):
        self.r = r
        self.count = r.choice([300, 1000, 5000, 50000])
        self.turns = r.choice([2, 4, 8])
        self.in_block = r.random() < .4
        self.names = 0
        self.sums = ["t"] if r.random() < .5 else []
        self.loop = r.choice(loops)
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
        elif self.loop in WHILES:
            loop += WHILES[self.loop].replace("LAST", str(self.count - 1)).replace("COUNT", str(self.count)) + self.text(self.body, 12) + pad + "}\n"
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


class Sums:
    """A function with a long loop that is called more than once."""
    def __init__(self, r):
        self.r = r
        self.count = r.choice([300, 1000, 5000, 20000])
        self.body = [self.statement(0) for _ in range(r.choice([1, 2, 3]))]
        self.result = r.choice(["t", "o.n", "t", "u"])
        self.calls = [r.choice([0, 1, 2, 3]) for _ in range(2)]
        self.by_turn = r.random() < .4
        self.test = (r.choice(["==", ">", "<"]), r.choice([0, 1, 2, self.count // 2, self.count - 1]))

    def value(self):
        r, n = self.r, self.count
        return r.choice(["o.n", "o.n", "1", "2", "k", "u", "x", str(n // 2)])

    def condition(self, depth=0):
        r, n = self.r, self.count
        q = r.random()
        late = r.choice([0, 5, n // 4, n // 2, n // 2 + 1, n - 2, n - 1, n])
        if q < .55:
            return "k %s %d" % (r.choice(["==", ">", "<", "=="]), late)
        if q < .7:
            return "%s %s %s" % (r.choice(["t", "u", "o.n"]), r.choice([">", "==", "<"]), r.choice(["0", "1", "x", str(n // 4)]))
        if q < .75:
            return "k %% %d == 1" % r.choice([2, 7, n // 2])
        if depth < 1:
            return "(%s) %s (%s)" % (self.condition(1), r.choice(["and", "or"]), self.condition(1))
        return "k == x"

    def statement(self, depth):
        r = self.r
        q = r.random()
        if q < (.35 if depth else .2):
            return ("t", r.choice(["=", "+="]), self.value())
        if q < (.55 if depth else .3):
            return ("u", "+=", r.choice(["1", "2"]))
        if depth and q < .7:
            return ("o.n", r.choice(["=", "+="]), r.choice(["1", "2", "k"]))
        if depth and q < .8:
            return ("nop",)
        if depth and q < .84:
            return (r.choice(["break", "continue"]),)
        if depth > 1:
            return ("nop",)
        return ("if", [(self.condition(), [self.statement(depth + 1)]) for _ in range(r.choice([1, 1, 2, 3]))], [self.statement(depth + 1)] if r.random() < .3 else [])

    def text(self, body, by, python=False):
        pad, out = " " * by, ""
        for s in body:
            if s[0] == "nop":
                out += pad + ("pass\n" if python else "nop()\n")
            elif s[0] != "if":
                out += pad + " ".join(s) + "\n"
            else:
                for i, (c, inner) in enumerate(s[1]):
                    out += "%s%s %s %s\n%s%s" % (pad, "elif" if i else "if", c, ":" if python else "{", self.text(inner, by + 4, python), "" if python else pad + "}\n")
                if s[2]:
                    out += "%selse %s\n%s%s" % (pad, ":" if python else "{", self.text(s[2], by + 4, python), "" if python else pad + "}\n")
        return out

    def program(self):
        text = self.text(self.body, 8)
        arg = "i" if self.by_turn else "%d" % self.calls[1]
        turn = "val y = sum(Cfg(i), 1)\n        if y %s %d { val c = b }" % self.test if self.by_turn else "if n { val c = b }"
        return HEAD % "copy { self.p.n += 1 }" + """object Cfg {
    var n: Int
    init(n: Int) { self.n = n }
}
func nop() { }
func sum(%so: Cfg, x: Int) -> Int {
    var t = 0
    var u = 0
    for k in range(%d) {
%s    }
    return %s
}
func work(b: W, n: Bool) {
    for i in range(4) parallel {
        %s
    }
}
func main() {
    var first = Cfg(%d)
    var then = Cfg(%s)
    val z = sum(first, 1)
    val y = sum(then, 1)
    work(W(shared Page()), y %s %d)
}
""" % ("var " if re.search(r"o\.n \+?= ", text) else "", self.count, text, self.result, turn.replace("sum(Cfg(i), 1)", "sum(own, 1)").replace("val y", "var own = Cfg(i)\n        val y"),
       self.calls[0], "0" if self.by_turn else arg, self.test[0], self.test[1])

    def races(self):
        names = {}
        exec("class Cfg: pass\ndef total(n, x):\n    o = Cfg(); o.n = n; t = u = 0\n    for k in range(%d):\n%s    return %s\n"
             % (self.count, self.text(self.body, 8, True), self.result), names)

        def copies(n):
            return eval("%d %s %d" % ((names["total"](n, 1),) + self.test))
        return sum(copies(i) for i in range(4)) > 1 if self.by_turn else copies(self.calls[1])


class Tasks:
    """What `main` and its tasks do before the loop."""
    def __init__(self, r, lists=False):
        self.r = r
        self.lists = lists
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
            elif k < (.8 if self.lists else .4):
                out.append(("push", h))
                h = None
                if self.lists and r.random() < .7:
                    if r.random() < .3:
                        out.append(self.ask())
                    out.append(("gone", r.choice(["clear", "assign", "pop", "remove", "callee", "pushed"])))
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
            elif s[0] == "gone":
                out += pad + {"clear": "hs.clear()", "assign": "hs = []", "pop": "if hs.len() > 0 { val p = hs.pop() }", "remove": "if hs.len() > 0 { val p = hs.remove(0) }",
                              "callee": "ends(hs)", "pushed": "if hs.len() > 0 {\n%s    var gs: [Task[Int]] = []\n%s    gs.push(hs.pop())\n%s}" % (pad, pad, pad)}[s[1]] + "\n"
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
%sfunc main() {
    val f = AtomicInt.new(0)
    val m = Mutex(0)
    var n = 0
    var hs: [Task[Int]] = []
%s    work(AtomicInt.new(0), W(shared Page()), n)
}
''' % ("func ends(var h: [Task[Int]]) { h.clear() }\n" if self.lists else "", self.text(self.main, 4))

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
                self.pushed.append(self.same.get(s[1], s[1]))
                continue
            if s[0] == "gone":      # (each of these ends one handle or all, which waits)
                for _ in range(len(self.pushed) if s[1] in ("clear", "assign", "callee") else min(1, len(self.pushed))):
                    out.append(("join", self.pushed.pop(0 if s[1] == "remove" else -1)))
                continue
            out.append(s)
        out += [("join", self.same.get(h, h)) for h in mine]      # a handle that ends waits
        return out

    def most(self):
        self.same, self.pushed = {}, []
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


class Orders:
    """Tasks that wait for another moment each, or are interrupted between two steps (#4233).

    Each step is (what, ...) and is done at once; `lock` waits while another one has the lock.
    `main` may put a handle in the place of another one, and get handles from a function."""
    def __init__(self, r):
        self.r = r
        self.names = 0
        self.steps, self.lines = [], []     # of `main`: what it does, and the program
        self.tasks = []                     # the steps of each, the last one gives its result
        self.starts = []                    # functions that start tasks
        self.make()

    def name(self, letter):
        self.names += 1
        return "%s%d" % (letter, self.names)

    def change(self, steps, lines, pad, inside=False):
        r = self.r
        k = r.random()
        if k < .35:
            n = r.choice([0, 1, 1, 2])
            steps.append(("f", "set", n))
            lines.append("%sf.set(%d)" % (pad, n))
        elif k < .55:
            steps.append(("f", "add", 1))
            lines.append("%sval %s = f.add(1)" % (pad, self.name("x")))
        elif inside:
            steps.append(("in", "add", 1))
            lines.append("%sg.set(g.get() + 1)" % pad)
        elif k < .7:
            n = r.choice([0, 1, 2])
            steps.append(("m", "set", n))
            lines.append("%sm.lock().set(%d)" % (pad, n))
        else:
            steps.append(("lock",))
            lines += [pad + "{", pad + "    val g = m.lock()"]
            for _ in range(r.choice([1, 2, 2])):
                self.change(steps, lines, pad + "    ", True)
            steps.append(("unlock",))
            lines.append(pad + "}")

    def task(self, lines, pad, head):
        r, steps, inner = self.r, [], []
        for _ in range(r.choice([1, 1, 2])):
            self.change(steps, inner, pad + "    ")
        gives = r.choice(["f.get()", "m.lock().get()", "1"])
        steps.append(("give", gives))
        self.tasks.append(steps)
        lines += [pad + head + 'spawn("t") {'] + inner + [pad + "    return " + gives, pad + "}"]
        return len(self.tasks) - 1

    def ask(self):
        r = self.r
        op, n, by, how = r.choice(["==", "==", ">"]), r.choice([0, 1, 1, 2]), r.choice([1, 1, 2]), r.choice(["f", "f", "m"])
        self.steps.append(("ask", how, op, n, by))
        self.lines.append("    if %s %s %d { n += %d }" % ({"f": "f.get()", "m": "m.lock().get()"}[how], op, n, by))

    def make(self):
        r, live = self.r, {}        # name: the tasks it has
        for _ in range(r.choice([1, 2, 2, 3])):
            k = r.random()
            var = [h for h in live if h[0] == "k"]
            if k < .25 and len(live) > 1 and var:
                to = r.choice(var)
                h = r.choice([x for x in live if x != to and x[0] != "l"] or [None])
                if h:
                    self.lines.append("    %s = %s.take()" % (to, h))
                    self.steps.append(("join", live[to]))
                    live[to] = live.pop(h)
                    continue
            if k < .4 and var:
                to = r.choice(var)
                h = self.name("h")
                at = self.task(self.lines, "    ", "val %s = " % h)
                self.lines.append("    %s = %s.take()" % (to, h))
                self.steps += [("start", [at]), ("join", live[to])]
                live[to] = [at]
            elif k < .6:
                name, lines, mine = self.name("start"), ["func NAME(f: AtomicInt, m: Mutex[Int]) -> [Task[Int]] {", "    var hs: [Task[Int]] = []"], []
                for _ in range(r.choice([1, 1, 2])):
                    h = self.name("h")
                    mine.append(self.task(lines, "    ", "val %s = " % h))
                    lines.append("    hs.push(%s.take())" % h)
                lines[0] = lines[0].replace("NAME", name)
                self.starts += lines + ["    return hs", "}"]
                l = self.name("l")
                self.lines.append("    val %s = %s(f, m)" % (l, name))
                self.steps += [("start", [t]) for t in mine]
                live[l] = mine
            else:
                h = self.name(r.choice("hk"))
                at = self.task(self.lines, "    ", "%s %s = " % ("var" if h[0] == "k" else "val", h))
                self.steps.append(("start", [at]))
                live[h] = [at]
            if r.random() < .5:
                self.ask()
        for _ in range(r.choice([1, 2, 2, 3])):
            k = r.random()
            single = [h for h in live if h[0] != "l"]
            if single and k < .2:
                h, q = r.choice(single), self.name("q")
                n = r.choice([0, 1, 1, 2])
                self.lines += ["    val %s = await %s" % (q, h), "    if %s == %d { n += 1 }" % (q, n)]
                self.steps.append(("await", live.pop(h)[0], n))
            elif k < .35:
                self.change(self.steps, self.lines, "    ")
            else:
                self.ask()

    def program(self):
        return HEAD % "copy { self.p.n += 1 }" + """func work(on: AtomicInt, b: W, n: Int) {
    for i in range(4) parallel {
        if n > i { val c = b }
        val z = on.add(1)
    }
}
%s
func main() {
    val f = AtomicInt.new(0)
    val m = Mutex(0)
    var n = 0
%s
    work(AtomicInt.new(0), W(shared Page()), n)
}
""" % ("\n".join(self.starts), "\n".join(self.lines))

    def races(self):
        ops = {"==": lambda a, b: a == b, ">": lambda a, b: a > b}
        count = len(self.tasks)
        # where `main` is, n, f, m, who has the lock (-1: nobody, -2: main), where each task is (-1: not started), what it gave
        first = (0, 0, 0, 0, -1, (-1,) * count, (None,) * count)
        seen, todo, self.many = {first}, [first], False
        while todo:
            at, n, f, m, has, where, gave = todo.pop()
            then = []
            for who in range(-2, count):
                if who == -1 or (who >= 0 and (where[who] < 0 or where[who] == len(self.tasks[who]))) or (who == -2 and at == len(self.steps)):
                    continue
                s = self.steps[at] if who == -2 else self.tasks[who][where[who]]
                n2, f2, m2, has2, where2, gave2 = n, f, m, has, list(where), list(gave)
                asks_m = s[0] == "m" or s[0] == "lock" or s[:2] == ("ask", "m") or s == ("give", "m.lock().get()")
                if asks_m and has != -1:
                    continue
                if s[0] == "start":
                    where2[s[1][0]] = 0
                elif s[0] == "join":
                    if any(where[t] < len(self.tasks[t]) for t in s[1]):
                        continue
                elif s[0] == "await":
                    if where[s[1]] < len(self.tasks[s[1]]):
                        continue
                    n2 += gave[s[1]] == s[2]
                elif s[0] == "ask":
                    n2 += s[4] * ops[s[2]](f if s[1] == "f" else m, s[3])
                elif s[0] == "f":
                    f2 = s[2] if s[1] == "set" else f + s[2]
                elif s[0] == "m":
                    m2 = s[2]
                elif s[0] == "in":
                    m2 += s[2]
                elif s[0] == "lock":
                    has2 = who
                elif s[0] == "unlock":
                    has2 = -1
                elif s[0] == "give":
                    gave2[who] = {"f.get()": f, "m.lock().get()": m, "1": 1}[s[1]]
                if who >= 0:
                    where2[who] += 1
                then.append((at + (who == -2), n2, f2, m2, has2, tuple(where2), tuple(gave2)))
            if at == len(self.steps) and n > 1:
                return True
            for t in then:
                if t not in seen:
                    seen.add(t)
                    todo.append(t)
        return False


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ironc")
    ap.add_argument("out")
    ap.add_argument("first", type=int)
    ap.add_argument("last", type=int)
    ap.add_argument("-j", type=int, default=2)
    ap.add_argument("--list", action="store_true")
    ap.add_argument("--more", action="store_true")
    ap.add_argument("--orders", action="store_true")
    a = ap.parse_args()
    ironc = os.path.abspath(a.ironc)
    os.makedirs(a.out, exist_ok=True)

    def one(seed):
        r = random.Random(("orders %d" if a.orders else "more %d" if a.more else "late %d") % seed)
        if a.orders:
            what = Rounds(r, tuple(WHILES)) if seed % 4 == 3 else Orders(r)
        else:
            what = (Sums(r) if a.more else Rounds(r)) if seed % 2 else Tasks(r, a.more)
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
    late = [x for x in n["missed"] if (x[0] % 4 == 3 if a.orders else x[0] % 2)]      # (of a long loop none may be)
    many = len(n["missed"]) * 100 > MISSED * (len(n["missed"]) + len(n["refused"]))
    for how in ("bad", "strict", "missed"):
        for seed, _, why in n[how]:
            if how == "bad" or a.list or how == "strict" or (how == "missed" and (many or late)):
                print("seed %d %s: %s" % (seed, how, why))
    wrong = len(n["bad"]) + len(n["strict"]) + len(late) + many
    print("turn_late_fuzz %s: %d races refused, %d accepted, %d correct programs accepted, %d refused, %d bad"
          % ("FAILED" if wrong else "OK", len(n["refused"]), len(n["missed"]), len(n["accepted"]), len(n["strict"]), len(n["bad"])))
    return 1 if wrong else 0


if __name__ == "__main__":
    sys.exit(main())
