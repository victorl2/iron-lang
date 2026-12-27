#!/usr/bin/env python3
"""A `drop` block that holds a view of its receiver while the global that is
ending is changed (#2566).

When the program ends the globals are released where they lie, so `self` of
the block and the global are one object: a function that grows `book.items`
grows the list the block has a view of. The program stops at the change, and
the checker reports the block. A block that changes the global before it takes
the view or after it has read it, or that changes something else, runs. No
program makes an invalid read.

Usage: drop_block.py IRONC [--jobs N] [--only TEXT] [--shard I/N]
"""
import os
import re
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

HEAD = '''func name(i: Int) -> String { return "name number {i} long enough for the heap" }
var other: [String] = [name(1), name(2)]
var step: func() -> Void = nothing
func nothing() { return }
func read(v: View[String]) { println(v[0]) }
func hold(v: View[String]) {
    change()
    println(v[0])
}
func each(v: View[String]) {
    for s in v {
        change()
        println(s)
        break
    }
    println(v[0])
}
'''

# name: (the type and the global that holds the value, the way to the value,
#        whether the checker can name the global the value lies in; None: the
#        elements of a growable list and of a bounded vector leave it before
#        their blocks run, so the value is not in the global any more and
#        every program runs)
PLACES = {
    "global": ("var g: Book = Book()", "g", True),
    "field": ("object Shelf {\n    var book: Book\n    init() { self.book = Book() }\n}\n"
              "var g: Shelf = Shelf()", "g.book", True),
    "deep": ("object Shelf {\n    var book: Book\n    init() { self.book = Book() }\n}\n"
             "object Room {\n    var shelf: Shelf\n    init() { self.shelf = Shelf() }\n}\n"
             "var g: Room = Room()", "g.shelf.book", True),
    "fixed": ("var g: [Book; 1] = [Book()]", "g[0]", True),
    "bounded": ("var g: [Book; <=2] = [Book()]", "g[0]", None),
    "interface": ("interface Desk { func alter() }\nvar g: Desk = Book()", "g", True),
    "list": ("var g: [Book] = [Book()]", "g[0]", None),
    "handle": ("var g: shared Book = shared Book()", "g", True),
    "handle_field": ("object Shelf {\n    var book: shared Book\n    init() { self.book = shared Book() }\n}\n"
                     "var g: Shelf = Shelf()", "g.book", False),
    "handle_list": ("var g: [shared Book] = [shared Book()]", "g[0]", None),
}

# name: the change of the value at `{g}`
CHANGES = {
    "push": "for i in range(80) { {g}.items.push(name(i)) }",
    "replace": "{g}.items = [name(9)]",
    "clear": "{g}.items.clear()",
    "element": "{g}.items[0] = name(9)",
}

# name: (the block; `change()` changes the global, what it does)
STOPS, RUNS = True, False
BLOCKS = {
    "local": ("val v = self.items.view()\n        change()\n        println(v[0])", STOPS),
    "slice": ("val v = self.items.view().slice(0, 1)\n        change()\n        println(v[0])", STOPS),
    "inline": ("val v = self.items.view()\n        {inline}\n        println(v[0])", STOPS),
    "given": ("hold(self.items.view())", STOPS),
    "loop": ("each(self.items.view())", STOPS),
    "method": ("self.show()", STOPS),
    "one_arm": ("val v = self.items.view()\n        if v.len() > 0 { change() }\n        println(v[0])", STOPS),
    "bytes": ("val v = self.items[0].bytes()\n        change()\n        println(\"{v[0]}\")", STOPS),
    # Right programs.
    "change_first": ("change()\n        other.push(name(3))\n        val v = other.view()\n        println(v[0])", RUNS),
    "change_after": ("val v = self.items.view()\n        println(v[0])\n        change()", RUNS),
    "read_before": ("read(self.items.view())\n        change()", RUNS),
    "other_list": ("val v = self.items.view()\n        other.push(name(3))\n        println(v[0])", RUNS),
    "copied": ("val c = self.items.copy()\n        val v = c.view()\n        change()\n        println(v[0])", RUNS),
}


