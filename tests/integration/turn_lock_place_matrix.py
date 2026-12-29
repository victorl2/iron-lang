#!/usr/bin/env python3
"""The matrix of #3811: a function the turns of a parallel `for` run writes a
global, and the body also holds a lock or code that is not in view.

The rule is one of every build (E0380), and a lock takes a write away from
it only where a turn may hold the lock. So each cell is

    a way to the write   (WAYS: a call by name, a method, an interface
                          method, a function behind a `val`, ...)
    what is beside it    (RACES: nothing holds a lock at the write;
                          ORDERED: a lock orders the turns there)
    where it stands      (in the body of the loop, or in a function the
                          turn calls)

A RACES cell is E0380 with the checker off, on and strict. An ORDERED cell
is a correct program: a build without the checker accepts it, and with one
way to the write each is run and prints the count it should.

KNOWN: races that a build without the checker still accepts, with the
reason. A cell of it that is refused fails the test: take it off the list.

Usage: turn_lock_place_matrix.py IRONC [--jobs N] [--emit DIR] [--no-run]
"""
import argparse
import concurrent.futures
import os
import re
import subprocess
import sys
import tempfile

TURNS, ROUNDS = 8, 2000

HEAD = """import atomic
import channel

var hits = 0
object Cell {
    var n: Int
    init(n: Int) { self.n = n }
}
val CELL = shared Cell(0)
val GATE = Mutex(0)
val OTHER = Mutex(0)
val ONE = Mutex(1)
var NEXT: shared Mutex[Int]? = null
var STRONG: shared Cell? = shared Cell(0)
func weak_of() -> weak Cell {
    val c = shared Cell(1)
    STRONG = c
    return c.weak()
}
val WEAK = weak_of()
val SECOND = GATE
var LATEST = shared Mutex(0)
var taken = 0
val ROOM = RWLock(0)
val FLAG = AtomicBool.new(false)
val COUNT = AtomicInt.new(0)

interface Quiet { readonly func ask() -> Int }
object Calm impl Quiet {
    val k: Int
    readonly func ask() -> Int { return self.k }
}
interface Loud { readonly func shout() }
object Horn impl Loud {
    val k: Int
    readonly func shout() { hits += 1 }
}
object Maker {
    val k: Int
    init(k: Int) {
        self.k = k
        hits += 1
    }
    readonly func hit() { hits += 1 }
}
object Tail {
    val k: Int
    drop { hits += 1 }
}

object Bank {
    val m: Mutex[Int]
    init() { self.m = Mutex(0) }
    readonly func add() {
        val g = self.m.lock()
        hits += 1
    }
    readonly func touch() {
        val g = self.m.lock()
        g.set(1)
    }
}
val BANK = shared Bank()
val TODO = Mutex([1, 2, 3])
func the_bank() -> shared Bank { return BANK }
func drain() -> [Int] {
    val g = TODO.lock()
    val all = g.get()
    g.set([])
    return all
}
func wait_a() {
    if not try_gate() { wait_b() }
}
func wait_b() { wait_a() }
enum Slot {
    Has(shared Bank),
    Free
}
object Hold {
    var bank: shared Bank
    init(b: shared Bank) { self.bank = b }
    func put(b: shared Bank) { self.bank = b }
    readonly func run() { self.bank.add() }
}
interface Again { readonly func again() }
object Retry impl Again {
    val k: Int
    readonly func again() { wait_c(self) }
}
func wait_c(r: Again) {
    if not try_gate() { r.again() }
}
func add_in(b: shared Bank) {
    val c = b
    c.add()
}

func three() -> Int { return 3 }
func one(n: Int) -> Int { return n }
func claim_null() -> Bool {
    val g = GATE.lock()
    if NEXT == null {
        NEXT = shared Mutex(0)
        return true
    }
    return false
}
func claim_alive() -> Bool {
    val g = GATE.lock()
    if WEAK.shared() == null { return false }
    STRONG = null
    return true
}
func run_it(f: func() -> Void) { f() }
func claim_second() -> Bool {
    if GATE.lock().get() == 0 {
        val g = SECOND.lock()
        if g.get() == 0 {
            g.set(1)
            return true
        }
    }
    return false
}
func first() -> Bool {
    val g = GATE.lock()
    if g.get() == 0 {
        g.set(1)
        return true
    }
    return false
}
func first_by_global() -> Bool {
    val g = GATE.lock()
    if taken == 0 {
        taken = 1
        return true
    }
    return false
}
func bump() { hits += 1 }
func deep() { bump() }
func two(a: Int, b: Int) {}
func bump_one() -> Int {
    hits += 1
    return 1
}
func log_it() {
    val g = OTHER.lock()
    g.set(g.get() + 1)
}
func log_in(m: Mutex[Int]) {
    val g = m.lock()
    g.set(g.get() + 1)
}
func seize() {
    while not FLAG.compare_and_set(false, true) {}
}
func release() { FLAG.set(false) }
func seize_flag(f: AtomicBool) {
    while not f.compare_and_set(false, true) {}
}
func wait_gate() {
    while true {
        val g = GATE.lock()
        if g.get() == 0 {
            g.set(1)
            return
        }
    }
}
func try_gate() -> Bool {
    val g = GATE.lock()
    if g.get() == 0 {
        g.set(1)
        return true
    }
    return false
}
func open_gate() {
    val g = GATE.lock()
    g.set(0)
}
func with_lock(f: func() -> Void) {
    val g = GATE.lock()
    f()
}
"""

