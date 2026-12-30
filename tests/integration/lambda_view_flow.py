"""Repeated calls of a local lambda under a live view (#2583)."""

from pathlib import Path
import subprocess
import sys
import tempfile


def chain(depth, calls, invoke):
    body = ["val a0 = func() { f() }"]
    for i in range(depth):
        step = calls.replace("prev", f"a{i}")
        body.append(f"val a{i+1} = func() {{\n{step}\n}}")
    if invoke:
        body.append(f"a{depth}()")
    return """
var g: [Int] = [1, 2]
func run(h: func() -> Void) { h() }
func relay(v: View[Int], f: func() -> Void) {
""" + "\n".join(body) + """
    println("{v.len()}")
}
func change() {}
func main() { relay(g.view(), change) }
"""


def programs():
    yield "bound", chain(28, "prev()\nprev()", False), None
    yield "alias", chain(26, "val again = prev\nprev()\nagain()", True), None
    yield "given", chain(5, "run(prev)\nrun(prev)", True), None

    for before, after in [(False, True), (True, False), (True, True)]:
        yield f"live_{before}_{after}", f"""
var g: [String] = ["a", "b"]
func add() {{ g.push("c") }}
func main() {{
    val grow = func() {{ add() }}
    grow()
    val v = g.view()
    {'println(v[0])' if before else ''}
    grow()
    {'println(v[0])' if after else ''}
}}
""", "E0377" if after else None


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        for name, source, error in programs():
            path = Path(tmp) / (name + ".iron")
            path.write_text(source)
            result = subprocess.run([sys.argv[1], "check", str(path)], capture_output=True, text=True)
            if result.returncode != int(bool(error)) or (error and error not in result.stderr):
                sys.exit(f"{name}: status {result.returncode}\n{result.stdout}{result.stderr}")
