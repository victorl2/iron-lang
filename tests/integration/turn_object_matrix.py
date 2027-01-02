#!/usr/bin/env python3
"""The matrix of #4029: a turn of a parallel `for` takes the object of a global
out of a channel and writes it, and another turn reads the global.

    race   two turns can be at the object at once: E0380, or E0379 where
           another rule names it, in every mode, a build without the checker
           too.
    own    they cannot, whatever the order: a build without the checker
           accepts it, and it runs to its end.

`race` is refused only because the turns were followed with the values they
have, so each way to be right stands beside its race: the lock is one or
another, the object was taken out before, one turn waits for the other or for
nobody.

Usage: turn_object_matrix.py BUILD_DIR [-j N] [--tsan] [NAME...]
       --tsan builds every program with the rule off and runs it under
       ThreadSanitizer, which must report the races and nothing else.
"""
import argparse
import os
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

HEAD = """object Acc {
    var v: Int
    init(v: Int) { self.v = v }
}
var cur = shared Acc(1)
var spare = shared Acc(1)
val GL = shared Mutex(0)
val HL = shared Mutex(0)
func peek() -> Int {
    var s = 0
    for i in range(20000) { s += cur.v }
    return s
}
func work(a: shared Acc) -> Int {
    for i in range(20000) { a.v += 1 }
    return a.v
}
func put(ch: shared Channel[shared Acc], a: shared Acc) { ch.send(a) }
func take_one(ch: shared Channel[shared Acc]) -> shared Acc { return ch.recv() }
func go(ch: shared Channel[shared Acc]) -> Int {
    val a: shared Acc = ch.recv()
    return work(a)
}
func locked() -> Int {
    val g = GL.lock()
    return peek()
}
func lgo(ch: shared Channel[shared Acc]) -> Int {
    val g = GL.lock()
    return go(ch)
}
func hgo(ch: shared Channel[shared Acc]) -> Int {
    val g = HL.lock()
    return go(ch)
}
func give(ch: shared Channel[shared Acc]) { ch.send(cur) }
func note() { val g = GL.lock() }
"""
NEW = "val c = shared Channel[shared Acc](4)\n"
PUT = NEW + "put(c, cur)\n"
GIVEN = """func both(f: threadsafe func() -> Int, g: threadsafe func() -> Int) {
    for k in range(2) parallel {
        if k == 0 { println("{f()}") } else { println("{g()}") }
    }
}
"""
CHAN = "val CHAN = shared Channel[shared Acc](4)\n"
BOX = """object Bx {
    val m: shared Mutex[Int]
    init(m: shared Mutex[Int]) { self.m = m }
}
"""


def two(a, b, first="", n=2):
    """Turn 0 does `a`, another one `b`, each after `first`."""
    first = "".join("    " + x + "\n" for x in first.split("\n") if x)
    return 'for k in range(%d) parallel {\n%s    if k == 0 { println("{%s}") } else { println("{%s}") }\n}\n' % (n, first, a, b)


def blocks(a, b):
    a, b = ("".join("        " + x + "\n" for x in t.split("\n")) for t in (a, b))
    return "for k in range(2) parallel {\n    if k == 0 {\n%s    } else {\n%s    }\n}\n" % (a, b)


D = PUT + "val d = shared Channel[Int](2)\n"
TAKE = 'println("{go(c)}")'
READ = 'println("{peek()}")'