# name -> (declarations before the loop, statement)
WAYS = {
    "call": ("", "bump()"),
    "through": ("", "deep()"),
    "method": ("val made = Maker(1)", "made.hit()"),
    "init": ("", "val fresh = Maker(1)"),
    "interface": ("val horn: Loud = Horn(1)", "horn.shout()"),
    "bound": ("val again = bump", "again()"),
}

# What stands beside the write `W`. `S` is declared before the loop.
RACES = {
    "alone": ("", "W"),
    "function value": ("val fs = [three]", "val q = fs[0]\nval a = q()\nW"),
    "function value after": ("val fs = [three]", "W\nval q = fs[0]\nval a = q()"),
    "function value decides": ("val fs = [three]", "if fs[0]() == 3 { W }"),
    "interface method": ("val calm: Quiet = Calm(1)", "val a = calm.ask()\nW"),
    "lock after": ("", "W\nval g = GATE.lock()\ng.set(1)"),
    "lock let go": ("", "if true {\n    val g = GATE.lock()\n    g.set(1)\n}\nW"),
    "lock of one statement": ("", "GATE.lock().set(1)\nW"),
    "lock in a function": ("", "log_it()\nW"),
    "lock of the caller": ("val own = Mutex(0)", "log_in(own)\nW"),
    "lock named only": ("val own = Mutex(0)", "W\nval g = own.lock()"),
    "own lock": ("", "val own = Mutex(0)\nval g = own.lock()\nW"),
    "read guard": ("", "val g = ROOM.read()\nW"),
    "channel after": ("val ch: Channel[Int] = Channel[Int](100000)", "W\nch.send(1)"),
    "atomic after": ("", "W\nval c = COUNT.add(1)"),
    "own lock beside another": ("", "log_it()\nval own = Mutex(0)\nval g = own.lock()\nW"),
    "inner loop left early": ("", "log_it()\nfor k in range(3) {\n    if k == i { break }\n}\nW"),
    "own atomic": ("", "val c = AtomicInt.new(0)\nval d = c.add(1)\nW"),
    "view": ("val xs = [1, 2, 3]\nval v = xs.view()", "val a = v[0]\nW"),
    # A lock is held at the write, and not one that keeps the other turns out (#3829).
    "two locks": ("", "if i % 2 == 0 {\n    val g = GATE.lock()\n    W\n} else {\n    val g = OTHER.lock()\n    W\n}"),
    "one lock, then another": ("", "if true {\n    val g = GATE.lock()\n    W\n}\nval g = OTHER.lock()\nW"),
    "two locks of the caller": ("val own = Mutex(0)\nval own2 = Mutex(0)",
                                "if i % 2 == 0 {\n    val g = own.lock()\n    W\n} else {\n    val g = own2.lock()\n    W\n}"),
    "a lock and a write guard": ("", "if i % 2 == 0 {\n    val g = GATE.lock()\n    W\n} else {\n    val g = ROOM.write()\n    W\n}"),
    "two locks under one that is let go": ("", "log_it()\nif i % 2 == 0 {\n    val g = GATE.lock()\n    W\n} else {\n    val g = ROOM.write()\n    W\n}"),
    "two locks, a read guard of one": ("", "if i % 2 == 0 {\n    val g = ROOM.read()\n    W\n} else {\n    val g = GATE.lock()\n    W\n}"),
    "lock in a header": ("", "for k in range(ONE.lock().get()) { W }"),
    "lock in a condition": ("", "if ONE.lock().get() == 1 { W }"),
    "asked under a guard that ends": ("", "var n = 0\nif true {\n    val g = ONE.lock()\n    n = g.get()\n}\nif n == 1 { W }"),
    "rounds given, after a lock": ("", "if true { val g = GATE.lock() }\nfor k in range(one(1)) { W }"),
}
# The same under a method of an interface value, which is not followed: such a
# build then knows no lock of the turn by its name.
INTERFACE_LEFT = ("two locks", "one lock, then another", "two locks of the caller", "a lock and a write guard", "two locks under one that is let go",
                  "two locks, a read guard of one", "lock in a header", "lock in a condition",
                  "asked under a guard that ends", "rounds given, after a lock")

