"""A bare enum variant gets its type from either side of == and != (#1695)."""
from pathlib import Path
import subprocess
import sys
import tempfile


DECL = """enum Opt[T] { None, Some(T) }
object Pt { val x: Int }
enum Other[T] { None, Some(T) }
"""
SOURCE = DECL + """func missing[T](x: Opt[T]) -> Bool { return Opt.None == x }
func main() {
    val a: Opt[Int] = Opt.Some(1)
    if a == Opt.None { println("none") } else { println("some") }
    val b: Opt[Opt[Pt]] = Opt.Some(Opt.Some(Pt(2)))
    val c: Opt[Opt[Pt]] = Opt.None
    println("{b != Opt.None} {Opt.None != c} {missing(b)} {missing(c)}")
    println("{Opt.None == Opt.Some(1)} {Opt.Some(1) != Opt.None}")
    val r: Result[Void, String] = Result.Ok()
    println("{Result.Ok() == r} {r != Result.Ok()}")
}
"""
with tempfile.TemporaryDirectory() as d:
    path = Path(d) / "compare.iron"
    exe = Path(d) / "compare"
    path.write_text(SOURCE)
    subprocess.run([sys.argv[1], "build", path, "-o", exe], check=True)
    assert subprocess.check_output([exe], text=True) == (
        "some\ntrue false false true\nfalse true\ntrue false\n"
    )
    for expr in ["x == Other.None", "Opt.None < x", 'x == Opt.Some("s")',
                 "x == Opt.Some()", "p == p", "r == Result.Ok()"]:
        path.write_text(DECL + """func main() {
    val x: Opt[Int] = Opt.None
    val p: Opt[Pt] = Opt.None
    val r: Result[Int, String] = Result.Ok(1)
    val wrong = """ + expr + "\n}\n")
        r = subprocess.run([sys.argv[1], "check", path], capture_output=True, text=True)
        assert r.returncode == 1 and "error[E" in r.stderr, (expr, r.stderr)
