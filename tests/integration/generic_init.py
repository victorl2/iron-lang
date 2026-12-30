"""The receiver of an initializer fixes its object type (#2527)."""
from pathlib import Path
import subprocess
import sys
import tempfile


OBJECT = """object B[T] {
    var v: T
    init(v: T) { self.v = v }
    init of(v: T) { self.v = v }
    init from(o: B[T]) { self.v = o.v }
    init second(n: Int, x: T) { self.v = x }
}
"""
PROGRAM = OBJECT + """object Slot[T] {
    var v: T?
    init empty() { self.v = null }
}
func number(x: B[Int]) -> Int { return x.v }
func vacant(x: Slot[Int]) -> Bool { return x.v == null }
func make() -> Slot[String] { return Slot.empty() }
func main() {
    val a = B(1)
    val b = B.of(3)
    val c: B[Int] = B.of(2)
    val d: B[Int] = B.init(4)
    val e = B.from(b)
    val f = B.second(0, "ok")
    val g = B[Int].of(8)
    val h: Slot[Int] = Slot.empty()
    val i: B[Int?] = B.of(5)
    println("{a.v} {b.v} {c.v} {d.v} {e.v} {f.v} {g.v}")
    println("{h.v == null} {vacant(Slot.empty())} {make().v == null}")
    println("{i.v != null} {number(B.of(7))}")
}
"""


def check(compiler, root):
    src = root / "case.iron"
    src.write_text(PROGRAM, encoding="utf-8")
    out = root / "program"
    subprocess.run([compiler, "build", str(src), "-o", str(out)], check=True, cwd=root)
    result = subprocess.check_output([str(out)], text=True)
    assert result == "1 3 2 4 3 ok 8\ntrue true true\ntrue 7\n", result
    for stmt, error in [
        ('val x: B[String] = B.of(3)', 'E0202'),
        ('val x: B[Int] = B[String].of(3)', 'E0217'),
        ('val x = B(1)  x.of(3)', 'E0303'),
        ('val x = B(1)  x.init(3)', 'E0303'),
        ('val x = B.second(2, 3, 4)', 'E0216'),
    ]:
        src.write_text(OBJECT + 'func main() { ' + stmt + ' }\n', encoding="utf-8")
        r = subprocess.run([compiler, "check", str(src)], capture_output=True, text=True)
        assert r.returncode == 1 and error in r.stderr, (stmt, r.stderr)
        assert "unknown type 'T'" not in r.stderr, (stmt, r.stderr)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as directory:
        check(str(Path(sys.argv[1]).resolve()), Path(directory))
