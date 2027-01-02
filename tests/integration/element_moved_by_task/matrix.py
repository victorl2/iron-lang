#!/usr/bin/env python3
"""A task that was running already moves an element of a bounded vector that a
call of another task is using where it is (#4377).

The call was given the element, so it pins it, and then lets the other task go
on. An operation of that task that takes the element out of its slot stops the
program; one that leaves it where it is goes on, and so does one that runs when
the call is over. The cells are where the vector is (PLACES) by what the task
does to it (MOVES), and how the two are put in order (ORDERS) by MOVES. One
program holds every cell and is built once, with the borrow checker off (with
it on, a task that writes what another one uses is E0380). The cells of elements
that own memory, and of a nest of calls, run under valgrind.

    matrix.py IRONC [-j N] [--only TEXT] [--part I/N] [--optimize] [--keep DIR]
"""
import argparse, concurrent.futures, os, re, shutil, subprocess, sys, tempfile

VALGRIND = shutil.which("valgrind")
WHILE = " while a call that uses it is running"
MOVED = "iron: an element moved in its bounded vector" + WHILE
LEFT = "iron: an element left its bounded vector" + WHILE
ARRAY = "iron: array reversed or sorted while a call that uses one of its elements is running"

# The element given is the one at 1 of 1, 2, 3 (of a [Int; <=4]); the callee adds
# 10 to it after the task has run. ($v is the vector, $w another, $n a new element.)
# What is wanted: a stop, or what it returns.
MOVES = {
    "remove_before": ("$v.remove(0)", MOVED),
    "remove_it": ("$v.remove(1)", LEFT),
    "remove_after": ("$v.remove(2)", "12"),
    "pop_after": ("$v.pop()", "12"),
    "pop_twice": ("$v.pop()\n        $v.pop()", LEFT),
    "clear": ("$v.clear()", LEFT),
    "insert_before": ("$v.insert(0, $n)", MOVED),
    "insert_at": ("$v.insert(1, $n)", MOVED),
    "insert_after": ("$v.insert(2, $n)", "12"),
    "push": ("$v.push($n)", "12"),
    "reverse_middle": ("$v.reverse()", "12"),
    "reverse_even": ("$v.push($n)\n        $v.reverse()", MOVED),
    "assign": ("$v[1] = $n", "17"),
    "other_vector": ("$w.remove(0)\n        $w.reverse()\n        $w.clear()", "12"),
}
NUMBERS_ONLY = {"sort": ("$v.sort()", MOVED)}

# name: (the vector, its twin, a new element, the call); ORDER is the number of
# the way the tasks are put in order.
PLACES = {
    "global": ("g1", "g2", "7", "f_num(g1[1], ORDER)"),
    "field": ("gs.v", "gs.w", "7", "f_num(gs.v[1], ORDER)"),
    "shared": ("gh.v", "gh.w", "7", "f_num(gh.v[1], ORDER)"),
    "self": ("gs.v", "gs.w", "7", "gs.lend(ORDER)"),
    "in_list": ("gl[1].v", "gl[0].v", "7", "f_num(gl[1].v[1], ORDER)"),
    "object": ("gp", "gq", "Part(7)", "f_part(gp[1], ORDER)"),
    "receiver": ("gp", "gq", "Part(7)", "gp[1].wait(ORDER)"),
    "field_of_element": ("gp", "gq", "Part(7)", "f_num(gp[1].k, ORDER)"),
    "pointer": ("gp", "gq", "Part(7)", "f_ptr(gp[1], ORDER)"),
    "inner": ("gr", "gt", "Row(7)", "f_num(gr[1].v[0], ORDER)"),
    "optional_in_element": ("gr", "gt", "Row(7)", "gr[1].lend_opt(ORDER)"),
    "later_operand": ("g1", "g2", "7", "f_two(g1[1], later(ORDER))"),
    "nest": ("g1", "gs.v", "7", "f_nest(g1[1], 40, ORDER)"),
}

ORDERS = {
    "channel": "1",
    "atomic": "2",
    "mutex": "3",
    "rwlock": "4",
    "file": "5",            # an order only the system gives
    "handle_ends": "6",     # a weak handle finds that the last one of the other task ended
    "task": "7",            # a task started under the call
    "relay": "8",           # another task between them
    "turn": "9",            # a turn of a parallel loop under the call lets the task go on
}

