#!/usr/bin/env python3
"""Random turns that start tasks under a lock, and do not wait for them there (#4284).

Each program has two turns of a parallel `for`. They start tasks, with a lock held or not,
give the handles to names and lists that end later, take locks, and wait for an atomic. Every
order of the steps of both turns and of their tasks is followed here (`races`), and that
says what is right with the borrow checker off:

  - a program in which no two turns use the page at once is accepted;
  - one in which they do is refused with E0379. Of those for which a task has to run between
    where it is started and where it is waited for (`between`), some are accepted.

Usage: turn_task_fuzz.py IRONC OUT_DIR FIRST LAST [-jN]
"""
import argparse
import concurrent.futures
import os
import random
import re
import subprocess
import sys

STATES = 60000  # of the steps; a program with more is left out
HEAD = """import atomic
object Page {
    var n: Int
    init() { self.n = 0 }
}
object W {
    val p: shared Page
    init(p: shared Page) { self.p = p }
    copy { self.p.n += 1 }
}
object Hold {
    val b: W
    init(b: W) { self.b = b }
}
func run(b: W, p: shared Page, q: shared Hold) {
    val m: Mutex[Int] = Mutex(0)
    val k: Mutex[Int] = Mutex(0)
    val f = AtomicInt.new(0)
    for i in range(2) parallel {
"""
TAIL = """    }
}
func main() {
    val p = shared Page()
    run(W(p), p, shared Hold(W(p)))
}
"""


class Turn:
    """The body of the loop, as a list of statements (a word, and what it is about)."""

    def __init__(self, seed):
        self.r = random.Random(seed)
        self.names = self.tasks = 0
        self.body = self.block(0, [], False)

    def name(self):
        self.names += 1
        return self.names

    def task(self):
        r, out = self.r, []
        for _ in range(r.choice([1, 1, 2])):
            x = r.random()
            if x < .35:
                out.append(("copy", self.name()))
            elif x < .55:
                out.append(("behind", self.name()))
            elif x < .65:
                out.append(("read", self.name()))
            elif x < .9:
                out.append(("block", [("lock", self.name(), r.choice("mk")), (r.choice(["copy", "behind", "read"]), self.name())]))
            else:
                out.append(("add", self.name()))
        return out

    def block(self, depth, holders, locked):
        r, out, holders = self.r, [], list(holders)
        if r.random() < .6 and depth < 2:
            holders.append((r.choice(["one", "list"]), self.name()))
            out.append(holders[-1])
        if not locked and r.random() < (.5 if depth else .15):
            out.append(("lock", self.name(), r.choice("mmk")))
            locked = True
        for _ in range(r.randint(1, 3)):
            x = r.random()
            if x < .45 and self.tasks < 2:
                self.tasks += 1
                name, body = self.name(), self.task()
                if r.random() < .12:
                    out.append(("leave", name, body))
                    continue
                out.append(("spawn", name, body))
                if holders and r.random() < .75:
                    out.append(("give", r.choice(holders), name))
                elif r.random() < .4:
                    out.append(("await", name))
            elif x < .55:
                out.append(("add", self.name()))
            elif x < .62:
                out.append(("wait", self.name(), r.choice([1, 2, 2]), r.randrange(3)))
            elif x < .70 and holders:
                out.append(("clear", r.choice(holders)))
            elif x < .8 and locked:
                out.append((r.choice(["copy", "read"]), self.name()))
            elif x < .9 and depth < 2:
                out.append(("if", r.choice([0, 1]), self.block(depth + 1, holders, locked)))
            elif depth < 2:
                out.append(("block", self.block(depth + 1, holders, locked)))
        return out


def text(body, by):
    out, pad = "", " " * by
    for s in body:
        what, n = s[0], s[1]
        if what in ("block", "if", "spawn", "leave"):
            head = {"block": "{", "if": "if i == %s {" % n, "spawn": 'val t%s = spawn("a") {' % n, "leave": 'spawn("a") {'}[what]
            out += pad + head + "\n" + text(s[-1], by + 4) + pad + "}\n"
        elif what == "wait" and s[3] == 0:
            out += pad + "while f.get() < %d { }\n" % s[2]
        elif what == "wait":
            out += pad + "var n%d = 0\n" % n + pad + "while f.get() < %d { n%d += 1 }\n" % (s[2], n)
            if s[3] == 2:
                out += pad + 'if n%d > 90 { println("slow") }\n' % n
        else:
            out += pad + {
                "copy": lambda: "val c%d = b" % n, "behind": lambda: "val d%d = q.b" % n, "read": lambda: "val x%d = p.n + 1" % n,
                "lock": lambda: "val g%d = %s.lock()" % (n, s[2]), "add": lambda: "val z%d = f.add(1)" % n,
                "one": lambda: "var h%d: Task[Void]? = null" % n, "list": lambda: "var h%d: [Task[Void]] = []" % n,
                "give": lambda: ("h%d.push(t%d.take())" if n[0] == "list" else "h%d = t%d.take()") % (n[1], s[2]),
                "await": lambda: "await t%d" % n, "clear": lambda: ("h%d.clear()" if n[0] == "list" else "h%d = null") % n[1],
            }[what]() + "\n"
    return out


def uses_b(body):
    return any(s[0] == "copy" or (s[0] == "block" and uses_b(s[1])) for s in body)


