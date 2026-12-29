#!/usr/bin/env python3
"""What an `init` that panics drops (#2470): what a field holds by how the
init stored it and how the object was made.

The fields of `self` an init has stored when the rest of it panics are
dropped, the last one first, each once, and nothing else is: not a field of
another object, not an object that is complete, not one of another thread.

  kind   object     an object with a `drop` block
         owner      an object without one that holds such an object
         map        a map whose values are such objects
         generic    a generic object that holds one
  way    the shape of the init, see WAYS

Every cell is one program that ends in an index out of bounds inside an
init (or, for `after`, outside one). It must end with that message (for
`droppanics`, with the one of a drop block that panics), by abort, within the
time limit, and print exactly the lines of its `drop` blocks. Before the fix the entry of a field was one static of the init: a
field stored twice was dropped twice, one stored in a loop without end, the
init of a part made the caller forget its own fields, and an init on one
thread dropped the object of another.

The cells of NAMES hold that a function is not taken for an init or a drop
block because of how its name ends.

Usage: init_cleanup_matrix.py IRONC [--jobs N] [--only SUBSTRING]
"""
import argparse
import concurrent.futures
import os
import re
import resource
import subprocess
import sys
import tempfile

PRELUDE = """object Res {
    var id: Int
    init(i: Int) { self.id = i }
    drop { println("drop {self.id}") }
}
func boom(n: Int) {
    val few = [1, 2]
    if n > 0 { println("{few[n + 5]}") }
}
"""

# kind: (declarations, type, expression that makes one numbered @)
KINDS = {
    "object": ("", "Res", "Res(@)"),
    "owner": ("object Own {\n    var r: Res\n    init(i: Int) { self.r = Res(i) }\n}\n",
              "Own", "Own(@)"),
    "map": ("func table(i: Int) -> Map[Int, Res] {\n    var m: Map[Int, Res] = Map()\n"
            "    m.put(1, Res(i))\n    return m\n}\n",
            "Map[Int, Res]", "table(@)"),
    "generic": ("object Gen[T] {\n    var v: T\n    var r: Res\n"
                "    init(v: T, i: Int) {\n        self.v = v\n        self.r = Res(i)\n    }\n}\n",
                "Gen[Int]", "Gen[Int](0, @)"),
}

MAIN = "func main() {\n    val h = H(1)\n    println(\"made {h.n}\")\n}\n"
PLAIN = "object H {\n    var f: $T\n    var n: Int\n    init(b: Int) {\n        self.n = b\n%s    }\n}\n"

