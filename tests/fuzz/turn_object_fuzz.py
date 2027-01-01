#!/usr/bin/env python3
"""Can a turn meet an object of a global that another one took out of a channel (#4029)?

Writes random parallel `for` loops whose turns receive objects that `main` put
on a channel, some of them the object of a global, use them and those of the
globals, send them on, wait for one another on a second channel and hold locks.
`main` may take some of the objects out before the loop. The truth is a model
of the same turns: all of them are stepped through every order they can run in.

The answer is a check without the borrow checker. A report that names two turns
must be a race of the model: that is what fails. A race that is accepted is
counted only.

Usage: turn_object_fuzz.py IRONC WORKDIR FIRST COUNT [-jN] [--missed]
       A seed is CASES programs.
"""
import concurrent.futures
import os
import random
import re
import subprocess
import sys

CASES = 20
STATES = 20000
ROOM = 4


class Draw:
    def __init__(self, r):
        self.r, self.turns = r, r.choice((2, 2, 3))
        self.locals = 0
        self.locks = r.random() < 0.4
        self.waits = r.random() < 0.6
        self.writes = r.random() < 0.15   # (another rule refuses most of these)

    def body(self, depth, mine, held):
        """`mine`: the locals that hold a received object."""
        r, out, mine = self.r, [], list(mine)
        for _ in range(r.choice((1, 2, 2, 3) if depth else (1, 2, 3))):
            some = ["read"] * 4 + ["write"] * self.writes + (["use"] * 8 if mine else []) + ["recv"] * 3 + ["new"]
            some += ["if"] * (12 if depth == 0 else 2 if depth == 1 else 0)
            some += ["signal", "wait"] * (2 if self.waits else 0)
            some += ["with"] * (3 if self.locks and depth < 2 and len(held) < 2 else 0)
            some += ["send", "pass"]
            k = r.choice(some)
            if k in ("read", "write"):
                out.append((k, r.randrange(2), r.randrange(3)))
            elif k == "use":
                out.append((k, r.choice(mine), r.random() < 0.7, r.randrange(3)))
            elif k == "recv":
                self.locals += 1
                mine.append(self.locals)
                out.append((k, self.locals, r.randrange(3)))
            elif k == "new":
                self.locals += 1
                mine.append(self.locals)
                out.append((k, self.locals))
            elif k == "send":
                out.append((k, r.choice(mine) if mine and r.random() < 0.5 else -1 - r.randrange(2)))
            elif k == "if":
                c = (r.choice(("==", "==", "==", "<", "!=")), r.randrange(self.turns))
                out.append((k, c, self.body(depth + 1, mine, held), self.body(depth + 1, mine, held) if r.random() < 0.6 else []))
            elif k == "with":
                l = r.choice([x for x in "AB" if x not in held])
                out.append((k, l, self.body(depth + 1, mine, held + l)))
            elif k in ("signal", "wait"):
                out.append((k,))
        return out


HEAD = """import channel

object Acc {
    var v: Int
    init(v: Int) { self.v = v }
}
var G0 = shared Acc(0)
var G1 = shared Acc(1)
val A = shared Mutex(0)
val B = shared Mutex(0)
func hit(a: shared Acc) { a.v += 1 }
func hit_more(a: shared Acc) -> Int {
    for k in range(3) { a.v += 1 }
    return a.v
}
func look(a: shared Acc) -> Int { return a.v }
func peek0() -> Int { return G0.v }
func peek1() -> Int {
    var s = 0
    for k in range(3) { s += G1.v }
    return s
}
func put(ch: shared Channel[shared Acc], a: shared Acc) { ch.send(a) }
func hit0() { G0.v += 1 }
func hit1() { G1.v += 1 }
func send0(ch: shared Channel[shared Acc]) { ch.send(G0) }
func send1(ch: shared Channel[shared Acc]) { ch.send(G1) }
func take_one(ch: shared Channel[shared Acc]) -> shared Acc { return ch.recv() }
func take_last(ch: shared Channel[shared Acc]) -> shared Acc {
    val a: shared Acc = ch.recv()
    return a
}
"""


