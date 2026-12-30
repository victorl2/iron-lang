"""An ordered and an unordered shared list use the same wrapper (#1675)."""
from pathlib import Path
import re
import subprocess
import sys
import tempfile


SHAPES = """
interface Shape {
    readonly func area() -> Int
}
object Sq impl Shape {
    val side: Int
    readonly func area() -> Int { return self.side * self.side }
}
object Rect impl Shape {
    val w: Int
    val h: Int
    readonly func area() -> Int { return self.w * self.h }
}
"""
IDENTITY = "func id[T](v: T) -> T { return v }\n"
VALUES = "Sq(3), Rect(2, 5), Sq(4)"


def programs():
    for elem, values, item, read in (("Int", "1, 2, 3", "4", ""),
                                     ("Shape", VALUES, "Sq(4)", ".area()")):
        handle = f"shared [{elem}, unordered]"
        literal = f"shared [{values}]"
        start = f"val xs: {handle} = {literal}\n"
        decls = SHAPES + IDENTITY + f"""
object Holder {{ val list: {handle} }}
func make() -> {handle} {{ return {literal} }}
func use(xs: {handle}) -> Int {{ return xs.len() }}
func main() {{
"""
        # The report, including a mutation and a loop through the same handle.
        yield decls + start + f"""
    println("{{xs[0]{read}}}")
    val r = xs.remove(0)
    for s in xs {{ println("{{s{read}}}") }}
}}
""", 2
        for op in ("[0] = V", ".get(0)", ".get_unchecked(0)", ".set(0, V)",
                   ".set_unchecked(0, V)", ".insert(0, V)", ".pop()", ".reverse()"):
            yield decls + start + "xs" + op.replace("V", item) + "\n}\n", 1
        for prefix, name in (("val y = xs", "y"), ("val h = Holder(xs)", "h.list"),
                             ("val ys = [xs]", "ys[0]"), ("", "make()"), ("", "id(xs)")):
            yield decls + start + prefix + f'\nprintln("{{{name}[0]{read}}}")\n}}\n', 1
        yield decls + start + f"""
    val y: {handle}? = xs
    if y != null {{ println("{{y[0]{read}}}") }}
}}
""", 1
        yield decls.replace("xs.len()", f"xs[0]{read}") + start + "use(xs)\n}\n", 1


def loops(first):
    ordered = f"val ordered: shared [Shape] = shared [{VALUES}]"
    unordered = f"val xs: shared [Shape, unordered] = shared [{VALUES}]"
    bindings = (ordered, unordered) if first else (unordered, ordered)
    calls = ("val a = id(ordered)", "val b = id(xs)")
    return SHAPES + IDENTITY + """
func main() {
""" + "\n".join(bindings + (calls if first else calls[::-1])) + """
    println("{a[1].area()}")
    for s in b { println("{s.area()}") }
    xs.clear()
    xs.push(Sq(5))
    println("{xs.len()}")
}
"""


def check(compiler, root):
    src = root / "main.iron"
    binary = root / "run.exe"
    for text, count in programs():
        src.write_text(text, encoding="utf-8")
        result = subprocess.run([compiler, "check", src], cwd=root, text=True,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        errors = re.findall(r"error\[(E\d+)\]", result.stdout)
        if result.returncode != 1 or errors != ["E0329"] * count:
            raise AssertionError(text + "\n" + result.stdout)

    for first in (False, True):
        src.write_text(loops(first), encoding="utf-8")
        subprocess.run([compiler, "build", src, "-o", binary], cwd=root, check=True)
        out = subprocess.check_output([binary], cwd=root, text=True).split()
        # Either group can come first. The two squares must be together.
        if out not in (["10", "9", "16", "10", "1"], ["10", "10", "9", "16", "1"]):
            raise AssertionError(out)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as directory:
        check(Path(sys.argv[1]).resolve(), Path(directory))