ORDERED = {
    "lock held": ("", "val g = GATE.lock()\nW"),
    "lock held around an if": ("", "val g = GATE.lock()\nif g.get() == 0 { W }"),
    "lock of the caller held": ("val own = Mutex(0)", "val g = own.lock()\nW"),
    "write guard": ("", "val g = ROOM.write()\nW"),
    "lock and function value": ("val fs = [three]", "val g = GATE.lock()\nval a = fs[0]()\nW"),
    "atomic": ("", "seize()\nW\nrelease()"),
    "atomic of the caller": ("val f = AtomicBool.new(false)", "seize_flag(f)\nW\nf.set(false)"),
    "atomic in the body": ("", "while not FLAG.compare_and_set(false, true) {}\nW\nFLAG.set(false)"),
    "flag in a lock": ("", "wait_gate()\nW\nopen_gate()"),
    "flag in a lock, asked": ("", "while not try_gate() {}\nW\nopen_gate()"),
    "flag in a lock, in the body": ("", """while true {
    val g = GATE.lock()
    if g.get() == 0 {
        g.set(1)
        break
    }
}
W
open_gate()"""),
    "flag in a lock, by recursion": ("", "wait_a()\nW\nopen_gate()"),
    "lock by a second name": ("val bank = shared Bank()", "val b = bank\nval g = b.m.lock()\nW"),
    "channel": ("val ch: Channel[Int] = Channel[Int](1)", "ch.send(1)\nW\nval t = ch.recv()"),
    "two locks and one around": ("", "val h = ROOM.write()\nif i % 2 == 0 {\n    val g = GATE.lock()\n    W\n} else {\n    val g = OTHER.lock()\n    W\n}"),
    "one lock in two branches": ("", "if i % 2 == 0 {\n    val g = GATE.lock()\n    W\n} else {\n    val a = OTHER.lock()\n    val g = GATE.lock()\n    W\n}"),
    "lock of a handle with two names": ("val bank = shared Bank()", "val b = bank\nif i % 2 == 0 {\n    val g = b.m.lock()\n    W\n} else {\n    val g = bank.m.lock()\n    W\n}"),
    "lock in a header and in the body": ("", "for k in range(ONE.lock().get()) {\n    val g = ONE.lock()\n    W\n}"),
}

