"""Built-in types in explicit arguments and ordinary indexing (#1641)."""
from pathlib import Path
import re
import subprocess
import sys
import tempfile


SIZE = "func size[T](x: T) -> Int { return 1 }\n"
VIEWS = """
    var xs: [UInt8] = [UInt8(1), UInt8(2)]
    val a = size[View[UInt8]](xs.view())
    val b = size[Bytes](xs.view())
    val c = size[ViewMut[UInt8]](xs.view_mut())
"""


def program(body, decls=""):
    return SIZE + decls + "\nfunc main() {\n" + body + "\n}\n"


def check_arguments(compiler, directory):
    source = directory / "main.iron"
    binary = directory / "program.exe"

    def run(text, expected):
        source.write_text(text, encoding="utf-8")
        subprocess.run([compiler, "build", source, "-o", binary], cwd=directory, check=True)
        output = subprocess.check_output([binary], cwd=directory, text=True)
        if output.strip() != expected:
            raise AssertionError((text, output, expected))

    def reject(text, code):
        source.write_text(text, encoding="utf-8")
        check = subprocess.run([compiler, "check", source], cwd=directory, text=True,
                               stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        if check.returncode != 1 or re.findall(r"error\[(E\d+)\]", check.stdout) != [code]:
            raise AssertionError((text, code, check.returncode, check.stdout))

    run(program(VIEWS + '    println("{a} {b} {c}")'), "1 1 1")
    run(program(VIEWS + '    println("{a} {b} {c}")', 'enum Op { View, ViewMut, Bytes }'), "1 1 1")
    run(program("""
    var xs = [UInt8(3)]
    val a = two[Bytes, Int](xs.view(), 0)
    val b = two[Int, Bytes](0, xs.view())
    println("{a} {b}")""", "func two[A, B](x: A, y: B) -> Int { return 2 }"), "2 2")
    # The type argument is valid. Keeping the view in a field still isn't.
    reject(program(VIEWS + "    val d = Cell[View[UInt8]](xs.view())",
                   "object Cell[T] { val x: T }"), "E0369")
    run(program("""
    val h = spawn("one") { return 4 }
    val a = size[Task[Int]](h)
    val done = spawn("empty") {}
    val b = size[Task[Void]](done)
    await done
    println("{a} {b} {await h}")"""), "1 1 4")
    run(program("""
    val a = Tag[View[Int]](2)
    val b = Tag[Bytes](3)
    val c = Tag[(Int, Bytes)](4)
    val d = Tag[[Bytes]](5)
    println("{a.n} {b.n} {c.n} {d.n}")""", "object Tag[T] { val n: Int }"), "2 3 4 5")
    run(program("""
    val View = [2, 3]
    val Bytes = 1
    val Task = [7]
    val Void = 0
    println("{View[Bytes]} {Task[Void]}")"""), "3 7")
    run(program("""
    val a = size[CellBytes](CellBytes(9))
    val b = size[CellView[Int]](CellView[Int](3))
    println("{a} {b}")""", "object CellBytes { val n: Int }\nobject CellView[T] { val x: T }"), "1 1")
    # The built-in names themselves are reserved at top level (#1729).
    reject(program("", "object Bytes { val n: Int }"), "E0201")

    for name in ("View", "ViewMut", "Bytes", "Task", "Void", "Task[Int]", "View[Int]"):
        reject(program(f"    val xs = [0]\n    val n = xs[{name}]"), "E0202")
    for name in ("Void", "Simd[Void, 16]", "View[Void]"):
        reject(program(f"    val n = size[{name}](1)"), "E0388")
    reject(program("    val xs = [0]\n    val n = xs[Bytes]", "enum Op { Bytes }"), "E0202")
    reject(program("    val xs = [0]\n    val n = xs[Byets]"), "E0200")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        check_arguments(Path(sys.argv[1]).resolve(), Path(tmp))
