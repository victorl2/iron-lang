"""Check the storage and warning for each interface and implementor (#1604, #1702)."""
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
    val tag: Int
    readonly func area() -> Int { return self.side * self.side }
}
object Rect impl Shape {
    val w: Int
    val h: Int
    readonly func area() -> Int { return self.w * self.h }
}
func main() {
    var xs: [Shape, layout: soa] = [Sq(3, 1), Rect(2, 5)]
    ACTION
    println("{ITEM.area()} {xs.len()}")
}
"""


def shapes():
    for method in ("remove(1)", "pop()"):
        text = SHAPES.replace("ACTION", "val last = xs." + method).replace("ITEM", "last")
        yield text, "10 1", [], ["Rect", "Sq"]
    text = SHAPES.replace("ITEM", "xs[0]")
    yield text.replace("ACTION", "xs[0] = Sq(4, 1)"), "16 2", [], ["Rect", "Sq"]
    text = text.replace("ACTION", "").replace("var xs", "val xs")
    yield text, "9 2", ["Rect", "Sq"], []
    # Only one implementor needs drop glue and must keep its whole struct.
    text = text.replace("tag: Int", "tag: String").replace("Sq(3, 1)", 'Sq(3, "tag")')
    yield text, "9 2", ["Rect"], ["Sq"]


def function(name, hint):
    # Same instruction numbers in both functions, different interfaces.
    method = name.lower()
    return f"""
interface {name} {{
    readonly func {method}() -> Int
}}
object {name}1 impl {name} {{
    val x: Int
    val y: Int
    readonly func {method}() -> Int {{ return self.x + self.y }}
}}
object {name}2 impl {name} {{
    val x: Int
    val z: Int
    readonly func {method}() -> Int {{ return self.x + self.z }}
}}
func f{method}() -> Int {{
    val xs: [{name}{hint}] = [{name}1(1, 2), {name}2(3, 4)]
    var n = 0
    for v in xs {{ n = n + v.{method}() }}
    return n
}}
"""


def collisions():
    main = 'func main() { println("{fa()} {fb()}") }\n'
    for first, second in (("A", "B"), ("B", "A")):
        for other in ("", ", layout: aos"):
            a = function("A", ", layout: soa")
            b = function("B", other)
            text = (a + b if first == "A" else b + a) + main
            yield text, "10 10", ["A1", "A2"], ["B1", "B2"]
        # A literal is also evidence that its interface can omit unused fields.
        # The unused field name must be unique across the whole program.
        a = function(first, "").replace("self.x + self.y", "self.x").replace("val y:", "val unused:")
        text = a + function(second, "") + main
        yield text, "8 10" if first == "A" else "10 8", [], [first + "1_Stor", second + "1"]


def single_type():
    # The same prescan enables specialization of a single-implementor literal.
    text = SHAPES.split("func main()")[0] + """
func main() {
    var xs: [Shape] = [Sq(3, 1)]
    xs = []
    println("{xs.len()}")
}
"""
    return text, "0", [], []


def check(compiler, root, case, plain=None):
    text, output, columns, structs = case
    src = root / "main.iron"
    src.write_text(text, encoding="utf-8")
    cmd = [compiler, "build", src]
    log = subprocess.check_output(cmd + ["--emit-c", "-o", "out"], cwd=root,
                                  stderr=subprocess.STDOUT, text=True)
    code = (root / ".iron-build" / "out.c").read_text(encoding="utf-8")
    warnings = re.findall(r"for (\w+)\. Annotation honored\.", log)
    if sorted(warnings) != sorted(columns):
        raise AssertionError((text, warnings, columns, log))
    if log.count("warning[W0632]") != len(columns):
        raise AssertionError((text, columns, log))
    if columns:
        line = next(i for i, row in enumerate(text.splitlines(), 1) if "layout: soa" in row)
        if f"main.iron:{line}:" not in log or "layout: soa]" not in log:
            raise AssertionError((line, log))
    (root / ".iron-build" / "strict.c").unlink(missing_ok=True)
    strict = subprocess.run(cmd + ["--warnings-as-errors", "--emit-c", "-o", "strict"],
                            cwd=root, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    if bool(strict.returncode) != bool(columns) or strict.stdout.count("warning[W0632]") != len(columns):
        raise AssertionError((text, columns, strict.stdout))
    if columns and ("treated as" not in strict.stdout or (root / ".iron-build" / "strict.c").exists()):
        raise AssertionError(strict.stdout)
    if plain and f"IRON_LIST_IMPL(Iron_{plain}, Iron_{plain})" not in code:
        raise AssertionError((text, "missing specialized list", plain))
    for name in columns:
        if f"/* SoA layout for {name} */" not in code:
            raise AssertionError((text, "missing columns", name))
    for name in structs:
        member = name.split("_")[0].lower() + "_items"
        if f"Iron_{name} *{member};" not in code:
            raise AssertionError((text, "missing struct", name))
    binary = root / "run.exe"
    subprocess.run(cmd + ["-o", binary], cwd=root, check=True)
    actual = subprocess.check_output([binary], cwd=root, text=True).strip()
    if actual != output:
        raise AssertionError((text, output, actual))


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        for program in (*shapes(), *collisions()):
            check(Path(sys.argv[1]).resolve(), Path(tmp), program)
        check(Path(sys.argv[1]).resolve(), Path(tmp), single_type(), plain="Sq")