HEAD = """
import os
import io
import atomic
object Part {
    var k: Int
    var s: String
    init(k: Int) {
        self.k = k
        self.s = "{k} part"
    }
    func wait(w: Int) -> Int {
        meet(w)
        self.k += 10
        return self.k
    }
}
object Row {
    var v: [Int; <=2]
    var o: Int?
    init(k: Int) {
        self.v = [k]
        self.o = k
    }
    func lend_opt(w: Int) -> Int {
        if self.o != null { return f_num(self.o, w) }
        return 0
    }
}
object Holder {
    var v: [Int; <=4]
    var w: [Int; <=4]
    init() {
        self.v = [1, 2, 3]
        self.w = [1, 2, 3]
    }
    func lend(w: Int) -> Int { return f_num(self.v[1], w) }
}
var g1: [Int; <=4] = [1, 2, 3]
var g2: [Int; <=4] = [1, 2, 3]
var a3: [Int; 3] = [3, 2, 1]
var a4: [Int; 4] = [4, 2, 3, 1]
var gs = Holder()
var gh = shared Holder()
var gl = [Holder(), Holder()]
var gp: [Part; <=4] = [Part(1), Part(2), Part(3)]
var gq: [Part; <=4] = [Part(1), Part(2), Part(3)]
var gr: [Row; <=4] = [Row(1), Row(2), Row(3)]
var gt: [Row; <=4] = [Row(1), Row(2), Row(3)]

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
val hop = Channel[Int](4)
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
var cell = 0

func move() {
MOVES
}

-- The task, started before anything is pinned.
func partner(w: Int, theirs: weak Token) {
    if w == 1 or w == 8 or w == 9 {
        val _ = to.recv()
        move()
        if w == 8 { hop.send(1) } else { back.send(1) }
    }
    if w == 2 {
        while turn.get() != 1 { }
        move()
        turn.set(2)
    }
    if w == 3 {
        while m.lock().get() != 1 { }
        move()
        m.lock().set(2)
    }
    if w == 4 {
        while rw.read().get() != 1 { }
        move()
        rw.write().set(2)
    }
    if w == 5 {
        while not IO.file_exists(path + ".a") { }
        move()
        val _ = IO.write_file(path + ".b", "b")
    }
    if w == 6 {
        val held = tokens.recv()
        while alive(theirs) { }
        move()
        if held.k != 2 { println("wrong token") }
    }
}
-- Lets the task run.
func meet(w: Int) {
    if w == 1 or w == 8 {
        to.send(1)
        val _ = back.recv()
    }
    if w == 2 {
        turn.set(1)
        while turn.get() != 2 { }
    }
    if w == 3 {
        m.lock().set(1)
        while m.lock().get() != 2 { }
    }
    if w == 4 {
        rw.write().set(1)
        while rw.read().get() != 2 { }
    }
    if w == 5 {
        val _ = IO.write_file(path + ".a", "a")
        while not IO.file_exists(path + ".b") { }
    }
    if w == 6 {
        mine = shared Token(3)
        while alive(watched) { }
    }
    if w == 7 {
        val h = spawn("late") { move() }
        await h
    }
    if w == 9 {
        for i in range(2) parallel {
            if i == 1 { to.send(1) }
        }
        val _ = back.recv()
    }
}
func f_num(var n: Int, w: Int) -> Int {
    meet(w)
    n += 10
    return n
}
func f_part(var p: Part, w: Int) -> Int {
    meet(w)
    p.k += 10
    p.s = p.s + "x"
    return p.k
}
func f_ptr(p: *Part, w: Int) -> Int {
    meet(w)
    return p.k + 10
}
func later(w: Int) -> Int {
    meet(w)
    return 10
}
func f_two(var n: Int, k: Int) -> Int {
    n += k
    return n
}
func f_nest(var n: Int, depth: Int, w: Int) -> Int {
    if depth == 0 { return f_num(g1[1], w) }
    val r = f_nest(g2[1], depth - 1, w)
    n += 0
    return r
}
-- A call that is done with its element, and still runs, while the task that
-- owns the memory around it frees it and makes other vectors there.
object Big {
    var v: [Int; <=12]
    var o: Int?
    init() {
        self.v = [1, 2, 3]
        self.o = 1
    }
    func lend_opt(w: Int) -> Int {
        if self.o != null { return f_done(self.o, w) }
        return 0
    }
}
val freed = Channel[Int](1)
val used = Channel[Int](1)
var maybe: Int? = null
func f_done(var n: Int, w: Int) -> Int {
    n += 10
    val r = n
    used.send(1)
    val _ = freed.recv()
    -- (looks at the pins)
    maybe = 1
    maybe = null
    return r
}
func in_heap(opt: Bool, w: Int) -> Int {
    var h = heap Big()
    val t = spawn("user") {
        if opt { return h.lend_opt(w) }
        return f_done(h.v[1], w)
    }
    val _ = used.recv()
    free h
    for i in range(20) {
        var x = heap Big()
        x.v.remove(0)
        x.v.clear()
        x.o = null
        free x
        val y = shared Big()
        y.v.remove(0)
    }
    freed.send(1)
    return await t
}
func in_arena(how: Int, w: Int) -> Int {
    var ar = Arena(4096)
    val before = ar.save()
    var h = heap(in: ar) Big()
    val t = spawn("user") { return f_done(h.v[1], w) }
    val _ = used.recv()
    for i in range(20) {
        if how == 1 { ar.reset() } else { if i == 0 { ar.restore(before) } }
        var x = heap(in: ar) Big()
        x.v.remove(0)
        x.v.clear()
    }
    freed.send(1)
    return await t
}
-- A call that is over pins nothing.
func bump(var n: Int) -> Int {
    if n < 0 { g1.clear() }
    n += 10
    return n
}
func over(w: Int) -> Int {
    val r = bump(g1[1])
    meet(w)
    return r
}
"""

