"""Resolve an enum payload in the declaration and its argument in the caller."""
from pathlib import Path
import subprocess
import sys
import tempfile


PROGRAM = """enum E { Bad(String), Code(Int) }
enum T { Good(Int), Bad }
enum Wrap[X] { First(X), Last(X) }
enum X { Number(Int) }
func fail() -> Result[Int, E] { return Result.Err(E.Code(9)) }
func propagate() -> Result[Int, E] { return Result.Ok(try fail()) }
func main() {
    match propagate() {
        Result.Ok(n) -> println("{n}")
        Result.Err(e) -> match e { E.Code(i) -> println("{i}")  E.Bad(s) -> println(s) }
    }
    val r: Result[T, E] = Result.Ok(T.Good(4))
    match r {
        Result.Ok(t) -> match t { T.Good(i) -> println("{i}")  T.Bad -> println("bad") }
        Result.Err(e) -> println("error")
    }
    val x = Wrap.First(X.Number(7))
    match x {
        Wrap.First(v) -> match v { X.Number(i) -> println("{i}") }
        Wrap.Last(v) -> println("last")
    }
}
"""
DECL = """object Er { val msg: String }
enum Res[T] { Ok(T), Err(Er), Both(T, Er), Byte(UInt8) }
"""


with tempfile.TemporaryDirectory() as d:
    path = Path(d) / "payload.iron"
    exe = Path(d) / "payload"
    for text in [PROGRAM, PROGRAM.replace("T.", "Z.").replace("enum T ", "enum Z ").replace("[T,", "[Z,")
                 .replace("E.", "T.").replace("enum E ", "enum T ").replace(", E]", ", T]")]:
        path.write_text(text)
        subprocess.run([sys.argv[1], "build", path, "-o", exe], check=True)
        assert subprocess.check_output([exe], text=True) == "9\n4\n7\n"
    for line, expected in [
        ("val r: Res[Int] = Res.Err(failed)", "expected Er but got Er?"),
        ("val r = Res.Both(1, failed)", "expected Er but got Er?"),
        ("var r: Res[Int] = Res.Ok(maybe)", "expected Int but got Int?"),
        ("val r: Res[Int] = Res.Both(1, 2)", "expected Er but got Int"),
        ("val r: Res[Int] = Res.Err(1)", "expected Er but got Int"),
    ]:
        path.write_text(DECL + """func main() {
    var failed: Er? = null
    failed = Er("boom")
    var maybe: Int? = null
    """ + line + "\n}\n")
        r = subprocess.run([sys.argv[1], "check", path], text=True, capture_output=True)
        assert r.returncode == 1 and "error[E0217]" in r.stderr and expected in r.stderr, (line, r.stderr)
    path.write_text(DECL + """func main() {
    val a: Res[Int?] = Res.Ok(null)
    val b: Res[Int] = Res.Byte(3)
    val c = Res.Both(1, Er("ok"))
}""")
    subprocess.run([sys.argv[1], "build", path, "-o", exe], check=True)
