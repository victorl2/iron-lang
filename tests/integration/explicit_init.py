"""Name.init(args) constructs just as Name(args) does (#2525, #2526)."""
from pathlib import Path
import subprocess
import sys
import tempfile


DECL = """object C {
    var n: Int
    init(k: Int) { self.n = k }
    readonly func a() -> C { return C.init(self.n + 1) }
    readonly func b() -> C { return C(self.n + 1) }
}
object Pt { val x: Int  val label: String }
object Pair[T] { val first: T  val second: T }
object Factory { static func init(i: Int) -> Int { return i + 1 } }
func make(n: Int) -> C { return C.init(n) }
func show(c: C) { val d = C.init(c.n)
    println("{d.n}") }
"""
PROGRAM = DECL + """func main() {
    val c = C(1)
    val x = C.init(c.n)
    println("{c.a().n} {c.b().n} {x.n}")
    show(c)
    val k = 3
    val a = Pt(3, "a")
    val b = Pt.init(3, "b")
    println("{a.x} {b.x} {b.label} {make(k).n} {C.init(k).n}")
    val p = Pair.init(4, 5)
    val q = Pair[String].init("ab", "cd")
    println("{p.first} {q.second} {Factory.init(6)}")
}
"""
with tempfile.TemporaryDirectory() as d:
    path = Path(d) / "constructor.iron"
    exe = Path(d) / "constructor"
    path.write_text(PROGRAM)
    subprocess.run([sys.argv[1], "build", path, "-o", exe], check=True)
    assert subprocess.check_output([exe], text=True) == "2 2 1\n1\n3 3 b 3 3\n4 cd 7\n"
    for call, code in [
        ("c.init(1)", "E0303"), ("C.init(c, 1)", "E0303"),
        ('C.init("x")', "E0217"), ("C.init()", "E0216"),
        ("Pt.init(2)", "E0216"), ("Pt.init(2, 0)", "E0217"),
    ]:
        path.write_text(DECL + "func main() { var c = C(1)\n " + call + " }\n")
        r = subprocess.run([sys.argv[1], "check", path], text=True, capture_output=True)
        assert r.returncode == 1 and code in r.stderr, (call, r.stderr)