# name: (does it race, what is declared, the body of main)
CELLS = {
    # The programs of the issue.
    "plain": (True, "", PUT + two("go(c)", "peek()")),
    "lock_of_the_taker": (True, "", PUT + two("lgo(c)", "peek()")),
    "lock_of_the_other": (True, "", PUT + two("go(c)", "locked()")),
    "two_locks": (True, "", PUT + two("hgo(c)", "locked()")),
    "one_lock": (False, "", PUT + two("lgo(c)", "locked()")),
    "beside_another_lock": (True, "", PUT + two("go(c)", "peek()", "note()")),
    "lock_of_every_turn": (False, "", PUT + two("go(c)", "peek()", "note()\nval g = GL.lock()")),
    "lock_of_each_turn": (True, "", PUT + two("go(c)", "peek()", "val m = shared Mutex(0)\nval g = m.lock()")),
    "lock_of_a_field": (False, BOX, PUT + "val b = Bx(GL)\n" + two("go(c)", "locked()", "if k == 0 { note() }").replace("if k == 0 { println", "if k == 0 {\n        val g = b.m.lock()\n        println")),
    "lock_of_another_field": (True, BOX, PUT + "val b = Bx(HL)\n" + two("go(c)", "locked()").replace("if k == 0 { println", "if k == 0 {\n        val g = b.m.lock()\n        println")),
    "given": (True, GIVEN, PUT + "both(func() -> Int { return go(c) }, peek)\n"),
    "given_another": (False, GIVEN, NEW + "put(c, spare)\nboth(func() -> Int { return go(c) }, peek)\n"),
    "given_one_lock": (False, GIVEN, PUT + "both(func() -> Int { return lgo(c) }, locked)\n"),
    "given_a_lock_of_the_taker": (True, GIVEN, PUT + "both(func() -> Int { return lgo(c) }, peek)\n"),
    "given_by_a_caller": (True, GIVEN + "func run(ch: shared Channel[shared Acc]) { both(func() -> Int { return go(ch) }, peek) }\n", PUT + "run(c)\n"),
    "filled_by_a_callee": (True, CHAN + "func load() { CHAN.send(cur) }\n", "load()\n" + two("go(CHAN)", "peek()")),
    "filled_by_a_callee_with_another": (False, CHAN + "func load() { CHAN.send(spare) }\n", "load()\n" + two("go(CHAN)", "peek()")),
    # In one turn.
    "one_turn": (False, "", PUT + 'for i in range(2) parallel {\n    if i == 0 { println("{go(c)} {peek()}") }\n}\n'),
    "one_turn_of_four": (False, "", PUT + 'for i in range(4) parallel {\n    if i == 2 {\n        println("{go(c)}")\n        println("{peek()}")\n    } else { println("{i}") }\n}\n'),
    "every_turn_reads": (True, "", PUT + 'for i in range(2) parallel {\n    if i == 0 { println("{go(c)}") }\n    println("{peek()}")\n}\n'),
    "one_turn_by_a_list": (False, "", PUT + 'val xs = [7, 8]\nfor x in xs parallel {\n    if x == 8 { println("{go(c)} {peek()}") }\n}\n'),
    "two_turns_by_a_list": (True, "", PUT + 'val xs = [7, 8]\nfor x in xs parallel {\n    if x == 8 { println("{go(c)}") } else { println("{peek()}") }\n}\n'),
    # What is on the channel when the loop starts.
    "taken_out_before": (False, "", PUT + "val b: shared Acc = c.recv()\nput(c, spare)\n" + two("go(c)", "peek()")),
    "taken_out_before_by_a_callee": (False, "", PUT + "val b = take_one(c)\nput(c, spare)\n" + two("go(c)", "peek()")),
    "another_one_taken_out_before": (True, "", NEW + "put(c, spare)\nput(c, cur)\nval b = take_one(c)\n" + two("go(c)", "peek()")),
    "behind_another_one": (False, "", NEW + "put(c, spare)\nput(c, cur)\n" + two("go(c)", "peek()")),
    "behind_another_one_that_a_turn_takes": (True, "", NEW + "put(c, spare)\nput(c, cur)\n" + blocks('println("{work(shared Acc(1))}")\n' + TAKE, 'println("{take_one(c).v}")\n' + READ)),
    "sent_after_the_loop": (False, "", NEW + "put(c, spare)\n" + two("go(c)", "peek()") + 'put(c, cur)\nprintln("{go(c)}")\n'),
    "sent_by_the_other_turn": (True, "", NEW + blocks(TAKE, "give(c)\n" + READ)),
    "sent_by_the_other_turn_when_done": (False, "", NEW + blocks(TAKE, READ + "\ngive(c)")),
    # One turn waits for the other.
    "reads_when_told": (False, "", D + blocks(TAKE + "\nd.send(1)", "val x = d.recv()\n" + READ)),
    "told_too_early": (True, "", D + blocks("d.send(1)\n" + TAKE, "val x = d.recv()\n" + READ)),
    "told_before_the_loop": (True, "", D + "d.send(1)\n" + blocks(TAKE + "\nd.send(1)", "val x = d.recv()\n" + READ)),
    "takes_when_told": (False, "", D + blocks("val x = d.recv()\n" + TAKE, READ + "\nd.send(1)")),
    # The ways to receive, and to read.
    "next": (True, "", PUT + blocks('val a = c.next()\nif a != null { println("{work(a)}") }', READ)),
    "recv_or_stop": (True, "", PUT + blocks('val a = c.recv_or_stop()\nif a != null { println("{work(a)}") }', READ)),
    "recv_timeout": (True, "", PUT + blocks('val a = c.recv_timeout(100)\nif a != null { println("{work(a)}") }', READ)),
    "in_the_body": (True, "", PUT + blocks("val a: shared Acc = c.recv()\nfor i in range(20000) { a.v += 1 }", 'var s = 0\nfor i in range(20000) { s += cur.v }\nprintln("{s}")')),
    "both_read": (False, "", PUT + two("take_one(c).v", "peek()")),
}


