"""Neither the element nor a map key or value can be rebound (#1984)."""
from pathlib import Path
import subprocess
import sys
import tempfile


with tempfile.TemporaryDirectory() as d:
    path = Path(d) / "loop.iron"
    for setup, loop, name, value in [
        ("val xs = [1, 2]", "x in xs", "x", "5"),
        ("val xs: [Int; 2] = [1, 2]", "x in xs", "x", "5"),
        ("var xs: [Int; <=3] = [1]", "x in xs", "x", "5"),
        ("val xs: shared [Int] = shared [1]", "x in xs", "x", "5"),
        ("", "i in range(3)", "i", "2"),
        ("", "i in range(3) parallel", "i", "2"),
        ("", 'x in "abc"', "x", '"x"'),
        ("var m = Map[Int, Int]()", "(k, v) in m", "k", "5"),
        ("var m = Map[Int, Int]()", "(k, v) in m", "v", "5"),
        ("var s = Set[Int]()", "k in s", "k", "5"),
    ]:
        for op in ("=", "+="):
            path.write_text(f"func main() {{\n    {setup}\n    for {loop} {{ {name} {op} {value} }}\n}}\n")
            r = subprocess.run([sys.argv[1], "check", path], text=True, capture_output=True)
            assert r.returncode == 1 and f"error[E0203]: cannot assign to loop variable '{name}'" in r.stderr, (loop, op, r.stderr)
    path.write_text("""func main() {
    var i = 4
    for i in range(2) {
        var x = i
        x += 1
        println("{x}")
    }
    i += 1
    println("{i}")
}
""")
    exe = Path(d) / "loop"
    subprocess.run([sys.argv[1], "build", path, "-o", exe], check=True)
    assert subprocess.check_output([exe], text=True) == "1\n2\n5\n"
