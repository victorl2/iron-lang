#!/usr/bin/env python3
"""Can two turns be at one write when a value that they hand on decides it (#3835)?

Writes random turns of a parallel `for` that count under a lock, take one of
a number of places and give it back, ask and change an atomic, send and
receive on a channel, defer a write, call a method of an interface value,
and choose what they write by what they got: a global, or an element of a
list. The truth is a model of the same turn: all of them are stepped through
every order they can run in, from what the program declares. One program in
four has a file for each loop, so that no other code changes the locks; in
the rest the check has to do without knowing what they hold.

The answer is a check without the borrow checker. A report that names two
turns must be a race of the model: that is what fails. A race that is
accepted is counted only.

Usage: turn_state_fuzz.py IRONC WORKDIR FIRST COUNT [-jN] [--missed]
"""
import concurrent.futures
import os
import random
import re
import subprocess
import sys

CASES = 25
TURNS = 3
STATES = 12000
LOCKS = ("A", "B")
NAMES = ("x", "y")          # the locals of a turn

# A value: a number, a local, `i`, or (op, value, value). A condition:
# (op, value, number).


def value(r, depth=0):
    k = r.random()
    if k < 0.35:
        return r.choice(NAMES)
    if k < 0.6:
        return "i"
    if k < 0.75 or depth:
        return r.randrange(3)
    return (r.choice(("+", "%", "/")), value(r, 1), r.randrange(1, 4))


def condition(r):
    return (r.choice(("==", "==", "==", "<", ">")), value(r), r.randrange(3))


def draw(r, depth, held, kinds):
    out = []
    for _ in range(r.choice((1, 2, 2, 3) if depth else (2, 3, 4, 5))):
        free = [l for l in LOCKS if l not in held]
        some = ["write"] * 4 + ["if"] * (5 if depth < 2 else 0) + ["defer"]
        if "lock" in kinds and free:
            some += ["with"] * 2 * (depth < 2) + ["count", "take", "give", "get", "set"] * 2
        if "atomic" in kinds:
            some += ["add", "load", "store", "cas", "cas"]
        if "channel" in kinds:
            some += ["send", "recv"]
        k = r.choice(some)
        sub = lambda more=(): draw(r, depth + 1, held | set(more), kinds)
        x = r.choice(NAMES)
        if k in ("write", "defer"):
            out.append((k, r.choice((("T", 0), ("T", 1), ("S",), ("P", value(r)), ("P", value(r)))) if k == "write" else ("T", r.randrange(2))))
        elif k == "if":
            out.append(("if", condition(r), sub(), sub() if r.random() < 0.4 else []))
        elif k == "with":
            l = r.choice(free)
            out.append(("with", l, sub([l])))
        elif k == "count":
            out.append(("count", r.choice(free), x, r.randrange(1, 3)))
        elif k in ("take", "get"):
            out.append((k, r.choice(free), x))
        elif k == "give":
            out.append((k, r.choice(free)))
        elif k == "set":
            out.append((k, r.choice(free), value(r)))
        elif k == "add":
            out.append((k, x, r.randrange(1, 3)))
        elif k in ("load", "recv"):
            out.append((k, x))
        elif k in ("store", "send"):
            out.append((k, value(r)))
        else:
            out.append(("cas", x, r.randrange(2), r.randrange(1, 3)))
    return out


def text(v):
    if isinstance(v, tuple):
        return "(%s %s %s)" % (text(v[1]), v[0], text(v[2]))
    return str(v)


