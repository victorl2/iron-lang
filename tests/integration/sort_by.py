"""Stable list order with owned values, equal keys and captured keys (#1819)."""
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

compiler = str(Path(sys.argv[1]).resolve())
source = """
import math

object Bar {
    val ts: Int
    val px: Float
}
object Row {
    val label: String
    val values: [Int]
}

nocopy object Token {
    val id: Int
    drop { println("drop {self.id}") }
}
interface Shape { readonly func area() -> Int }
object Square impl Shape {
    val side: Int
    readonly func area() -> Int { return self.side * self.side }
}

func moves() {
    var tokens = [Token(9), Token(1)]
    tokens.sort_by(func(t: Token) -> Int { return t.id })
    for t in tokens { println("token {t.id}") }

    var shapes: [Shape] = []
    shapes.push(Square(3))
    shapes.push(Square(1))
    shapes.sort_by(func(s: Shape) -> Int { return s.area() })
    for s in shapes { println("area {s.area()}") }
}

func name(row: Row) -> String { return row.label }
func parity(i: Int) -> String { return "code {i % 2}" }

func main() {
    moves()
    var bars = [Bar(3, 1.0), Bar(1, 2.0), Bar(2, 3.0)]
    bars.sort_by(func(b: Bar) -> Int { return b.ts })
    println("{bars[0].ts}")

    val nan = Math.sqrt(-1.0)
    var prices = [Bar(0, nan), Bar(1, 2.0), Bar(2, -0.0), Bar(3, 0.0),
                  Bar(4, nan), Bar(5, -1.0), Bar(6, 2.0)]
    prices.sort_by(func(b: Bar) -> Float { return b.px })
    for b in prices { println("f {b.ts}") }

    var rows = [Row("blue", [0]), Row("blue", [1]), Row("black", [2])]
    rows.sort_by(name)
    for row in rows { println("{row.label} {row.values[0]}") }

    var xs: [Int] = []
    var calls = 0
    val modulus = 97
    val key = func(x: Int) -> Int {
        calls += 1
        return x * 41 % modulus
    }
    xs.sort_by(key)
    xs.push(0)
    xs.sort_by(key)
    for i in range(4096) { xs.push(i + 1) }
    xs.sort_by(key)
    xs.sort_by(parity)
    println("calls {calls}")
    for x in xs { println("{x}") }
}
"""
ordered = sorted(range(4097), key=lambda i: (i % 2, i * 41 % 97))
expected = ["token 1", "token 9", "area 1", "area 9", "drop 1", "drop 9",
            "1", "f 5", "f 2", "f 3", "f 1", "f 6", "f 0", "f 4",
            "black 2", "blue 0", "blue 1", "calls 4098", *map(str, ordered)]

with tempfile.TemporaryDirectory() as work:
    os.chdir(work)
    Path("order.iron").write_text(source)
    for borrow in ("on", "strict", "off"):
        subprocess.run([compiler, "build", "order.iron", "--borrow-check=" + borrow,
                        "-o", "order"], check=True)
        cmd = ["./order"]
        if borrow == "off" and shutil.which("valgrind"):
            cmd = ["valgrind", "-q", "--leak-check=full", "--error-exitcode=77", *cmd]
        got = subprocess.check_output(cmd, text=True).splitlines()
        if got != expected:
            diff = next((i for i in range(min(len(got), len(expected))) if got[i] != expected[i]),
                        min(len(got), len(expected)))
            sys.exit(f"{borrow} row {diff}: got {got[diff:diff+3]}, wanted {expected[diff:diff+3]}")

    for binding, arg, error in [
        ("var", "", "expects 1"), ("var", "func(x: Int) -> Bool { return x == 0 }", "Int, Float or String"),
        ("var", "func(x: String) -> Int { return 1 }", "Int"),
        ("val", "func(x: Int) -> Int { return x }", "immutable list"),
    ]:
        Path("bad.iron").write_text(f"func main() {{ {binding} xs = [1, 2]\n xs.sort_by({arg}) }}")
        p = subprocess.run([compiler, "check", "bad.iron"], capture_output=True, text=True)
        if p.returncode <= 0 or error not in p.stderr:
            sys.exit(f"expected {error} for {binding}, {arg}\n{p.stderr}")
    print("sort_by OK")