# name: (the call, the change, what is wanted): arrays of fixed size, calls
# that are over, and memory that is freed.
ALONE = {
    "array_reverse": ("f_num(a4[1], ORDER)", "a4.reverse()", ARRAY),
    "array_reverse_middle": ("f_num(a3[1], ORDER)", "a3.reverse()", "12"),
    "array_sort": ("f_num(a3[1], ORDER)", "a3.sort()", ARRAY),
    "array_other": ("f_num(a3[1], ORDER)", "a4.reverse()\n        a4.sort()", "12"),
    "heap_freed": ("in_heap(false, ORDER)", "", "12"),
    "heap_freed_optional": ("in_heap(true, ORDER)", "", "11"),
    "arena_reset": ("in_arena(1, ORDER)", "", "12"),
    "arena_restored": ("in_arena(2, ORDER)", "", "12"),
    "over_remove": ("over(ORDER)", "g1.remove(0)", "12"),
    "over_clear": ("over(ORDER)", "g1.clear()", "12"),
    "over_reverse": ("over(ORDER)", "g1.push(7)\n        g1.reverse()", "12"),
}

# Where the elements are numbers a wrong program reads no freed memory.
MEMORY = {"object", "receiver", "field_of_element", "pointer", "inner", "optional_in_element", "nest",
          "heap_freed", "heap_freed_optional", "arena_reset", "arena_restored"}

# Cells an open issue holds: name -> issue.
KNOWN = {}


def cells():
    made = []
    for p, (v, other, new, call) in PLACES.items():
        moves = dict(MOVES, **(NUMBERS_ONLY if new == "7" else {}))
        for m, (change, want) in moves.items():
            change = change.replace("$v", v).replace("$w", other).replace("$n", new)
            for o, w in ORDERS.items():
                if p != "global" and o != "channel" and (p, o) != ("object", "task"):
                    continue
                made.append(("%s/%s/%s" % (p, m, o), call, change, want, w))
    for name, (call, change, want) in ALONE.items():
        for o, w in ORDERS.items():
            if change or o == "channel":
                made.append(("%s/%s" % (name, o), call, change, want, w))
    return made


def program(made):
    """The source, and the number of each call and change."""
    numbers, moves, arms = {}, [], []
    for _, call, change, _, _ in made:
        if (call, change) in numbers:
            continue
        n = numbers[(call, change)] = len(numbers)
        if change:
            moves.append("    if cell == %d {\n        %s\n    }" % (n, change))
        arms.append("    if cell == %d { r = %s }" % (n, call.replace("ORDER", "w")))
    return HEAD.replace("MOVES", "\n".join(moves)) + """
func number(name: String) -> Int {
    return OS.env_or(name, "0").to_int().value_or(0)
}
func main() {
    cell = number("CELL")
    val alone = number("ALONE") == 1
    val w = number("ORDER")
    path = OS.env_or("AT", "")
    give_token()
    val theirs = mine.weak()
    val h = spawn("partner") { if not alone { partner(w, theirs) } }
    val a = spawn("relay") { if w == 8 { val _ = hop.recv()
        back.send(1) } }
    var r = 0
%s
    println("{r}")
    await h
    await a
    println("end")
}
""" % "\n".join(arms), numbers


def check(job):
    exe, where, i, number, (name, _, change, want, w) = job
    cmd = [VALGRIND, "-q", "--fair-sched=try", "--error-exitcode=9", "--leak-check=full"] if VALGRIND and name.split("/")[0] in MEMORY else []
    at = os.path.join(where, "at%d" % i)
    r = subprocess.run(cmd + [exe], capture_output=True, text=True, timeout=300, cwd=where,
                       env=dict(os.environ, CELL=str(number), ALONE="0" if change else "1", ORDER=w, AT=at))
    stop = re.search(r"(?m)^iron: .*$", r.stderr)
    bad = re.search(r"Invalid (read|write|free)|uninitialised" + ("" if stop else "|definitely lost"), r.stderr)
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
    where = os.path.abspath(a.keep) if a.keep else tempfile.mkdtemp()
    os.makedirs(where, exist_ok=True)
    made = cells()
    try:
        path, exe = os.path.join(where, "cells.iron"), os.path.join(where, "cells")
        text, numbers = program(made)
        with open(path, "w") as f:
            f.write(text)
        b = subprocess.run([os.path.abspath(a.ironc), "build"] + ([] if a.optimize else ["--dev"]) +
                           ["--borrow-check=off", path, "-o", exe], capture_output=True, text=True, timeout=300)
        if b.returncode:
            print("FAIL the program does not build:\n" + (b.stdout + b.stderr)[:20000])
            return 1
        jobs = [(exe, where, i, numbers[c[1:3]], c) for i, c in enumerate(made) if a.only in c[0]]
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
    stops = sum(j[4][3].startswith("iron:") for j in jobs)
    print("%d cells, %d stop, %d go on, %d failed" % (len(jobs), stops, len(jobs) - stops, len(fails)))
    if not jobs or fails:
        return 1
    print("element_moved_by_task OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