def written(c, body, w):
    out = []
    for s in body:
        k = s[0]
        if k == "write" or k == "defer":
            t = s[1]
            line = ("bump%d_%d()" % (c, t[1]) if t[0] == "T" else "horn%d.shout()" % c if t[0] == "S"
                    else "poke%d(P%d[%s %% 3])" % (c, c, text(t[1])))
            out.append(("defer " if k == "defer" else "") + line)
        elif k == "if":
            out += ["if %s %s %d {" % (text(s[1][1]), s[1][0], s[1][2])] + ["    " + x for x in written(c, s[2], w) or ["pass()"]]
            if s[3]:
                out += ["} else {"] + ["    " + x for x in written(c, s[3], w)]
            out.append("}")
        elif k == "with":
            w[0] += 1
            out += ["if true {", "    val h%d = %s%d.lock()" % (w[0], s[1], c)] + ["    " + x for x in written(c, s[2], w)] + ["}"]
        elif k == "count":
            out.append("%s = count(%s%d, %d)" % (s[2], s[1], c, s[3]))
        elif k == "take":
            out.append("%s = take_one(%s%d)" % (s[2], s[1], c))
        elif k == "give":
            out.append("give_one(%s%d)" % (s[1], c))
        elif k == "get":
            out.append("%s = %s%d.lock().get()" % (s[2], s[1], c))
        elif k == "set":
            out.append("%s%d.lock().set(%s)" % (s[1], c, text(s[2])))
        elif k == "add":
            out.append("%s = N%d.add(%d)" % (s[1], c, s[2]))
        elif k == "load":
            out.append("%s = N%d.get()" % (s[1], c))
        elif k == "store":
            out.append("N%d.set(%s)" % (c, text(s[1])))
        elif k == "cas":
            out.append("%s = done(N%d.compare_and_set(%d, %d))" % (s[1], c, s[2], s[3]))
        elif k == "send":
            out.append("C%d.send(%s)" % (c, text(s[1])))
        elif k == "recv":
            out.append("%s = C%d.recv()" % (s[1], c))
    return out


def number(v, turn, regs):
    if isinstance(v, tuple):
        a, b = number(v[1], turn, regs), v[2]
        return a + b if v[0] == "+" else a % b if v[0] == "%" else a // b
    return turn if v == "i" else regs[NAMES.index(v)] if isinstance(v, str) else v


def compiled(body, code):
    """The steps of the model. What a block defers is done at its end, the
    last first, under the locks of the block."""
    later = []
    for s in body:
        k = s[0]
        if k == "defer":
            later.append(s[1])
        elif k == "if":
            j = len(code)
            code.append(None)
            compiled(s[2], code)
            e = len(code)
            code.append(None)
            code[j] = ("unless", s[1], len(code))
            compiled(s[3], code)
            code[e] = ("jump", len(code))
        elif k == "with":
            code.append(("lock", s[1]))
            compiled(s[2], code)
            code.append(("unlock", s[1]))
        elif k in ("count", "take", "give", "get", "set"):
            code += [("lock", s[1]), s, ("unlock", s[1])]
        else:
            code.append(s)
    for t in reversed(later):
        code.append(("write", t))
    return code