# way: (program, what it prints before it stops)
# $T is the type of the field; $1 to $9, and $i, make a value with that number.
WAYS = {
    "once": (PLAIN % "        self.f = $1\n        boom(b)\n" + MAIN, ["drop 1"]),
    "before": ("object H {\n    var f: $T\n    var n: Int\n    init(b: Int) {\n        self.n = b\n"
               "        boom(b)\n        self.f = $1\n    }\n}\n" + MAIN, []),
    "branch": (PLAIN % ("        if b > 0 { self.f = $1 } else { self.f = $2 }\n        boom(b)\n") + MAIN,
               ["drop 1"]),
    "two": ("object H {\n    var f: $T\n    var g: $T\n    var n: Int\n    init(b: Int) {\n"
            "        self.n = b\n        self.f = $1\n        self.g = $2\n        boom(b)\n    }\n}\n" + MAIN,
            ["drop 2", "drop 1"]),
    "named": ("object H {\n    var f: $T\n    var n: Int\n    init make(b: Int) {\n        self.n = b\n"
              "        self.f = $1\n        boom(b)\n    }\n}\n" + MAIN.replace("H(1)", "H.make(1)"),
              ["drop 1"]),
    "heap": (PLAIN % "        self.f = $1\n        boom(b)\n" + MAIN.replace("H(1)", "heap H(1)"), ["drop 1"]),
    "shared": (PLAIN % "        self.f = $1\n        boom(b)\n" + MAIN.replace("H(1)", "shared H(1)"),
               ["drop 1"]),
    "part": ("object P {\n    var p: $T\n    init(b: Int) { self.p = $2 }\n}\n"
             "object H {\n    var f: $T\n    var g: P\n    var n: Int\n    init(b: Int) {\n"
             "        self.n = b\n        self.f = $1\n        self.g = P(b)\n        boom(b)\n    }\n}\n" + MAIN,
             ["drop 2", "drop 1"]),
    "inpart": ("object P {\n    var p: $T\n    init(b: Int) {\n        self.p = $2\n        boom(b)\n    }\n}\n"
               "object H {\n    var f: $T\n    var g: P\n    var n: Int\n    init(b: Int) {\n"
               "        self.n = b\n        self.f = $1\n        self.g = P(b)\n    }\n}\n" + MAIN,
               ["drop 2", "drop 1"]),
    "again": ("func number(d: Int) -> Int {\n    val k = H(d)\n    return k.n\n}\n"
              + PLAIN % ("        self.f = $1\n        if b == 2 { println(\"below {number(3)}\") }\n"
                         "        if b == 2 { boom(b) }\n")
              + MAIN.replace("H(1)", "H(2)"), ["drop 1", "below 3", "drop 1"]),
    "suffix": ("func note_init(n: Int) -> Int { return n + 1 }\n"
               + PLAIN % "        self.f = $1\n        println(\"note {note_init(b)}\")\n        boom(b)\n" + MAIN,
               ["note 2", "drop 1"]),
    # The init is given a list to keep: it is compiled in a variant that takes
    # the list over, under a name of its own.
    "own": ("object H {\n    var f: $T\n    var xs: [Int]\n    var n: Int\n    init(b: Int, xs: [Int]) {\n"
            "        self.n = b\n        self.f = $1\n        self.xs = xs.copy()\n        boom(b)\n    }\n}\n"
            + MAIN.replace("H(1)", "H(1, [4, 5])"), ["drop 1"]),
    "after": (PLAIN % "        self.f = $1\n" + "func main() {\n    val h = H(1)\n    boom(h.n)\n}\n", []),
    "dropinit": ("object D {\n    var i: Int\n    init(i: Int) { self.i = i }\n"
                 "    drop {\n        val q = Q(8)\n        println(\"drop D {q.i}\")\n    }\n}\n"
                 "object Q {\n    var f: $T\n    var i: Int\n    init(i: Int) {\n        self.i = i\n"
                 "        self.f = $8\n    }\n}\n"
                 "object H {\n    var f: $T\n    var d: D\n    var n: Int\n    init(b: Int) {\n"
                 "        self.n = b\n        self.f = $1\n        self.d = D(2)\n        boom(b)\n    }\n}\n" + MAIN,
                 ["drop D 8", "drop 8", "drop 1"]),
    "droppanics": ("object D {\n    var i: Int\n    init(i: Int) { self.i = i }\n"
                   "    drop {\n        println(\"drop D\")\n        boom(self.i)\n    }\n}\n"
                   "object H {\n    var f: $T\n    var d: D\n    var n: Int\n    init(b: Int) {\n"
                   "        self.n = b\n        self.f = $1\n        self.d = D(2)\n        boom(b)\n    }\n}\n"
                   + MAIN, ["drop D", "drop 1"]),
    # The init of the task has stored its field and waits while main makes
    # and ends an object of the same type; then it panics.
    "task": ("object H {\n    var f: $T\n    var n: Int\n"
             "    init(b: Int, i: Int, here: shared Channel[Int], go: shared Channel[Int]) {\n"
             "        self.n = b\n        self.f = $i\n"
             "        if b > 0 {\n            here.send(1)\n            go.recv()\n        }\n        boom(b)\n    }\n}\n"
             "func use(here: shared Channel[Int], go: shared Channel[Int]) {\n"
             "    val h = H(0, 2, here, go)\n    println(\"main {h.n}\")\n}\n"
             "func main() {\n    val here = shared Channel[Int](1)\n    val go = shared Channel[Int](1)\n"
             "    val t = spawn(\"one\") {\n        val h = H(1, 1, here, go)\n        println(\"made {h.n}\")\n    }\n"
             "    here.recv()\n    use(here, go)\n    go.send(1)\n    await t\n}\n",
             ["main 0", "drop 2", "drop 1"]),
}

# A field stored twice. What the value it held first prints depends on when
# an assignment in an init ends it (#1758), so only the last value counts:
# it is dropped once.
STORED_AGAIN = {
    "twice": PLAIN % "        self.f = $1\n        self.f = $2\n        boom(b)\n" + MAIN,
    "loop": PLAIN % ("        self.f = $1\n        var i = 0\n        while i < 3 {\n            self.f = $2\n"
                     "            i += 1\n        }\n        println(\"stored\")\n        boom(b)\n") + MAIN,
}

