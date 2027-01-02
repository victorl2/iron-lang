#!/usr/bin/env python3
"""A task that was running already frees the `Box` that holds a place a call of
another task is using (#4373).

A call that is given the value of an optional, or an element of a bounded
vector, where it lies pins the place, and a write that may leave an optional
null looks at every pinned place of its thread. Where the `Box` around the
place is gone, nothing may be read there.

The cells are what is pinned (PLACES) by how the two tasks are put in order
(ORDERS) by what frees the `Box` (FREES), and single programs (ALONE). In each
the function is done with the place before the `Box` goes, so the program is
right and has to run to its end; the cells that want a STOP are those where a
pinned place that is still there is left null. One program holds every cell and
is built once, with the borrow checker off (with it on, a place behind
unwrap() is E0374). Each cell runs under valgrind.

    matrix.py IRONC [-j N] [--only TEXT] [--part I/N] [--optimize] [--keep DIR]
"""
import argparse, concurrent.futures, os, re, shutil, subprocess, sys, tempfile

VALGRIND = shutil.which("valgrind")
STOP = "iron: a value was set to null while a call that changes it is running"
MOVED = "iron: an element moved in its bounded vector while a call that uses it is running"

# What a method of Node pins, and what the call gives (the node is Node(3)).
# ORDER is the name of the way to let the other task run.
PLACES = {
    "number": ("if self.o != null { return f_num(self.o, ORDER) }", "4"),
    "text": ("if self.t != null { return f_text(self.t, ORDER) }", "3"),
    "object": ("if self.q != null { return f_obj(self.q, ORDER) }", "4"),
    "receiver": ("if self.q != null { return self.q.wait(ORDER) }", "4"),
    "element": ("return f_obj(self.b[1], ORDER)", "5"),
    "element_receiver": ("return self.b[1].wait(ORDER)", "5"),
    "element_number": ("return f_num(self.n[2], ORDER)", "6"),
    "optional_in_element": ("return self.r[0].lend(ORDER)", "4"),
    "element_in_optional": ("if self.h != null { return f_num(self.h.n[1], ORDER) }", "5"),
    "array_element": ("return self.a[1].lend(ORDER)", "4"),
    "two": ("if self.o != null and self.q != null { return f_two(self.o, self.q, ORDER) }", "8"),
    "inner_box": ("return self.next.unwrap().inner(ORDER)", "4"),
    "nest": ("if self.o != null { return f_nest(self.o, 40, ORDER) }", "44"),
}

# How the other task learns that it may free the box, and this one that it has.
ORDERS = {
    "channel": "1",
    "atomic": "2",
    "mutex": "3",
    "rwlock": "4",
    "file": "5",            # an order only the system gives (the thread sanitizer sees none)
    "handle_ends": "6",     # a weak handle finds that the last one of the other task ended
    "task": "7",            # a task started now: the pins were told to it
    "no_answer": "8",       # the box goes at any moment from here on
}

FREES = {"replace": "1", "free": "2", "callee": "3"}

