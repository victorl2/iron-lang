#!/usr/bin/env python3
"""The editor shows the methods of a Result as they are written (#1868).

    result_methods.py <ironls>

`r.is_ok()`, `r.is_err()`, `r.value_or(default)` and `r.expect(message)`
are calls of library functions that a program cannot name
(src/stdlib/result.iron). In the editor:
  - after `r.` on a Result the four methods are offered, with the value
    type written in (`func value_or(default: Int) -> Int`), also on a
    Result[Void, E]
  - a hover on the method shows `func Result[T, E].is_ok() -> Bool` and
    what it does, never the name of the function behind it
  - a hover on the receiver still shows the binding and its type
  - `to_int()` shows the Result it returns and `to_int_or` the number
  - a value that is not a Result is not offered them
"""
import os
from pathlib import Path
import sys
import tempfile

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from stdlib_visibility import Checks, Session  # noqa: E402

SOURCE = '''func parse(text: String) -> Result[Int, ParseError] {
    return text.to_int()
}

func save(ok: Bool) -> Result[Void, String] {
    if ok { return Result.Ok() }
    return Result.Err("disk")
}

enum Colour { Red, Green }

func main() {
    val r = parse("12")
    if r.is_ok() and not r.is_err() {
        println("{r.value_or(0)} {r.expect("a number")}")
    }
    val n = "7".to_int_or(0)
    val s = save(true)
    if s.is_ok() { println("saved {n}") }
    val c = Colour.Red
    r.
    println("")
    s.
    println("")
    c.
}
'''

METHODS = {"is_ok", "is_err", "value_or", "expect"}


def main():
    if len(sys.argv) != 2:
        print(__doc__)
        return 2
    ironls = os.path.abspath(sys.argv[1])
    check = Checks()
    with tempfile.TemporaryDirectory(prefix="iron-lsp-result-") as tmp:
        s = Session(ironls, os.path.realpath(tmp))
        try:
            rel = s.open(SOURCE)
            for name, sig in (("is_ok", "func Result[T, E].is_ok() -> Bool"),
                              ("is_err", "func Result[T, E].is_err() -> Bool"),
                              ("value_or", "func Result[T, E].value_or(default: T) -> T"),
                              ("expect", "func Result[T, E].expect(message: String) -> T")):
                h = s.hover(rel, "r." + name, 3) or ""
                check(sig in h, "hover on %s shows the method: %r" % (name, h))
                check("__result" not in h, "hover on %s names no library function: %r" % (name, h))
                check(len(h.split("```")[-1].strip()) > 0, "hover on %s says what it does" % name)
            h = s.hover(rel, "s.is_ok", 3) or ""
            check("func Result[T, E].is_ok() -> Bool" in h and "__result" not in h,
                  "hover on is_ok of a Result[Void, E]: %r" % h)
            h = s.hover(rel, "r.is_ok", 0) or ""
            check("val r: Result[Int, ParseError]" in h, "hover on the receiver: %r" % h)
            h = s.hover(rel, "to_int()", 1) or ""
            check("String.to_int() -> Result[Int, ParseError]" in h, "hover on to_int: %r" % h)
            h = s.hover(rel, "to_int_or", 1) or ""
            check("String.to_int_or(default: Int) -> Int" in h, "hover on to_int_or: %r" % h)

            got = s.c.request("textDocument/completion", s.pos(rel, "    r.\n", 6))
            items = got.get("items", []) if isinstance(got, dict) else (got or [])
            by_label = {i["label"]: i for i in items}
            check(METHODS <= set(by_label), "after `r.`: %s" % sorted(by_label))
            detail = (by_label.get("value_or") or {}).get("detail") or ""
            check("default: Int" in detail and "-> Int" in detail,
                  "value_or is offered with the value type: %r" % detail)
            check(not any(l.startswith("__result") for l in by_label),
                  "no library function is offered after `r.`")
            check(METHODS <= s.complete(rel, "    s.\n", 6), "after `s.` on a Result[Void, E]")
            other = s.complete(rel, "    c.\n", 6)
            check(not (METHODS & other), "another enum is not offered them: %s" % sorted(other))
        finally:
            s.close()
    if check.failures:
        print("result_methods FAIL: %d of %d checks (first: %s)"
              % (len(check.failures), check.count, check.failures[0]))
        return 1
    print("result_methods OK: %d checks" % check.count)
    return 0


if __name__ == "__main__":
    sys.exit(main())
