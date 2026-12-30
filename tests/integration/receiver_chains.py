"""A receiver is checked once per link, including across shared list rewrites."""

from pathlib import Path
import subprocess
import sys
import tempfile


def programs():
    slices = ".slice(0, 2)" * 64
    yield "views", f"""
object Row {{
    var items: [Int]
    init(i: Int) {{ self.items = [i] }}
}}
var gs = [Row(1), Row(2)]
func main() {{
    val m = gs.view_mut()
    m{slices}[0].items = [3]
    val xs = [1, 2, 3]
    val v = xs.view(){slices}
    println("{{v[0]}}")
}}
"""
    depth = 33
    yield "indexes", f"""
func main() {{
    val xs = {'[' * depth}3{']' * depth}
    for i in range(1) parallel {{
        println("{{i}} {{xs{'[0]' * depth}}}")
    }}
}}
"""
    levels = "".join(f"object N{i} {{ val x: [N{i - 1}] }}\n"
                     for i in range(1, depth + 1))
    yield "fields", f"""
object N0 {{ val a: [Int; 2] }}
{levels}
func read(root: N{depth}) {{
    for s in root{'.x[0]' * depth}.a {{ println("{{s}}") }}
}}
func main() {{}}
"""
    yield "shared", """
object Rows { val xs: shared [Int] }
func rows() -> Rows { return Rows(shared [1, 2, 3]) }
func main() {
    val r = [rows()]
    for i in r[0].xs {
        println("{i} {r[0].xs.len()} {len(r[0].xs)} {r[0].xs[0]}")
    }
}
"""


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        for name, source in programs():
            path = Path(tmp) / (name + ".iron")
            path.write_text(source)
            subprocess.run([sys.argv[1], "check", str(path)], check=True)