def steps_of(body, turn, how, threads):
    """The steps of one turn, as a new list in `threads`, with one for each task (`how` is
    "real"), or with the task in the turn: where it starts ("early"), or is waited for ("late")."""
    mine, owns, late = [], {}, {}
    threads.append(mine)

    def task(out, body):
        locks = []
        for s in body:
            if s[0] == "block":
                task(out, s[1])
            elif s[0] == "lock":
                out.append(("lock", s[2]))
                locks.append(s[2])
            else:
                out.append({"copy": ("W",), "behind": ("W",), "read": ("R",), "add": ("add",)}[s[0]])
        out.extend(("unlock", lock) for lock in reversed(locks))

    def wait_for(tasks):
        for t in tasks:
            if how == "real":
                mine.append(("join", t))
            elif t in late:
                task(mine, late.pop(t))

    def block(body):
        ends = []
        for s in body:
            what, n = s[0], s[1]
            if what in ("copy", "behind", "read", "add"):
                mine.append({"copy": ("W",), "behind": ("W",), "read": ("R",), "add": ("add",)}[what])
            elif what == "wait":
                mine.append(("wait", s[2]))
            elif what == "lock":
                mine.append(("lock", s[2]))
                ends.append(("unlock", s[2]))
            elif what in ("one", "list"):
                owns[n] = []
                ends.append(("join", n))
            elif what in ("spawn", "leave"):
                if uses_b(s[2]):
                    mine.append(("W",))   # (the copy that the task gets)
                t = n
                if how == "early":
                    task(mine, s[2])
                elif how == "late":
                    late[n] = s[2]
                else:
                    t = len(threads)
                    threads.append([])
                    task(threads[t], s[2])
                    mine.append(("start", t))
                if what == "spawn":
                    owns[n] = [t]
                    ends.append(("join", n))
            elif what == "give":
                old = owns[n[1]]
                new, owns[s[2]] = owns[s[2]], []
                owns[n[1]] = new if n[0] == "one" else old + new
                if n[0] == "one":
                    wait_for(old)
            elif what in ("await", "clear"):
                name = n if what == "await" else n[1]
                wait_for(owns[name])
                owns[name] = []
            elif what == "block" or n == turn:
                block(s[-1])
        for what, n in reversed(ends):
            if what == "unlock":
                mine.append(("unlock", n))
            else:
                wait_for(owns[n])
                owns[n] = []

    block(body)
    for body in list(late.values()):
        task(mine, body)


def races(body, how):
    """Are two turns about to use the page at once, one of them to write it? None: too many states."""
    threads, turn_of = [], []
    for turn in (0, 1):
        steps_of(body, turn, how, threads)
        turn_of += [turn] * (len(threads) - len(turn_of))
    first = (0, turn_of.index(1))
    start = (tuple(0 if t in first else -1 for t in range(len(threads))), 0, frozenset())
    seen, todo = {start}, [start]
    while todo:
        at, count, locks = todo.pop()
        if len(seen) > STATES:
            return None
        now = [(t, threads[t][k]) for t, k in enumerate(at) if 0 <= k < len(threads[t])]
        uses = [(turn_of[t], s[0]) for t, s in now if s[0] in ("W", "R")]
        if any(a[0] != b[0] and "W" in (a[1], b[1]) for a in uses for b in uses):
            return True
        for t, s in now:
            to, n, held = list(at), count, locks
            to[t] += 1
            if s[0] == "lock":
                if s[1] in locks:
                    continue
                held = locks | {s[1]}
            elif s[0] == "unlock":
                held = locks - {s[1]}
            elif s[0] == "add":
                n += 1
            elif s[0] == "start":
                to[s[1]] = 0
            elif (s[0] == "wait" and count < s[1]) or (s[0] == "join" and at[s[1]] < len(threads[s[1]])):
                continue
            state = (tuple(to), n, held)
            if state not in seen:
                seen.add(state)
                todo.append(state)
    return False


def main():
    p = argparse.ArgumentParser()
    p.add_argument("ironc")
    p.add_argument("out")
    p.add_argument("first", type=int)
    p.add_argument("last", type=int)
    p.add_argument("-j", type=int, default=2)
    a = p.parse_args()
    ironc = os.path.abspath(a.ironc)
    os.makedirs(a.out, exist_ok=True)

    def one(seed):
        turn = Turn(seed)
        race = races(turn.body, "real") if turn.tasks else None
        if race is None:
            return seed, "left out", ""
        between = race and not races(turn.body, "early") and not races(turn.body, "late")
        path = os.path.join(a.out, "%d.iron" % seed)
        with open(path, "w") as f:
            f.write(HEAD + text(turn.body, 8) + TAIL)
        q = subprocess.run([ironc, "check", "--borrow-check=off", path], capture_output=True, text=True, timeout=120)
        codes = set(re.findall(r"error\[(E\d+)\]", q.stdout + q.stderr))
        if (q.returncode != 0) != bool(codes) or not codes <= {"E0379"}:
            return seed, "bad", (q.stdout + q.stderr)[:600]
        if bool(codes) != race and not between:
            return seed, "bad", "%s\n%s" % ("a race is accepted" if race else "a correct program is refused", text(turn.body, 0))
        os.remove(path)
        return seed, "refused" if codes else "missed" if race else "accepted", ""

    with concurrent.futures.ThreadPoolExecutor(a.j) as ex:
        found = list(ex.map(one, range(a.first, a.last + 1)))
    count = {how: sum(h == how for _, h, _ in found) for how in ("bad", "left out", "refused", "missed", "accepted")}
    for seed, how, why in found:
        if how == "bad":
            print("seed %d: %s" % (seed, why))
    print("turn_task_fuzz %s: %d races refused, %d between accepted, %d correct programs accepted, %d wrong, %d left out"
          % ("FAILED" if count["bad"] else "OK", count["refused"], count["missed"], count["accepted"], count["bad"], count["left out"]))
    return 1 if count["bad"] else 0


if __name__ == "__main__":
    sys.exit(main())