HEAD = """
import os
import io
import time
import atomic
object Plain {
    var k: Int
    init(k: Int) { self.k = k }
    func wait(w: Int) -> Int {
        self.k += 1
        val r = self.k
        meet(w)
        return r
    }
}
object Row {
    var s: String
    var o: Int?
    init(k: Int) {
        self.s = "{k} row"
        self.o = k
    }
    func lend(w: Int) -> Int {
        if self.o != null { return f_num(self.o, w) }
        return 0
    }
}
object Holder {
    var n: [Int; <=4]
    init(k: Int) { self.n = [k, k + 1] }
}
object Node {
    var s: String
    var o: Int?
    var t: String?
    var q: Plain?
    var b: [Plain; <=4]
    var n: [Int; <=4]
    var r: [Row; <=2]
    var a: [Row; 2]
    var h: Holder?
    var next: Box[Node]
    init(k: Int) {
        self.s = "{k} node"
        self.o = k
        self.t = "{k}a"
        self.q = Plain(k)
        self.b = [Plain(k), Plain(k + 1)]
        self.n = [k, k + 1, k + 2]
        self.r = [Row(k)]
        self.a = [Row(k), Row(k)]
        self.h = Holder(k)
        self.next = Box.null()
    }
    func inner(w: Int) -> Int {
        if self.o != null { return f_num(self.o, w) }
        return 0
    }
METHODS
}
var g = Box[Node](Node(3))
var other = Node(6)
var keep = Node(7)
var how = 0

func release() {
    if how == 1 { g = Box[Node](Node(8)) }
    if how == 2 { g.free() }
    if how == 3 { release_deep(3) }
}
func release_deep(n: Int) { if n == 0 { g = Box[Node](Node(8)) } else { release_deep(n - 1) } }
object Token {
    var k: Int
    init(k: Int) { self.k = k }
}
func alive(w: weak Token) -> Bool {
    val h = w.shared()
    return h != null
}

val to = Channel[Int](4)
val back = Channel[Int](4)
val turn = AtomicInt.new(0)
val m = Mutex(0)
val rw = RWLock(0)
var path = ""
var mine: shared Token = shared Token(1)
var watched: weak Token = weak null
val tokens = Channel[shared Token](1)
func give_token() {
    val t = shared Token(2)
    watched = t.weak()
    tokens.send(t)
}

-- The task, started before anything is pinned.
func partner(w: Int, theirs: weak Token) {
    if w == 1 or w == 8 {
        to.recv()
        release()
        back.send(1)
    }
    if w == 2 {
        while turn.get() != 1 { Time.sleep(1) }
        release()
        turn.set(2)
    }
    if w == 3 {
        while m.lock().get() != 1 { Time.sleep(1) }
        release()
        m.lock().set(2)
    }
    if w == 4 {
        while rw.read().get() != 1 { Time.sleep(1) }
        release()
        rw.write().set(2)
    }
    if w == 5 {
        while not IO.file_exists(path + ".a") { Time.sleep(1) }
        release()
        val _ = IO.write_file(path + ".b", "b")
    }
    if w == 6 {
        val held = tokens.recv()
        while alive(theirs) { Time.sleep(1) }
        release()
        if held.k != 2 { println("wrong token") }
    }
}
-- Lets the task run, and looks at the pins: `other.o` is an optional that is
-- left null, and none of what is pinned.
func meet(w: Int) {
    if w == 1 {
        to.send(1)
        back.recv()
    }
    if w == 2 {
        turn.set(1)
        while turn.get() != 2 { Time.sleep(1) }
    }
    if w == 3 {
        m.lock().set(1)
        while m.lock().get() != 2 { Time.sleep(1) }
    }
    if w == 4 {
        rw.write().set(1)
        while rw.read().get() != 2 { Time.sleep(1) }
    }
    if w == 5 {
        val _ = IO.write_file(path + ".a", "a")
        while not IO.file_exists(path + ".b") { Time.sleep(1) }
    }
    if w == 6 {
        mine = shared Token(3)
        while alive(watched) { Time.sleep(1) }
    }
    if w == 7 {
        val h = spawn("late") { release() }
        await h
    }
    if w == 8 { to.send(1) }
    for i in range(20) {
        other.o = i
        other.o = null
    }
    -- What is made now may get the memory of the box.
    val again = Node(9)
    other.q = again.q
    other.q = null
}
func nothing(n: Int) -> Int { return n }

func f_num(var n: Int, w: Int) -> Int {
    n += 1
    val r = n
    meet(w)
    return r
}
func f_text(var t: String, w: Int) -> Int {
    t = t + "b"
    val r = t.len()
    meet(w)
    return r
}
func f_obj(var p: Plain, w: Int) -> Int {
    p.k += 1
    val r = p.k
    meet(w)
    return r
}
func f_two(var n: Int, var p: Plain, w: Int) -> Int {
    n += 1
    p.k += 1
    val r = n + p.k
    meet(w)
    return r
}
func f_nest(var n: Int, depth: Int, w: Int) -> Int {
    if depth == 0 { return f_num(n, w) }
    val r = f_step(depth, w)
    return r
}
func f_step(depth: Int, w: Int) -> Int {
    if g.is_null() { return 0 }
    return g.unwrap().deeper(depth - 1, w) + 1
}
"""