# An init and a drop block are known by what they are, not by the name of
# their C function: a method named re_init or re_drop is held to what holds
# for any other name. A nocopy object is changed while a call that was lent it
# reads a copy of it as it was: the program stops.
LENT = """interface Tok {
    readonly func id() -> Int
    func NAME()
}
nocopy object Seat impl Tok {
    var n: Int
    init(n: Int) { self.n = n }
    readonly func id() -> Int { return self.n }
    func NAME() { self.n = 99 }
}
object Pad impl Tok {
    var n: Int
    init(n: Int) { self.n = n }
    readonly func id() -> Int { return self.n }
    func NAME() { self.n = 98 }
}
var g: [Tok] = [Seat(1), Pad(2)]
func look(t: Tok) -> Int {
    g[0].NAME()
    return t.id()
}
func main() { println("{look(g[0])}") }
"""
CHANGED = "iron: an object that is in use was changed"
# name: (program, message it stops with)
NAMES = {
    "name_plain": (LENT.replace("NAME", "change"), CHANGED),
    "name_re_init": (LENT.replace("NAME", "re_init"), CHANGED),
    "name_re_drop": (LENT.replace("NAME", "re_drop"), CHANGED),
    # A panic in it is not the panic of a destructor.
    "name_early_drop": (PRELUDE + "func early_drop(n: Int) { boom(n) }\nfunc main() { early_drop(1) }\n",
                        "iron: index out of bounds"),
}


def source(kind, text):
    decls, type_name, make = KINDS[kind]
    text = text.replace("$T", type_name)
    text = re.sub(r"\$(\d|i\b)", lambda m: make.replace("@", m.group(1)), text)
    return PRELUDE + decls + text


def run_cell(ironc, work, name, kind, way):
    again = way in STORED_AGAIN
    if name in NAMES:
        text, message = NAMES[name]
        expected = []
    else:
        text = source(kind, STORED_AGAIN[way] if again else WAYS[way][0])
        message = "iron: destructor panicked" if way == "droppanics" else "iron: index out of bounds"
        expected = None if again else WAYS[way][1]
    path = os.path.join(work, name + ".iron")
    with open(path, "w") as f:
        f.write(text)
    exe = os.path.join(work, name)
    built = subprocess.run([ironc, "build", "--borrow-check=off", path, "-o", exe], capture_output=True, text=True, cwd=work)
    if built.returncode != 0:
        return name, "does not build:\n" + built.stdout + built.stderr
    try:
        ran = subprocess.run([exe], capture_output=True, text=True, errors="replace", timeout=60)
    except subprocess.TimeoutExpired:
        return name, "does not end"
    finally:
        os.unlink(exe)
    if ran.returncode >= 0 or message not in ran.stderr:
        return name, f"exit {ran.returncode}, no '{message}':\n{ran.stderr[-600:]}"
    lines = ran.stdout.split("\n")[:-1]
    if again:
        if way == "loop":
            lines = lines[lines.index("stored") + 1:] if "stored" in lines else ["no store"]
        if lines.count("drop 2") != 1 or (way == "loop" and len(lines) != 1):
            return name, f"the last value is not dropped once: {lines}"
    elif lines != expected:
        return name, f"printed {lines}, expected {expected}"
    return name, None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ironc")
    ap.add_argument("--jobs", type=int, default=4)
    ap.add_argument("--only", default="")
    args = ap.parse_args()
    ironc = os.path.abspath(args.ironc)
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))   # every cell ends in abort()
    cells = [(f"{k}_{w}", k, w) for k in KINDS for w in [*WAYS, *STORED_AGAIN]]
    cells += [(n, None, None) for n in NAMES]
    cells = [c for c in cells if args.only in c[0]]
    failed = 0
    with tempfile.TemporaryDirectory() as work, \
            concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
        for name, error in pool.map(lambda c: run_cell(ironc, work, *c), cells):
            if error:
                failed += 1
                print(f"FAIL {name}: {error}")
    if failed or not cells:
        print(f"init_cleanup_matrix: {failed} of {len(cells)} cells failed")
        return 1
    print(f"init_cleanup_matrix OK ({len(cells)} cells)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