def written(body, w):
    out = []
    for s in body:
        k = s[0]
        if k == "read":
            out.append("s += %s" % (("peek%d()", "look(G%d)", "G%d.v")[s[2]] % s[1]))
        elif k == "write":
            out.append("hit(G%d)" % s[1])
        elif k == "use" and s[2]:
            out.append(("hit(a%d)", "s += hit_more(a%d)", "a%d.v += 1")[s[3]] % s[1])
        elif k == "use":
            out.append(("s += look(a%d)", "s += a%d.v", "s += look(a%d)")[s[3]] % s[1])
        elif k == "recv":
            out.append("val a%d: shared Acc = %s" % (s[1], ("c.recv()", "take_one(c)", "take_last(c)")[s[2]]))
        elif k == "new":
            out.append("val a%d = shared Acc(7)" % s[1])
        elif k == "send":
            out.append("put(c, %s)" % ("a%d" % s[1] if s[1] > 0 else "G%d" % (-1 - s[1])))
        elif k == "signal":
            out.append("d.send(1)")
        elif k == "wait":
            out.append("s += d.recv()")
        elif k == "with":
            w[0] += 1
            out += ["if true {", "    val h%d = %s.lock()" % (w[0], s[1])] + ["    " + x for x in written(s[2], w)] + ["}"]
        elif k == "if":
            out += ["if i %s %d {" % s[1]] + ["    " + x for x in written(s[2], w) or ["s += 1"]]
            if s[3]:
                out += ["} else {"] + ["    " + x for x in written(s[3], w)]
            out.append("}")
    return out


def compiled(body, code):
    for s in body:
        k = s[0]
        if k == "if":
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
        elif k != "pass":
            code.append(s)
    return code


def access(s, turn, mine):
    """(object, is it a write), of a step that uses one."""
    if s[0] in ("read", "write"):
        return s[1], s[0] == "write"
    return (mine.get(s[1]), s[2]) if s[0] == "use" else None


def races(body, turns, queue, signals):
    """The objects of globals, 0 and 1, that two turns meet at: {(object, a
    turn that writes, the other one)}; None: too many orders. An object that
    is no global's is 2 or more."""
    code, out = compiled(body, []), set()
    first = ((0,) * turns, ((),) * turns, tuple(queue), signals, "")
    seen, work = {first}, [first]
    while work:
        pcs, regs, q, sig, held = work.pop()
        at = [access(code[pcs[t]], t, dict(regs[t])) if pcs[t] < len(code) else None for t in range(turns)]
        for a in range(turns):
            for b in range(turns):
                if a != b and at[a] and at[b] and at[a][0] == at[b][0] and at[a][1] and at[a][0] < 2:
                    out.add((at[a][0], a, b, at[b][1]))
        for t in range(turns):
            if pcs[t] >= len(code):
                continue
            s, to, reg, nq, ns, nh = code[pcs[t]], pcs[t] + 1, regs[t], q, sig, held
            k = s[0]
            if k == "unless":
                if not {"==": t == s[1][1], "<": t < s[1][1], "!=": t != s[1][1]}[s[1][0]]:
                    to = s[2]
            elif k == "jump":
                to = s[1]
            elif k == "lock":
                if s[1] in held:
                    continue
                nh = "".join(sorted(held + s[1]))
            elif k == "unlock":
                nh = held.replace(s[1], "")
            elif k == "recv":
                if not q:
                    continue
                reg, nq = reg + ((s[1], q[0]),), q[1:]
            elif k == "new":
                reg = reg + ((s[1], 9),)
            elif k == "send":
                if len(q) >= ROOM:
                    continue
                nq = q + (dict(reg)[s[1]] if s[1] > 0 else -1 - s[1],)
            elif k == "signal":
                if sig >= ROOM:
                    continue
                ns = sig + 1
            elif k == "wait":
                if not sig:
                    continue
                ns = sig - 1
            n = (pcs[:t] + (to,) + pcs[t + 1:], regs[:t] + (reg,) + regs[t + 1:], nq, ns, nh)
            if n not in seen:
                seen.add(n)
                work.append(n)
                if len(seen) > STATES:
                    return None
    return out


def by_a_callee(m):
    look, read, hit, k, send = m.groups()
    return "hit%s()" % k if hit else "send%s(c)" % send if send else "peek%s()" % (look or read)


