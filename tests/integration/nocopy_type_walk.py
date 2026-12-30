"""Build a graph with two paths to each layer below it (#3148)."""
import pathlib
import subprocess
import sys
import tempfile


def program(depth):
    yield """object L0 {
    var n: Int
    init(i: Int) { self.n = i }
}"""
    for i in range(1, depth + 1):
        yield f"""object L{i} {{
    var a: L{i-1}
    var b: [L{i-1}]
    init(i: Int) {{
        self.a = L{i-1}(i)
        self.b = []
    }}
}}"""
    yield f"""var xs: [L{depth}] = [L{depth}(1)]
func main() {{
    for x in xs {{ println("round") }}
}}"""


with tempfile.TemporaryDirectory() as tmp:
    source = pathlib.Path(tmp) / "nested.iron"
    source.write_text("\n".join(program(34)) + "\n", encoding="utf-8")
    # The for loop asks what a kept value holds during lowering.
    for args in (["check"], ["build", "--emit-c"]):
        subprocess.run([sys.argv[1], *args, str(source)], check=True,
                       stdout=subprocess.DEVNULL, timeout=45)
