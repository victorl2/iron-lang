#!/usr/bin/env python3
"""The editor shows the checked integer conversions as they are written (#2160).

    int_conversion_methods.py <ironls>

`n.to_int32()` and `n.to_int32_or(default)` are calls of library functions
that a program cannot name (src/stdlib/int.iron). In the editor:
  - after `n.` on a value of an integer type the twenty conversions are
    offered with their signatures, on Int and on a type that cannot be
    patched (UInt16)
  - a hover on the method shows its signature and what it does, never the
    name of the function behind it
  - signature help inside `n.to_int32_or(` shows `default`, not the
    receiver
  - go to definition on RangeError reaches the library's enum
  - a Float is not offered them
"""
import os
from pathlib import Path
import sys
import tempfile

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from stdlib_visibility import Checks, Session, target_uri  # noqa: E402

SOURCE = '''func wire(quantity: Int) -> Result[Int32, RangeError] {
    return quantity.to_int32()
}

func main() {
    val n = 70000
    val word: UInt16 = 9
    val x = 2.5
    println("{n.to_int16().is_err()} {n.to_uint8_or(255)}")
    println("{word.to_int8().is_ok()} {(n + 1).to_uint32_or(0)}")
    val low = n.to_int8_or(-1)
    n.
    println("")
    word.
    println("")
    x.
}
'''

TARGETS = ("int", "int8", "int16", "int32", "int64", "uint", "uint8", "uint16", "uint32", "uint64")
METHODS = {"to_" + t for t in TARGETS} | {"to_" + t + "_or" for t in TARGETS}


def main():
    if len(sys.argv) != 2:
        print(__doc__)
        return 2
    ironls = os.path.abspath(sys.argv[1])
    check = Checks()
    with tempfile.TemporaryDirectory(prefix="iron-lsp-intconv-") as tmp:
        s = Session(ironls, os.path.realpath(tmp))
        try:
            rel = s.open(SOURCE)
            for needle, off, sig in (
                    ("quantity.to_int32", 10, "func to_int32() -> Result[Int32, RangeError]"),
                    ("n.to_int16", 3, "func to_int16() -> Result[Int16, RangeError]"),
                    ("n.to_uint8_or", 3, "func to_uint8_or(default: UInt8) -> UInt8"),
                    ("word.to_int8", 6, "func to_int8() -> Result[Int8, RangeError]"),
                    ("(n + 1).to_uint32_or", 9, "func to_uint32_or(default: UInt32) -> UInt32")):
                h = s.hover(rel, needle, off) or ""
                check(sig in h, "hover on %s shows the method: %r" % (needle, h))
                check("__int_to" not in h and "__uint_to" not in h,
                      "hover on %s names no library function: %r" % (needle, h))
                check(len(h.split("```")[-1].strip()) > 0, "hover on %s says what it does" % needle)
            h = s.hover(rel, "n.to_int16", 0) or ""
            check("val n: Int" in h, "hover on the receiver: %r" % h)

            got = s.c.request("textDocument/completion", s.pos(rel, "    n.\n", 6))
            items = got.get("items", []) if isinstance(got, dict) else (got or [])
            by_label = {i["label"]: i for i in items}
            check(METHODS <= set(by_label), "after `n.`: %s" % sorted(by_label))
            check("to_string" in by_label, "to_string is still offered after `n.`")
            detail = (by_label.get("to_int32") or {}).get("detail") or ""
            check("Result[Int32, RangeError]" in detail, "to_int32 is offered with its Result: %r" % detail)
            detail = (by_label.get("to_uint8_or") or {}).get("detail") or ""
            check("default: UInt8" in detail and "-> UInt8" in detail,
                  "to_uint8_or is offered with its default: %r" % detail)
            check(not any(l.startswith("__") for l in by_label),
                  "no library function is offered after `n.`")
            check(METHODS <= s.complete(rel, "    word.\n", 9), "after `word.` on a UInt16")
            other = s.complete(rel, "    x.\n", 6)
            check(not (METHODS & other), "a Float is not offered them: %s" % sorted(other))

            sh = s.c.request("textDocument/signatureHelp", s.pos(rel, "n.to_int8_or(-1", 13)) or {}
            sigs = sh.get("signatures") or []
            label = sigs[0]["label"] if sigs else ""
            check(label == "func to_int8_or(default: Int8) -> Int8",
                  "signature help inside to_int8_or(: %r" % label)
            check(sh.get("activeParameter", 0) == 0, "the default is the active parameter: %r" % sh)

            sh = s.c.request("textDocument/signatureHelp", s.pos(rel, "n.to_int16().is_err(", 20)) or {}
            sigs = sh.get("signatures") or []
            label = sigs[0]["label"] if sigs else ""
            check("__result" not in label, "signature help inside is_err( names no library function: %r" % label)

            d = s.definition(rel, "RangeError", 2)
            check(any((target_uri(t) or "").endswith("stdlib/int.iron") for t in d),
                  "definition of RangeError is in int.iron: %r" % d)
        finally:
            s.close()
    if check.failures:
        print("int_conversion_methods FAIL: %d of %d checks (first: %s)"
              % (len(check.failures), check.count, check.failures[0]))
        return 1
    print("int_conversion_methods OK: %d checks" % check.count)
    return 0


if __name__ == "__main__":
    sys.exit(main())