def programs():
    for p, (decl, way, named) in PLACES.items():
        for c, change in CHANGES.items():
            change = change.replace("{g}", way)
            if named is None:
                change = "if g.len() > 0 { %s }" % change
            if c in ("clear", "element") and p not in ("global", "field"):
                continue
            for b, (body, stops) in BLOCKS.items():
                # How the view is held crossed with the change in one place.
                if p != "global" and c != "push" and b in ("slice", "loop", "method", "one_arm"):
                    continue
                if named is None:
                    stops = RUNS
                # A view of the list reads the element that is there now; one
                # of the bytes of an element is ended by its replacement.
                # The text of an element stays where it is when the list grows.
                hit = stops and (c == "element") <= (b == "bytes") and (c, b) != ("push", "bytes")
                text = HEAD + "object Book {\n    var items: [String]\n" \
                    "    init() { self.items = [name(1), name(2)] }\n" \
                    "    func show() {\n        val v = self.items.view()\n        change()\n" \
                    "        println(v[0])\n    }\n" \
                    "    drop {\n        %s\n    }\n}\n" % body.replace("{inline}", change)
                if p == "interface":
                    if b == "inline":
                        continue
                    text = text.replace("object Book {", "object Book impl Desk {\n    func alter() { %s }"
                                        % change.replace("g.items", "self.items"))
                text += decl + "\nfunc change() { %s }\nfunc main() { println(\"main\") }\n" % (
                    "g.alter()" if p == "interface" else change)
                yield "%s/%s/%s" % (p, c, b), text, hit, stops, named


def run(cmd, work):
    p = subprocess.run(cmd, cwd=work, env=dict(os.environ, IRON_OFFLINE="1"),
                       stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    return p.returncode, p.stdout.decode(errors="replace"), p.stderr.decode(errors="replace")


def run_cell(ironc, work, item):
    key, text, hit, stops, named = item
    name = key.replace("/", "_")
    path = os.path.join(work, name + ".iron")
    with open(path, "w") as f:
        f.write(text)
    # The checker. What it says of a loop or a list that is changed at one
    # element is the affair of other rules: asked where the view must stop.
    code, out, err = run([ironc, "check", "--borrow-check=on", path], work)
    if hit and named and "error[E0377]" not in out + err:
        return key, "the checker accepts it"
    if not stops and code != 0:
        return key, "the checker rejects a right program:\n" + out + err
    # The program itself: without the checker, which is on in a default build.
    code, out, err = run([ironc, "build", "--borrow-check=off", path, "-o", name + ".bin"], work)
    if code != 0:
        return key, "does not build:\n" + out + err
    binary = os.path.join(work, name + ".bin")
    code, out, err = run(["valgrind", "-q", "--error-exitcode=77", binary], work)
    os.unlink(binary)
    if re.search(r"Invalid (read|write)|uninitialised", err):
        return key, "a memory error:\n" + err
    if hit:
        if code == 0 or not re.search(r"value changed while a view of it is in use|list changed", err):
            return key, "exit %d, expected a stop, printed %r\n%s" % (code, out, err)
    elif code != 0:
        return key, "exit %d, expected 0, printed %r\n%s" % (code, out, err)
    return key, None


def main(argv):
    ironc = os.path.abspath(argv[1])
    opt = {"--jobs": "4", "--only": "", "--shard": "0/1"}
    rest = argv[2:]
    while rest:
        a = rest.pop(0)
        if a not in opt:
            sys.exit("unknown argument: " + a)
        opt[a] = rest.pop(0)
    if subprocess.run(["sh", "-c", "command -v valgrind"], stdout=subprocess.DEVNULL).returncode:
        print("view_value_pins_drop_block SKIPPED (no valgrind)")
        return 0
    shard, shards = map(int, opt["--shard"].split("/"))
    todo = [c for c in programs() if opt["--only"] in c[0]][shard::shards]
    bad = 0
    with tempfile.TemporaryDirectory() as work, ThreadPoolExecutor(int(opt["--jobs"])) as pool:
        for key, why in pool.map(lambda c: run_cell(ironc, work, c), todo):
            if why:
                bad += 1
                print("FAIL %s: %s" % (key, why))
    print("view_value_pins_drop_block: %d programs, %d must stop, %d failed" % (
        len(todo), sum(c[2] for c in todo), bad))
    return 1 if bad or not todo else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