def races(body, start, shouts, room):
    code = compiled(body, [])
    out = set()
    for a, b in ((start["A"], start["B"]),):
        first = ((0,) * TURNS, ((0, 0),) * TURNS, (a, b, start["N"]), (0, 0), ())
        seen, work = {first}, [first]
        while work:
            pcs, regs, mem, held, queue = work.pop()
            at = {}
            for t in range(TURNS):
                if pcs[t] < len(code) and code[pcs[t]][0] == "write":
                    w = code[pcs[t]][1]
                    w = ("P", number(w[1], t, regs[t]) % 3) if w[0] == "P" else ("T", 0) if w[0] == "S" else w
                    if code[pcs[t]][1][0] != "S" or shouts:
                        at.setdefault(w, []).append(t)
            out.update(w for w, ts in at.items() if len(ts) > 1)
            for t in range(TURNS):
                if pcs[t] >= len(code):
                    continue
                s, to, reg, m, h, q = code[pcs[t]], pcs[t] + 1, list(regs[t]), list(mem), list(held), queue
                k = s[0]
                if k == "unless":
                    v, n = number(s[1][1], t, reg), s[1][2]
                    if not (v == n if s[1][0] == "==" else v < n if s[1][0] == "<" else v > n):
                        to = s[2]
                elif k == "jump":
                    to = s[1]
                elif k == "lock":
                    if h[LOCKS.index(s[1])]:
                        continue
                    h[LOCKS.index(s[1])] = 1
                elif k == "unlock":
                    h[LOCKS.index(s[1])] = 0
                elif k in ("count", "get", "take", "give", "set"):
                    l = LOCKS.index(s[1])
                    if k in ("count", "get"):
                        reg[NAMES.index(s[2])] = m[l]
                    if k == "count":
                        m[l] += s[3]
                    elif k == "take":
                        reg[NAMES.index(s[2])] = int(m[l] > 0)
                        m[l] -= m[l] > 0
                    elif k == "give":
                        m[l] += 1
                    elif k == "set":
                        m[l] = number(s[2], t, reg)
                elif k == "add":
                    m[2] += s[2]
                    reg[NAMES.index(s[1])] = m[2]
                elif k == "load":
                    reg[NAMES.index(s[1])] = m[2]
                elif k == "store":
                    m[2] = number(s[1], t, reg)
                elif k == "cas":
                    reg[NAMES.index(s[1])] = int(m[2] == s[2])
                    m[2] = s[3] if m[2] == s[2] else m[2]
                elif k == "send":
                    if len(q) >= room:
                        continue
                    q = q + (number(s[1], t, reg),)
                elif k == "recv":
                    if not q:
                        continue
                    reg[NAMES.index(s[1])], q = q[0], q[1:]
                n = (pcs[:t] + (to,) + pcs[t + 1:], regs[:t] + (tuple(reg),) + regs[t + 1:], tuple(m), tuple(h), q)
                if n not in seen:
                    seen.add(n)
                    work.append(n)
                    if len(seen) > STATES:
                        return None
    return out


HEAD = """import atomic
import channel

func pass() {}
func done(b: Bool) -> Int {
    if b { return 1 }
    return 0
}
func count(m: Mutex[Int], by: Int) -> Int {
    val g = m.lock()
    val n = g.get()
    g.set(n + by)
    return n
}
func take_one(m: Mutex[Int]) -> Int {
    val g = m.lock()
    if g.get() > 0 {
        g.set(g.get() - 1)
        return 1
    }
    return 0
}
func give_one(m: Mutex[Int]) {
    val g = m.lock()
    g.set(g.get() + 1)
}
"""


def program(seed, only=None):
    r = random.Random(seed)
    head, main, truth = [HEAD], ["func main() {"], []
    for c in range(CASES):
        kinds = r.choice((("lock",), ("lock",), ("atomic",), ("lock", "atomic"), ("lock", "channel"), ("channel",)))
        body = draw(r, 0, frozenset(), kinds)
        start = {l: r.randrange(3) for l in LOCKS}
        start["N"] = r.randrange(2)
        shouts, room = r.random() < 0.6, r.randrange(1, 4)
        if only not in (None, c):
            truth.append((None, body, start))
            continue
        for l in LOCKS:
            head.append("val %s%d = Mutex(%d)" % (l, c, start[l]))
        head += ["val N%d = AtomicInt.new(%d)" % (c, start["N"]), "val C%d: Channel[Int] = Channel[Int](%d)" % (c, room)]
        for g in range(2):
            head += ["var T%d_%d = 0" % (c, g), "func bump%d_%d() { T%d_%d += 1 }" % (c, g, c, g)]
        head += ["object Page%d {\n    var n: Int\n    init(n: Int) { self.n = n }\n}" % c,
                 "val P%d: [shared Page%d] = [%s]" % (c, c, ", ".join(["shared Page%d(0)" % c] * 3)),
                 "func poke%d(p: shared Page%d) { p.n += 1 }" % (c, c),
                 "interface Loud%d { readonly func shout() }" % c,
                 "object Horn%d impl Loud%d {\n    val k: Int\n    readonly func shout() { bump%d_0() }\n}" % (c, c, c),
                 "object Calm%d impl Loud%d {\n    val k: Int\n    readonly func shout() {}\n}" % (c, c),
                 "val horn%d: Loud%d = %s%d(1)" % (c, c, "Horn" if shouts else "Calm", c)]
        head += ["func turn%d(i: Int) {" % c, "    var x = 0", "    var y = 0"] + ["    " + x for x in written(c, body, [0])] + ["}"]
        if seed % 3 == 0 and only is None:
            main.append("    A%d.lock().set(%d)" % (c, start["A"]))
        main.append("    for i in range(%d) parallel { turn%d(i) }" % (TURNS, c))
        truth.append((races(body, start, shouts, room), body, start))
    return "\n".join(head + main + ["}"]) + "\n", truth


