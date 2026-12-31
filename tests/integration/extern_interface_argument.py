"""An object given to a parameter of an `extern func` is converted as for a function
written in Iron: to the interface the parameter has, or not at all (#3667)."""
from pathlib import Path
import os
import re
import subprocess
import sys
import tempfile

PROGRAM = """threadsafe interface Face { readonly func id() -> Int }
interface Other { readonly func no() -> Int }
object H impl Other, Face {
    val n: Int
    readonly func id() -> Int { return self.n }
    readonly func no() -> Int { return 0 }
}
object Large impl Face {
    val n: Int
    val a: Int
    val b: Int
    val c: Int
    val d: Int
    val e: Int
    val f: Int
    val g: Int
    readonly func id() -> Int { return self.n + self.g }
}
object Rec impl Other {
    val n: Int
    readonly func no() -> Int { return 0 }
}
extern func takes(f: Face) -> Int
extern func maybe(f: Face?) -> Int
extern func rec(r: Rec) -> Int
extern func both(n: Int32, f: Face, s: String) -> Int
interface D { readonly func m(x: H, f: Face) -> Int }
object DA impl D {
    val n: Int
    readonly func m(x: H, f: Face) -> Int { return x.n + f.id() }
}
func ap(f: func(Face, H) -> Int, h: H) -> Int { return f(h, h) }
func main() {
    val h = H(1)
    val l = Large(2, 0, 0, 0, 0, 0, 0, 8)
    println("{takes(H(1))} {takes(h)} {takes(l)}")
    println("{maybe(h)} {maybe(null)} {rec(Rec(3))} {both(4, h, "abc")}")
    println("{ap(func(a: Face, b: H) -> Int { return a.id() * 10 + b.n }, h)}")
    val hp = heap H(6)
    println("{takes(hp)}")
    var d: D = DA(0)
    println("{d.m(hp, hp)} {d.m(h, l)}")
    free hp
}
"""
# The C type of an interface value is the compiler's own: what the library is given
# is read from the generated C, and the C compiler checks it against the prototype.
LIBRARY = """
#include <stdint.h>
int64_t takes() { return 1; }
int64_t maybe() { return 2; }
int64_t rec() { return 3; }
int64_t both() { return 4; }
"""
WANT = "1 1 1\n2 2 3 4\n11\n1\n12 11\n"
CALLS = [r"takes\(Iron_Face_from_H\(", r"takes\(Iron_Face_from_Large\(", r"both\([^;]*Iron_Face_from_H\(",
         r"Iron_Optional_Iron_Face\)\{ \.value = Iron_Face_from_H\("]


def main():
    ironc = Path(sys.argv[1]).resolve()
    exe = ".exe" if os.name == "nt" else ""
    tools = Path(subprocess.check_output([str(ironc), "toolchain", "path"], text=True).strip()) / "bin"
    with tempfile.TemporaryDirectory(prefix="iron-extern-face-") as temp:
        work = Path(temp).resolve()
        (work / "face.c").write_text(LIBRARY, encoding="utf-8")
        (work / "face.iron").write_text(PROGRAM, encoding="utf-8")
        subprocess.run([str(tools / f"clang{exe}"), "-std=gnu17", "-c", "face.c", "-o", "face.o"], cwd=work, check=True)
        subprocess.run([str(tools / f"llvm-ar{exe}"), "rcs", "libface.a", "face.o"], cwd=work, check=True)
        for more in ([], ["--no-optimize"]):
            # (a direct call of an extern is E0374 where the borrow checker runs)
            flags = ["--borrow-check=off", *more]
            subprocess.run([str(ironc), "build", *flags, f"-L{work}", "-lface", "face.iron", "-o", "face"],
                           cwd=work, check=True)
            got = subprocess.check_output([str(work / f"face{exe}")], text=True)
            assert got == WANT, (flags, got)
            subprocess.run([str(ironc), "build", *flags, "--emit-c", "face.iron"], cwd=work, check=True)
            code = (work / ".iron-build" / "face.c").read_text(encoding="utf-8")
            for call in CALLS:
                assert re.search(call, code), (flags, call)


if __name__ == "__main__":
    main()