# Whole bodies that do not fit the table: (before the loop, body, count or None).
RACING_BODIES = {
    "write as an operand": ("", "val a = bump_one() + 1\nval g = GATE.lock()"),
    "drop block": ("", "val t = Tail(1)"),
    "drop block and function value": ("val fs = [three]", "val t = Tail(1)\nval a = fs[0]()"),
    "shared object": ("", "poke()\nval g = GATE.lock()"),
    "lambda": ("val fs = [three]\nval f = func() { bump() }", "val a = fs[0]()\nf()"),
    "own lock in a match": ("", "val e = Slot.Has(shared Bank())\nmatch e {\n    Slot.Has(b) -> { b.add() }\n    Slot.Free -> {}\n}"),
    "own lock given to a lambda": ("", "val f = func(b: shared Bank) { b.add() }\nf(shared Bank())"),
    "in a task after a lock": ("", "log_it()\nval h = spawn(\"t\") { bump() }\nawait h"),
    "write, then its own lock": ("", "late()"),
    "every turn, then a channel": ("val ch: Channel[Int] = Channel[Int](100000)", "send_late(ch)"),
    "function with a function value": ("val fs = [three]", "asks(fs)"),
    # #3829
    "function that takes one of two locks": ("", "if i % 2 == 0 { under_gate() } else { under_other() }"),
    "lock that is given": ("val own = Mutex(0)", "if i % 2 == 0 { under_given(own) } else { under_given(GATE) }"),
    "own lock and one of all": ("", "if i % 2 == 0 {\n    val own = Mutex(0)\n    under_given(own)\n} else { under_gate() }"),
    "own lock in a lambda": ("val f = func() {\n    val m = Mutex(0)\n    val g = m.lock()\n    bump()\n}", "f()"),
    "two locks in a lambda": ("val f = func(i: Int) {\n    if i % 2 == 0 { under_gate() } else { under_other() }\n}", "f(i)"),
    "rounds that are a parameter, after a lock": ("", "if true { val g = GATE.lock() }\nsome(1)"),
    "locks of a list": ("val locks = [Mutex(0), Mutex(0)]", "val g = locks[i % 2].lock()\nbump()"),
    "object of a global": ("", "if i % 2 == 0 {\n    val g = GATE.lock()\n    poke()\n} else {\n    val g = OTHER.lock()\n    poke()\n}"),
}
ORDERED_BODIES = {
    "given to a lock": ("", "with_lock(bump)"),
    "lambda given to a lock": ("", "with_lock(func() { bump() })"),
    "deferred": ("", "val g = GATE.lock()\ndefer bump()"),
    "in the statement of a lock": ("", "two(GATE.lock().get(), bump_one())"),
    "guard given": ("", "val g = GATE.lock()\nunder(g)"),
    "takes its own": ("", "careful()"),
    "takes that of a second name": ("val bank = shared Bank()", "val b = bank\nb.add()"),
    "takes that of a global's second name": ("", "val b = BANK\nb.add()"),
    "takes that of a match": ("val e = Slot.Has(BANK)", "match e {\n    Slot.Has(b) -> { b.add() }\n    Slot.Free -> {}\n}"),
    "takes that put under a second name": ("val bank = shared Bank()", "val h = shared Hold(shared Bank())\nval k = h\nk.put(bank)\nh.run()"),
    "waits by recursion through an interface": ("", "val r: Again = Retry(1)\nwait_c(r)\nbump()\nopen_gate()"),
    "takes that of a result": ("", "the_bank().add()"),
    "takes that of a result's name": ("", "val b = the_bank()\nb.add()"),
    "takes that of an element": ("val banks = [shared Bank()]", "val b = banks[0]\nb.add()"),
    "takes that of a loop's element": ("val banks = [shared Bank()]", "for b in banks { b.add() }"),
    "takes that of what it was given": ("val bank = shared Bank()", "add_in(bank)"),
    "lambda before the lock": ("", "val f = func() { bump() }\nval g = GATE.lock()\nf()"),
    # #3829
    "function that takes the lock it is given": ("val own = Mutex(0)", "if i % 2 == 0 { under_given(own) } else {\n    val g = own.lock()\n    bump()\n}"),
    "one lock of a list": ("val locks = [Mutex(0), Mutex(0)]", "val g = locks[i % 1].lock()\nbump()"),
    "lambda that takes a lock of all": ("val f = func() {\n    val g = GATE.lock()\n    bump()\n}", "f()"),
}
BODY_FUNCS = """
func poke() { CELL.n += 1 }
func late() {
    hits += 1
    val g = GATE.lock()
}
func send_late(ch: Channel[Int]) {
    hits += 1
    ch.send(1)
}
func asks(fs: [func() -> Int]) {
    val a = fs[0]()
    hits += 1
}
func under(g: MutexGuard[Int]) { bump() }
func under_gate() {
    val g = GATE.lock()
    bump()
}
func under_other() {
    val g = OTHER.lock()
    bump()
}
func under_given(m: Mutex[Int]) {
    val g = m.lock()
    bump()
}
func some(n: Int) { for k in range(n) { bump() } }
func careful() {
    val g = GATE.lock()
    hits += 1
}
"""