# Programs of their own: declarations, the body of a func() -> Int, what is
# wanted. The task of the channel is running.
ALONE = {
    # A pinned place that is still there is left null, after the box of another
    # pinned place went.
    "kept_place_null": ("func enter1(var o: Int) -> Int {\n    o += 1\n    return g.unwrap().with_kept(o)\n}\nfunc f1(var n: Int, var o: Int) -> Int {\n    n += 1\n    o += 1\n    meet(1)\n    keep.o = null\n    return 1\n}\n",
                        "return keep.lend_kept()", STOP),
    # The same where it is not.
    "kept_place_set": ("func enter2(var o: Int) -> Int {\n    o += 1\n    return g.unwrap().with_kept_set(o)\n}\nfunc f2(var n: Int, var o: Int) -> Int {\n    n += 1\n    meet(1)\n    keep.o = 11\n    o += 1\n    return o\n}\n",
                       "return keep.lend_kept_set()", "12"),
    # The pinned place itself, in a box that stays.
    "own_place_null": ("func f3(var n: Int) -> Int {\n    n += 1\n    g.unwrap().o = null\n    return 1\n}\n",
                       "return g.unwrap().own_null()", STOP),
    # By a call further out, after the call that had the place in the box is over.
    "outer_place_null": ("func f4(var o: Int) -> Int {\n    o += 1\n    val r = g.unwrap().number_1_outer()\n    keep.o = null\n    return r\n}\n",
                         "return keep.lend_outer()", STOP),
    # A vector in memory the box may have had: nothing of it is pinned.
    "new_vector": ("func f5(var p: Plain) -> Int {\n    p.k += 1\n    val r = p.k\n    meet(1)\n    g = Box[Node](Node(5))\n"
                   "    g.unwrap().b.remove(0)\n    g.unwrap().b.clear()\n    g.unwrap().n.reverse()\n    return r\n}\n",
                   "return g.unwrap().shifted()", "5"),
    "new_vector_told": ("func f6(var p: Plain) -> Int {\n    p.k += 1\n    val r = p.k\n    val t = spawn(\"x\") { return nothing(1) }\n    await t\n"
                        "    meet(1)\n    g = Box[Node](Node(5))\n    g.unwrap().b.remove(0)\n    g.unwrap().b.clear()\n    return r\n}\n",
                        "return g.unwrap().shifted_told()", "5"),
    # An element of a vector that is still there moves.
    "kept_vector_moves": ("func f7(var n: Int, var p: Plain) -> Int {\n    n += 1\n    p.k += 1\n    meet(1)\n    keep.b.remove(0)\n    return 1\n}\n",
                          "return g.unwrap().with_kept_vector(keep.b[1])", MOVED),
}
ALONE_METHODS = """
    func lend_kept() -> Int {
        if self.o != null { return enter1(self.o) }
        return 0
    }
    func lend_kept_set() -> Int {
        if self.o != null { return enter2(self.o) }
        return 0
    }
    func lend_outer() -> Int {
        if self.o != null { return f4(self.o) }
        return 0
    }
    func with_kept(var o: Int) -> Int {
        if self.o != null { return f1(self.o, o) }
        return 0
    }
    func with_kept_set(var o: Int) -> Int {
        if self.o != null { return f2(self.o, o) }
        return 0
    }
    func own_null() -> Int {
        if self.o != null { return f3(self.o) }
        return 0
    }
    func number_1_outer() -> Int {
        if self.o != null { return f_num(self.o, 1) }
        return 0
    }
    func shifted() -> Int { return f5(self.b[1]) }
    func shifted_told() -> Int { return f6(self.b[1]) }
    func with_kept_vector(var p: Plain) -> Int {
        if self.o != null { return f7(self.o, p) }
        return 0
    }
    func deeper(depth: Int, w: Int) -> Int {
        if self.o != null { return f_nest(self.o, depth, w) }
        return 0
    }"""

# Cells an open issue holds: name -> issue.
KNOWN = {}


def cells():
    made, methods = [], [ALONE_METHODS]
    for p, (body, want) in PLACES.items():
        methods.append("    func p_%s(w: Int) -> Int {\n        %s%s\n    }" %
                       (p, body.replace("ORDER", "w"), "" if body.startswith("return") else "\n        return 0"))
        for o, w in ORDERS.items():
            for f, how in FREES.items():
                made.append(("%s/%s/%s" % (p, o, f), "", "return g.unwrap().p_%s(%s)" % (p, w), want, w, how))
    for name, (decl, body, want) in ALONE.items():
        made.append((name, decl, body, want, "1", "1"))
    return made, methods