def program(seed, case):
    r = random.Random(seed * 1000 + case)
    d = Draw(r)
    body = d.body(0, (), "")
    queue, before = [], []
    for _ in range(r.randrange(1, 5)):
        if queue and r.random() < 0.25:
            before.append("val b%d = take_one(c)" % len(before))
            queue.pop(0)
        else:
            o = r.choice((0, 0, 0, 1, 2))
            queue.append(o)
            before.append(r.choice(("put(c, %s)", "c.send(%s)")) % ("G%d" % o if o < 2 else "shared Acc(5)"))
    signals = int(r.random() < 0.2)
    lines = ["var s = 0"] + written(body, [0]) + ['if s < 0 { println("{s}") }']
    params = "c: shared Channel[shared Acc], d: shared Channel[Int]"
    head, loop, how = [HEAD], [], r.randrange(4)
    if how == 3:   # (a `threadsafe` closure may not name an object that can change)
        lines = [re.sub(r"look\(G(\d)\)|G(\d)\.v|(hit)\(G(\d)\)|put\(c, G(\d)\)", by_a_callee, x) for x in lines]
    if how == 1:
        head += ["func turn(i: Int, %s) {" % params] + ["    " + x for x in lines] + ["}"]
        lines = ["turn(i, c, d)"]
    loop = ["for i in range(%d) parallel {" % d.turns] + ["    " + x for x in lines] + ["}"]
    if r.random() < 0.25:
        loop = ["val xs = [%s]" % ", ".join(str(k) for k in range(d.turns)), "for i in xs parallel {"] + loop[1:]
    if how == 2:
        head += ["func all(%s) {" % params] + ["    " + x for x in loop] + ["}"]
        loop = ["all(c, d)"]
    elif how == 3:
        head += ["func all(n: Int, f: threadsafe func(Int) -> Void) {", "    for i in range(n) parallel { f(i) }", "}"]
        loop = ["all(%d, func(i: Int) {" % d.turns] + ["    " + x for x in lines] + ["})"]
    main = ["val c = shared Channel[shared Acc](%d)" % ROOM, "val d = shared Channel[Int](%d)" % ROOM] + before
    if signals:
        main.append("d.send(1)")
    src = "\n".join(head + ["func main() {"] + ["    " + x for x in main + loop] + ["}"]) + "\n"
    return src, races(body, d.turns, queue, signals)


def judge(args):
    ironc, work, seed, show = args
    n = dict(followed=0, reads=0, other=0, one_path=0, missed=0, right=0, left_out=0)
    bad, missed = [], []
    for case in range(CASES):
        src, true = program(seed, case)
        path = os.path.join(work, "turn_object_%d_%d.iron" % (seed, case))
        with open(path, "w") as f:
            f.write(src)
        p = subprocess.run([ironc, "check", "--borrow-check=off", path], capture_output=True, text=True, timeout=120)
        out = p.stdout + p.stderr
        said = re.findall(r"error\[E0380\]: .*?turns? (\d+) (?:and|(reads|writes) `G(\d)\.v`).*?(\d+)(?: \(when[^)]*\))?(?: both write `G(\d)\.v`| (reads|writes) it)", out)
        if p.returncode and not re.search(r"error\[E0(380|379|208)\]", out):
            bad.append("%s: %s" % (path, out[:600]))
        elif true is None:
            n["left_out"] += 1
        elif said:
            a, one, g, b, both, two = said[0]
            a, b, g = int(a), int(b), int(g or both)
            want = (g, a, b, two == "writes") if one != "reads" and two else (g, b, a, False) if two else (g, a, b, True)
            n["reads" if two else "followed"] += 1
            if want in true:
                os.unlink(path)
                continue
            bad.append("%s: it is refused and no two turns meet there: %s" % (path, re.search(r"error\[E0380\].*", out).group(0)))
        elif p.returncode:
            n["other" if true else "one_path"] += 1
            os.unlink(path)
        else:
            n["missed" if true else "right"] += 1
            if not (true and show):
                os.unlink(path)
            else:
                missed.append("%s: a race is accepted: %s" % (path, sorted(true)))
    return n, bad, missed


def main():
    args = [a for a in sys.argv[1:] if not a.startswith("-")]
    jobs = next((int(a[2:]) for a in sys.argv[1:] if a.startswith("-j")), 2)
    ironc, work, first, count = args[0], args[1], int(args[2]), int(args[3])
    os.makedirs(work, exist_ok=True)
    total, wrong = {}, []
    with concurrent.futures.ProcessPoolExecutor(jobs) as pool:
        for n, bad, missed in pool.map(judge, [(ironc, work, s, "--missed" in sys.argv) for s in range(first, first + count)]):
            wrong += bad
            for m in missed:
                print(m)
            for k, v in n.items():
                total[k] = total.get(k, 0) + v
    for b in wrong[:20]:
        print(b)
    print("turn_object_fuzz %s: seeds %d to %d: %d refused for two writes, %d for a write and a read, %d by other rules; accepted: "
          "%d with no race, %d with one; %d without one refused by other rules; %d not modelled; %d wrong"
          % ("FAILED" if wrong else "OK", first, first + count - 1, total["followed"], total["reads"], total["other"],
             total["right"], total["missed"], total["one_path"], total["left_out"], len(wrong)))
    return 1 if wrong else 0


if __name__ == "__main__":
    sys.exit(main())
