"""Substitute the whole argument into T? (#1643, #1644)."""
from pathlib import Path
import re
import subprocess
import sys
import tempfile


PICK = """func pick[T](x: T, ok: Bool) -> T? {
    if ok { return x }
    return null
}
"""
SLOT = """object Slot[T] {
    var v: T?
    init(x: T) { self.v = x }
}
"""
CASES = [
    (PICK + """func test(p: *Int) {
    val first = pick[*Int](p, true)
    val second = pick[*Int](p, false)
    println("{first != null} {second == null}")
}
func main() { var xs = [4] test(xs[0]) }
""", "true true\n"),
    (PICK + """func main() {
    val f = pick(func() -> Int { return 3 }, true)
    if f != null { println("{f()}") }
    val g = pick[func() -> Int](func() -> Int { return 4 }, false)
    println("{g == null}")
}
""", "3\ntrue\n"),
    (SLOT + """func main() {
    val offset = 5
    val s = Slot(func(x: Int) -> Int { return x + offset })
    if s.v != null { println("{s.v(2)}") }
}
""", "7\n"),
    (PICK + """func id[T](x: T) -> T { return x }
func main() {
    val f = id(pick(func() -> Int { return 3 }, true))
    val g = id(func() -> Int? { return null })
    if f != null { println("{f()} {g() == null}") }
}
""", "3 true\n"),
    (PICK + """func main() {
    val x: Int? = 2
    val y = pick(func() -> Int? { return x }, true)
    if y != null { println("{y() != null}") }
}
""", "true\n"),
]
BAD = [
    (PICK + "func main() {\n    val n: Int? = 3\n    val x = pick(n, true)\n}\n", 7),
    (PICK + "func main() {\n    val x = pick[Int?](3, true)\n}\n", 6),
    (SLOT + "func main() {\n    val s = Slot[Int?](3)\n}\n", 6),
    (SLOT + "func test(x: Slot[Int?]) {}\nfunc main() {}\n", 5),
]


def exercise(compiler, root):
    source = root / "option.iron"
    exe = root / "option"
    for program, expected in CASES:
        source.write_text(program, encoding="utf-8")
        subprocess.run([compiler, "build", "--dev", str(source), "-o", str(exe)],
                       cwd=root, check=True)
        output = subprocess.check_output([str(exe)], text=True)
        assert output == expected, (program, output)
    for program, line in BAD:
        source.write_text(program, encoding="utf-8")
        r = subprocess.run([compiler, "check", str(source)], text=True, capture_output=True)
        assert r.returncode == 1 and re.search(
            rf"error\[E0202\].*T\?.*T is already optional .*Int\?.*\n.*option\.iron:{line}:",
            r.stderr), (program, r.stderr)
        assert "E0101" not in r.stderr and "E0176" not in r.stderr, r.stderr
    # The specializer's notation must never become a source spelling.
    for annotation in ["?func() -> Int", "(func() -> Int)?"]:
        source.write_text(f"func f(x: {annotation}) {{}}\nfunc main() {{}}\n", encoding="utf-8")
        r = subprocess.run([compiler, "check", str(source)], text=True, capture_output=True)
        assert r.returncode == 1 and "E0101" in r.stderr, (annotation, r.stderr)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        exercise(str(Path(sys.argv[1]).resolve()), Path(tmp))
