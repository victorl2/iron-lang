#!/usr/bin/env python3
"""The editor shows a `get` whose value a method changes as the call it is (#1832).

    lent_get_method.py <ironls>

`xs.get(i).m()` and `m.get(k).m()` with a method that changes its receiver
change the value where the list or map keeps it: after the type check the
checker reads the `get` as a subscript of the collection. The editor shows
the program as it is written:
  - a hover on that `get` shows the method of the list or of the map, as on
    a `get` whose value is only read
  - signature help inside its parentheses shows `get`
  - the `get` has a semantic token, so the line has as many tokens as the
    same line with a method that reads
"""
import os
from pathlib import Path
import sys
import tempfile

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from stdlib_visibility import Checks, Session  # noqa: E402

SOURCE = '''interface Handler {
    func run() -> Int
    readonly func seen() -> Int
}

object Adder impl Handler {
    var total: Int
    init() {
        self.total = 0
    }
    func run() -> Int {
        self.total += 1
        return self.total
    }
    readonly func seen() -> Int {
        return self.total
    }
}

func main() {
    var table = Map[String, Handler]()
    table.put("a", Adder())
    var items: [Handler] = [Adder()]
    val key = "a"
    val a = table.get(key).run()
    val b = items.get(0).run()
    val c = table.get(key).seen()
    val d = items.get(0).seen()
    println("{a} {b} {c} {d}")
}
'''


def tokens_on_line(data, line):
    n = at = 0
    for i in range(0, len(data), 5):
        at += data[i]
        if at == line:
            n += 1
    return n


def main():
    if len(sys.argv) != 2:
        print(__doc__)
        return 2
    ironls = os.path.abspath(sys.argv[1])
    check = Checks()
    with tempfile.TemporaryDirectory(prefix="iron-lsp-lent-get-") as tmp:
        s = Session(ironls, os.path.realpath(tmp))
        try:
            rel = s.open(SOURCE)
            for changed, read in (("val a = table.get", "val c = table.get"),
                                  ("val b = items.get", "val d = items.get")):
                h = s.hover(rel, changed, len(changed) - 2) or ""
                want = s.hover(rel, read, len(read) - 2) or ""
                check(".get(" in want, "hover on a get that is read names the method: %r" % want)
                check(h == want, "hover on the get a method changes: %r, read: %r" % (h, want))
            for changed, read in (("val a = table.get(", "val c = table.get("),
                                  ("val b = items.get(", "val d = items.get(")):
                got = s.c.request("textDocument/signatureHelp", s.pos(rel, changed, len(changed)))
                want = s.c.request("textDocument/signatureHelp", s.pos(rel, read, len(read)))
                sigs = (got or {}).get("signatures") or []
                check(sigs and "get" in sigs[0].get("label", ""),
                      "signature help inside the get a method changes: %r" % got)
                check(got == want, "signature help: %r, read: %r" % (got, want))
            got = s.c.request("textDocument/semanticTokens/full",
                              {"textDocument": {"uri": s.pos(rel, "func main")["textDocument"]["uri"]}})
            data = (got or {}).get("data") or []
            lines = SOURCE.split("\n")
            for changed, read in (("val a = table.get", "val c = table.get"),
                                  ("val b = items.get", "val d = items.get")):
                la = next(i for i, l in enumerate(lines) if changed in l)
                lb = next(i for i, l in enumerate(lines) if read in l)
                check(tokens_on_line(data, la) == tokens_on_line(data, lb) > 0,
                      "tokens on `%s...`: %d, on `%s...`: %d"
                      % (changed, tokens_on_line(data, la), read, tokens_on_line(data, lb)))
        finally:
            s.close()
    if check.failures:
        print("lent_get_method FAIL: %d of %d checks (first: %s)"
              % (len(check.failures), check.count, check.failures[0]))
        return 1
    print("lent_get_method OK: %d checks" % check.count)
    return 0


if __name__ == "__main__":
    sys.exit(main())