def program(made, methods):
    src, arms, seen = [HEAD.replace("METHODS", "\n".join(methods))], [], {}
    for name, decl, body, want, w, how in made:
        if body not in seen:
            seen[body] = len(seen)
            src.append("%sfunc cell%d() -> Int {\n    %s\n}" % (decl, seen[body], body))
            arms.append("    if cell == %d { r = cell%d() }" % (seen[body], seen[body]))
    return "\n".join(src) + """
func number(name: String) -> Int {
    return OS.env_or(name, "0").to_int().value_or(0)
}
func main() {
    val cell = number("CELL")
    val w = number("ORDER")
    how = number("HOW")
    path = OS.env_or("AT", "")
    g.unwrap().next = Box[Node](Node(3))
    give_token()
    val theirs = mine.weak()
    val h = spawn("partner") { partner(w, theirs) }
    var r = 0
%s
    println("{r}")
    await h
    g = Box[Node](Node(4))
    other.o = 1
    other.o = null
    println("end")
}
""" % "\n".join(arms), seen


def check(job):
    exe, where, i, number, (name, _, _, want, w, how) = job
    cmd = [VALGRIND, "-q", "--error-exitcode=9", "--leak-check=full"] if VALGRIND else []
    at = os.path.join(where, "at%d" % i)
    r = subprocess.run(cmd + [exe], capture_output=True, text=True, timeout=300,
                       env=dict(os.environ, CELL=str(number), ORDER=w, HOW=how, AT=at))
    stop = re.search(r"(?m)^iron: .*$", r.stderr)
    bad = re.search(r"Invalid (read|write|free)|uninitialised|definitely lost", r.stderr)
    lines = r.stdout.splitlines()
    got = bad.group(0) if bad else stop.group(0) if stop else lines[0] if lines else ""
    if got == want and (want.startswith("iron:") or (r.returncode == 0 and lines[-1] == "end")):
        return None
    return "%s: wanted %r, got %r, exit code %d\n%s" % (name, want, got, r.returncode, r.stderr[:1500])


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ironc")
    ap.add_argument("-j", type=int, default=4)
    ap.add_argument("--only", default="")
    ap.add_argument("--part", default="0/1", help="I/N: every Nth cell from I on")
    ap.add_argument("--optimize", action="store_true", help="build without --dev")
    ap.add_argument("--keep")
    a = ap.parse_args()
    where = a.keep or tempfile.mkdtemp()
    os.makedirs(where, exist_ok=True)
    made, methods = cells()
    try:
        path, exe = os.path.join(where, "cells.iron"), os.path.join(where, "cells")
        text, numbers = program(made, methods)
        with open(path, "w") as f:
            f.write(text)
        b = subprocess.run([os.path.abspath(a.ironc), "build"] + ([] if a.optimize else ["--dev"]) +
                           ["--borrow-check=off", path, "-o", exe], capture_output=True, text=True, timeout=300)
        if b.returncode:
            print("FAIL the program does not build:\n" + (b.stdout + b.stderr)[:20000])
            return 1
        jobs = [(exe, where, i, numbers[c[2]], c) for i, c in enumerate(made) if a.only in c[0]]
        jobs = jobs[int(a.part.split("/")[0])::int(a.part.split("/")[1])]
        with concurrent.futures.ThreadPoolExecutor(a.j) as pool:
            results = list(pool.map(check, jobs))
    finally:
        if not a.keep:
            shutil.rmtree(where, ignore_errors=True)
    names = [j[4][0] for j in jobs]
    fails = [r for n, r in zip(names, results) if r and n not in KNOWN]
    fails += ["%s: passes, take it out of KNOWN" % n for n, r in zip(names, results) if not r and n in KNOWN]
    for f in fails:
        print("FAIL " + f)
    if fails:
        print("pin_in_freed_box: %d wrong of %d" % (len(fails), len(jobs)))
        return 1
    stops = sum(j[4][3].startswith("iron:") for j in jobs)
    print("pin_in_freed_box OK: %d cells, %d stop%s" % (len(jobs), stops, "" if VALGRIND else ", without valgrind"))
    return 0


if __name__ == "__main__":
    sys.exit(main())
