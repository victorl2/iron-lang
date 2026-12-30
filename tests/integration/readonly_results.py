"""A readonly factory can hand out values without invoking them (#1834)."""
from pathlib import Path
import subprocess
import sys
import tempfile


DECL = """interface Shape {
    readonly func area() -> Int
}
object Square impl Shape {
    val side: Int
    readonly func area() -> Int { return self.side * self.side }
}
object Drawing {
    val shapes: [Shape]
    readonly func first() -> Shape { return self.shapes[0].copy() }
    readonly func maybe() -> Shape? {
        if self.shapes.len() == 0 { return null }
        return self.first()
    }
    readonly func all() -> [Shape] { return self.shapes.copy() }
    readonly func adder() -> func(Int) -> Int {
        val n = self.first().area()
        return func(x: Int) -> Int { return n + x }
    }
}
"""
PROGRAM = DECL + """func main() {
    val d = Drawing([Square(2)])
    println("{d.first().area()}")
    val s = d.maybe()
    if s != null { println("{s.area()}") }
    val xs = d.all()
    val add = d.adder()
    println("{xs[0].area()} {add(5)}")
}
"""
with tempfile.TemporaryDirectory() as d:
    path = Path(d) / "drawing.iron"
    exe = Path(d) / "drawing"
    path.write_text(PROGRAM)
    for mode in ("off", "on", "strict"):
        subprocess.run([sys.argv[1], "build", "--borrow-check=" + mode, path, "-o", exe],
                       check=True)
        assert subprocess.check_output([exe], text=True) == "4\n4\n4 9\n"
    for body, code in [
        ("func bad() -> Shape { return self.shapes[0] }", "E0328"),
        ("func bad() -> *Int { return null }", "E0280"),
        ('func bad() -> Shape { println("side effect")\n return self.first() }', "E0278"),
    ]:
        path.write_text(DECL.replace("readonly func first()", "readonly " + body + "\n    readonly func first()")
                        + "func main() {}\n")
        r = subprocess.run([sys.argv[1], "check", path], text=True, capture_output=True)
        assert r.returncode == 1 and code in r.stderr, (body, r.stderr)
