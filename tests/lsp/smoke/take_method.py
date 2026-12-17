#!/usr/bin/env python3
"""The editor shows take() on a value that is never copied implicitly (#1473).

    take_method.py <ironls>

`x.take()` moves an interface value, an object that owns a list or holds an
interface value, a nocopy object, a tuple of one of these, or an optional
of one. On an optional field, element, `var` parameter or global the
checker calls a library function for it (`__opt_take`,
src/stdlib/result.iron) that a program cannot name. In the editor:
  - after `x.` on such a value `take` is offered, with the type it gives
  - a hover on the take of an optional field shows `func take() -> T?` (the
    value type inside a null test) and what it does, never the name of the
    function behind it
  - a value that is copied by naming it (a number, a String, an object of
    plain fields, a shared handle) and a lock are not offered it
"""
import os
from pathlib import Path
import sys
import tempfile

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from stdlib_visibility import Checks, Session  # noqa: E402

SOURCE = '''interface Shape {
    readonly func area() -> Int
}

object Square impl Shape {
    val side: Int
    readonly func area() -> Int {
        return self.side * self.side
    }
}

object Point {
    val x: Int
}

object Canvas {
    var last: Shape?
    var shapes: [Shape]
    var origin: Point
    var lock: Mutex[Int]?
    init() {
        self.last = Square(2)
        self.shapes = []
        self.origin = Point(0)
        self.lock = null
    }
    func keep() -> Bool {
        if self.last != null {
            self.shapes.push(self.last.take())
        }
        val gone = self.last.take()
        return gone == null
    }
    func probe() {
        self.last.
        println("")
        self.origin.
        println("")
        self.lock.
        println("")
    }
}

func main() {
    var c = Canvas()
    val s: Shape = Square(3)
    val h = shared Square(4)
    val n = 5
    s.
    println("")
    c.
    println("")
    h.
    println("")
    n.
    println("{c.keep()}")
}
'''


def main():
    if len(sys.argv) != 2:
        print(__doc__)
        return 2
    ironls = os.path.abspath(sys.argv[1])
    check = Checks()
    with tempfile.TemporaryDirectory(prefix="iron-lsp-take-") as tmp:
        s = Session(ironls, os.path.realpath(tmp))
        try:
            rel = s.open(SOURCE)
            h = s.hover(rel, "self.shapes.push(self.last.take", 27) or ""
            check("func take() -> Shape" in h and "Shape?" not in h.split("```")[1],
                  "hover on the take inside the null test gives the value: %r" % h)
            check("__opt_take" not in h, "hover names no library function: %r" % h)
            check("keeps `null`" in h, "hover says what it does: %r" % h)
            h = s.hover(rel, "val gone = self.last.take", 21) or ""
            check("func take() -> Shape?" in h and "__opt_take" not in h,
                  "hover on the take of the optional field: %r" % h)

            got = s.c.request("textDocument/completion", s.pos(rel, "    s.\n", 6))
            items = got.get("items", []) if isinstance(got, dict) else (got or [])
            by_label = {i["label"]: i for i in items}
            check("take" in by_label and "area" in by_label,
                  "after `s.` on an interface value: %s" % sorted(by_label))
            detail = (by_label.get("take") or {}).get("detail") or ""
            check("func take() -> Shape" in detail, "take is offered with its type: %r" % detail)
            check(not any(l.startswith("__opt_take") for l in by_label),
                  "no library function is offered after `s.`")
            got = s.c.request("textDocument/completion", s.pos(rel, "        self.last.\n", 18))
            items = got.get("items", []) if isinstance(got, dict) else (got or [])
            by_label = {i["label"]: i for i in items}
            detail = (by_label.get("take") or {}).get("detail") or ""
            check("func take() -> Shape?" in detail,
                  "after `self.last.` the take gives the optional: %r" % detail)
            check("take" in s.complete(rel, "    c.\n", 6),
                  "an object that owns a list is offered take")
            for where, col, what in (("        self.origin.\n", 20, "an object of plain fields"),
                                     ("        self.lock.\n", 18, "an optional lock"),
                                     ("    h.\n", 6, "a shared handle"),
                                     ("    n.\n", 6, "a number")):
                other = s.complete(rel, where, col)
                check("take" not in other, "%s is not offered take: %s" % (what, sorted(other)))
        finally:
            s.close()
    if check.failures:
        print("take_method FAIL: %d of %d checks (first: %s)"
              % (len(check.failures), check.count, check.failures[0]))
        return 1
    print("take_method OK: %d checks" % check.count)
    return 0


if __name__ == "__main__":
    sys.exit(main())