def judge(args):
    ironc, work, seed, show = args
    total, bad, missed = {}, [], []
    for only in range(CASES) if seed % 4 == 1 else (None,):
        n, b, m = judge_file(ironc, work, seed, only)
        bad += b
        missed += m
        for k, v in n.items():
            total[k] = total.get(k, 0) + v
    return seed, total, bad, missed if show else []


def judge_file(ironc, work, seed, only):
    src, truth = program(seed, only)
    path = os.path.join(work, "turn_state_%d%s.iron" % (seed, "" if only is None else "_%d" % only))
    with open(path, "w") as f:
        f.write(src)
    p = subprocess.run([ironc, "check", "--borrow-check=off", path], capture_output=True, text=True, timeout=120)
    out = p.stdout + p.stderr
    n = dict(followed=0, read=0, one_path=0, missed=0, right=0, left_out=0)
    bad, missed = [], []
    other = set(re.findall(r"error\[(E\d+)\]", out)) - {"E0380"}
    if other or (p.returncode and "E0380" not in out):
        return n, ["seed %d: %s: %s" % (seed, sorted(other), out[:600])], []
    said = {}
    for m in re.finditer(r"error\[E0380\]: (.*writes the global `([TP]\d+(?:_\d)?)`.*)", out):
        said[m.group(2)] = m.group(1)
    for c, (true, body, start) in enumerate(truth):
        if only not in (None, c):
            continue
        for name in ("T%d_0" % c, "T%d_1" % c, "P%d" % c):
            line = said.get(name)
            if true is None:
                n["left_out"] += 1
                continue
            here = {w for w in true if (w[0] == "P") == (name[0] == "P") and (w[0] == "P" or w[1] == int(name[-1]))}
            place = re.search(r"both write `P\d+\[(\d+)\]", line or "")
            race = ("P", int(place.group(1))) in here if place else bool(here)
            if line and re.search(r"turns \d+ and \d+", line):
                n["followed"] += 1
                if not race:
                    bad.append("seed %d: %s is refused and no two turns meet there: %s\n  %s %s" % (seed, name, line, body, start))
            elif line:
                n["read" if race else "one_path"] += 1
            else:
                n["missed" if race else "right"] += 1
                if race and not any(s.startswith(("T%d_" % c)) or s == "P%d" % c for s in said):
                    missed.append("seed %d: %s: a race is accepted: %s %s" % (seed, name, body, start))
    if not bad:
        os.unlink(path)
    return n, bad, missed


def main():
    args = [a for a in sys.argv[1:] if not a.startswith("-")]
    jobs = next((int(a[2:]) for a in sys.argv[1:] if a.startswith("-j")), 2)
    ironc, work, first, count = args[0], args[1], int(args[2]), int(args[3])
    os.makedirs(work, exist_ok=True)
    total, wrong = {}, []
    with concurrent.futures.ProcessPoolExecutor(jobs) as pool:
        for _, n, bad, missed in pool.map(judge, [(ironc, work, s, "--missed" in sys.argv) for s in range(first, first + count)]):
            wrong += bad
            for m in missed:
                print(m)
            for k, v in n.items():
                total[k] = total.get(k, 0) + v
    for b in wrong[:20]:
        print(b)
    print("turn_state_fuzz %s: seeds %d to %d: %d refused by following turns, %d by the reading; accepted: %d with no race, "
          "%d with one; %d without one refused for what one path writes; %d not modelled; %d wrong"
          % ("FAILED" if wrong else "OK", first, first + count - 1, total["followed"], total["read"], total["right"],
             total["missed"], total["one_path"], total["left_out"], len(wrong)))
    return 1 if wrong else 0


if __name__ == "__main__":
    sys.exit(main())