# One turn writes and lets the others go on: correct, and the write is in no lock.
HANDED_ON = ("val ch: Channel[Int] = Channel[Int](100)", """if i == 0 {
    bump()
    for k in range(%d) { ch.send(1) }
} else {
    val t = ch.recv()
}""" % TURNS)

KNOWN = {"%s / interface / %s" % (x, y) for x in INTERFACE_LEFT for y in ("body", "function")}


def indent(text, n):
    return "\n".join(" " * n + line if line else line for line in text.split("\n"))


def program(before, body, inside, rounds, params=""):
    """`inside`: the body of the turn is a function of its own, which makes
    what the turn otherwise takes from outside the loop itself or is given it."""
    src = HEAD + BODY_FUNCS
    loop = body if rounds == 1 else "for r in range(%d) {\n%s\n}" % (rounds, indent(body, 4))
    if inside:
        src += "func turn(i: Int%s) {\n%s\n}\n" % (params, indent(loop, 4))
        names = re.findall(r"(\w+):", params)
        loop = "turn(i%s)" % "".join(", " + n for n in names)
    src += "func main() {\n"
    if before:
        src += indent(before, 4) + "\n"
    src += "    for i in range(%d) parallel {\n%s\n    }\n" % (TURNS, indent(loop, 8))
    src += '    println("{hits}")\n}\n'
    return src


# The type of each name declared before a loop, for the function form.
TYPES = {"fs": "[func() -> Int]", "calm": "Quiet", "own": "Mutex[Int]", "own2": "Mutex[Int]", "ch": "Channel[Int]",
         "v": "View[Int]", "f": "AtomicBool", "made": "Maker", "horn": "Loud", "again": "func() -> Void"}


TYPES.update({"bank": "shared Bank", "banks": "[shared Bank]"})


def params_of(before):
    names = [n for n in re.findall(r"^val (\w+)", before, re.M) if n != "xs"]
    return "".join(", %s: %s" % (n, TYPES[n]) for n in names)


def cells():
    out = []
    for kind, table in (("race", RACES), ("ordered", ORDERED)):
        for beside, (outer, body) in table.items():
            for way, (setup, write) in WAYS.items():
                before = "\n".join(x for x in (outer, setup) if x)
                for inside in (False, True):
                    if inside and way == "bound":
                        continue            # a function value given to it: #3798
                    name = "%s / %s / %s" % (beside, way, "function" if inside else "body")
                    text = body.replace("W", write)
                    run = kind == "ordered" and way == "call"
                    out.append((name, kind, program(before, text, inside, ROUNDS,
                                                    params_of(before)), TURNS * ROUNDS if run else None))
    for kind, table in (("race", RACING_BODIES), ("ordered", ORDERED_BODIES)):
        for name, (before, body) in table.items():
            out.append((name, kind, program(before, body, False, ROUNDS),
                        TURNS * ROUNDS if kind == "ordered" else None))
    out.append(("rounds drawn under a lock", "ordered",
                program("", "for x in drain() { bump() }", False, 1), 3))
    # One turn writes, chosen under a lock; the write itself is in another.
    for f in ("first", "first_by_global"):
        out.append(("written by the turn that is %s" % f, "ordered",
                    program("", "if %s() {\n    val g = OTHER.lock()\n    bump()\n}" % f, False, 1), 1))
    # A lock with two names, and one that a turn made and handed to the others.
    out.append(("one global lock with two names", "ordered",
                program("", "if i % 2 == 0 {\n    val g = SECOND.lock()\n    bump()\n} else {\n    val g = GATE.lock()\n    bump()\n}",
                        False, ROUNDS), TURNS * ROUNDS))
    out.append(("claimed by the second name", "ordered",
                program("", "if claim_second() { bump() }", False, 1), 1))
    out.append(("own lock that others were given", "ordered",
                program("", """val own = shared Mutex(1)
if true {
    val g = GATE.lock()
    LATEST.lock().set(0)
    LATEST = own
}
val h = own.lock()
if h.get() == 1 { bump() }""", True, 1), None))
    # Whether there is a handle changes under the lock that asks it.
    for f in ("claim_null", "claim_alive"):
        out.append(("written by the turn that is %s" % f, "ordered",
                    program("", "if %s() { bump() }" % f, False, 1), 1))
    out.append(("two locks after a closure was given", "race",
                program("", "run_it(func() { val x = 1 })\nif i % 2 == 0 { under_gate() } else { under_other() }", False, ROUNDS), None))
    out.append(("two locks after a method that locks", "race",
                program("", "BANK.touch()\nBANK.touch()\nif i % 2 == 0 { under_gate() } else { under_other() }", False, ROUNDS), None))
    out.append(("handed on by a channel", "ordered", program(*HANDED_ON, False, 1), 1))
    return out