def program(name):
    _, decls, body = CELLS[name]
    return HEAD + decls + "func main() {\n" + "".join("    " + x + "\n" if x else "\n" for x in body.split("\n")[:-1]) + "}\n"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("build")
    ap.add_argument("-j", type=int, default=4)
    ap.add_argument("--tsan", action="store_true")
    ap.add_argument("names", nargs="*")
    args = ap.parse_args()
    ironc = os.path.join(os.path.abspath(args.build), "ironc")

    def run(name, tmp):
        race = CELLS[name][0]
        path = os.path.join(tmp, name + ".iron")
        with open(path, "w") as f:
            f.write(program(name))
        if not args.tsan:
            for mode in ("off", "on", "strict") if race else ("off",):
                p = subprocess.run([ironc, "check", "--borrow-check=" + mode, path], capture_output=True, text=True, timeout=120)
                out = p.stdout + p.stderr
                # (E0379 is another rule's word for the same: `a` has a name in the body.)
                if race != ("error[E0380]" in out or "error[E0379]" in out) or p.returncode != race:
                    return ["%s (%s): expected %s, exit %d\n%s" % (name, mode, "E0379 or E0380" if race else "accepted", p.returncode, out[:600])]
            if race:
                return []
        env = dict(os.environ, TSAN_OPTIONS="exitcode=66")
        if args.tsan:
            env["IRON_CFLAGS"] = "-fsanitize=thread -g -O0"
        off = "--no-borrow-check" if args.tsan else "--borrow-check=off"
        p = subprocess.run([ironc, "build", off, path, "-o", path[:-5]], capture_output=True, text=True, timeout=300, env=env)
        if p.returncode:
            return ["%s: does not build: %s" % (name, (p.stdout + p.stderr)[:600])]
        said = ""
        for _ in range(8 if race else 2):
            p = subprocess.run([path[:-5]], capture_output=True, text=True, timeout=120, env=env)
            said += p.stdout + p.stderr
            if "data race" in said or (p.returncode and not race):
                break
        if race != ("data race" in said) or (p.returncode and not race):
            return ["%s (run): exit %d, %s\n%s" % (name, p.returncode, "no race reported" if race else "expected none", said[:600])]
        return []

    names = args.names or list(CELLS)
    with tempfile.TemporaryDirectory() as tmp, ThreadPoolExecutor(args.j) as pool:
        bad = [w for ws in pool.map(lambda n: run(n, tmp), names) for w in ws]
    for w in bad:
        print(w)
    print("turn_object_matrix %s: %d programs, %d of them races, %d wrong"
          % ("FAILED" if bad else "OK", len(names), sum(CELLS[n][0] for n in names), len(bad)))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