def check(ironc, path, mode):
    r = subprocess.run([ironc, "check", "--borrow-check=" + mode, path], capture_output=True,
                       text=True, timeout=120)
    return r.returncode, r.stdout + r.stderr


def judge(args):
    ironc, tmp, i, (name, kind, src, count), run = args
    path = os.path.join(tmp, "c%d.iron" % i)
    with open(path, "w") as f:
        f.write(src)
    bad = []
    for mode in ("off", "on", "strict") if kind == "race" else ("off",):
        code, text = check(ironc, path, mode)
        codes = set(re.findall(r"error\[(E\d+)\]", text))
        if kind == "race":
            accepted = "E0380" not in codes
            if mode == "off" and name in KNOWN:
                if not accepted:
                    bad.append("%s: listed in KNOWN and refused: take it off" % name)
            elif accepted:
                bad.append("%s: accepted (%s) %s" % (name, mode, text[:300]))
            elif codes - {"E0380", "E0379"}:
                bad.append("%s: %s besides E0380 (%s)" % (name, codes, mode))
        elif code != 0:
            bad.append("%s: refused (%s): %s" % (name, mode, text[:600]))
    if not bad and count is not None and run:
        exe = os.path.join(tmp, "c%d.out" % i)
        b = subprocess.run([ironc, "build", "--borrow-check=off", path, "-o", exe],
                           capture_output=True, text=True, timeout=300)
        if b.returncode:
            return ["%s: does not build: %s" % (name, (b.stdout + b.stderr)[:600])], 0
        r = subprocess.run([exe], capture_output=True, text=True, timeout=120)
        if r.returncode or r.stdout.strip() != str(count):
            bad.append("%s: printed %r, not %d (exit %d)" % (name, r.stdout[:80], count, r.returncode))
        return bad, 1
    return bad, 0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ironc")
    ap.add_argument("--jobs", type=int, default=2)
    ap.add_argument("--emit")
    ap.add_argument("--no-run", action="store_true")
    a = ap.parse_args()
    table = cells()
    if a.emit:
        os.makedirs(a.emit, exist_ok=True)
        for name, kind, src, _ in table:
            with open(os.path.join(a.emit, re.sub(r"\W+", "_", kind + " " + name) + ".iron"), "w") as f:
                f.write(src)
        return 0
    with tempfile.TemporaryDirectory() as tmp:
        with concurrent.futures.ThreadPoolExecutor(a.jobs) as pool:
            got = list(pool.map(judge, [(a.ironc, tmp, i, c, not a.no_run) for i, c in enumerate(table)]))
    bad = [b for x, _ in got for b in x]
    for b in bad:
        print(b)
    races = sum(1 for c in table if c[1] == "race")
    print("turn_lock_place_matrix %s: %d races refused, %d ordered programs accepted, %d of them run, %d wrong"
          % ("FAILED" if bad else "OK", races, len(table) - races, sum(n for _, n in got), len(bad)))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
