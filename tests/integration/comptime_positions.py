"""A comptime expression is evaluated wherever it occurs (#1700, #3625)."""

from pathlib import Path
import subprocess
import sys
import tempfile


BAD = """\
func bad(s: String) -> Int { return s.len() }
enum E { A(Int), B }
interface Shape { func area() -> Int }
object Circle impl Shape {
    var r: Int
    init(r: Int) { self.r = r }
    func area() -> Int { return self.r }
}
func pick(n: Int) -> Shape { return Circle(n) }
func main() {
    var xs = [1, 2, 3, 4]
    xs[0] = 0
    val a = Arena(4096)
    BODY
}
"""


def check_positions(compiler, root):
    path = root / "probe.iron"
    failures = []
    for body in (
        'println("{X}")',
        'val _ = xs[X..]',
        'val _ = "abcdefg"[0..X]',
        'val _ = pick(X) is Circle',
        'val _ = E.A(X)',
        'in a { val _ = X }',
        'xs[X] = 1',
    ):
        path.write_text(BAD.replace("BODY", body.replace("X", 'comptime bad("abc")')))
        r = subprocess.run([compiler, "check", path], cwd=root, text=True,
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        if r.returncode != 1 or r.stdout.count("error[E0231]") != 1:
            failures.append(f"{body}: exit {r.returncode}\n{r.stdout}")
    if failures:
        raise AssertionError("\n".join(failures))


def check_embedded(compiler, root):
    path = root / "fold.iron"
    data = root / "words.txt"
    data.write_text("before")
    path.write_text('''\
func f(n: Int) -> Int {
    var x = 0
    for i in range(n) { x += i }
    return x
}
func main() {
    println("{comptime f(4)} {comptime read_file("words.txt")}")
    val y = comptime f(5)
    println("{y}")
}
''')
    exe = root / "fold.exe"
    subprocess.run([compiler, "build", path, "-o", exe], cwd=root, check=True)
    data.write_text("after")
    output = subprocess.check_output([exe], cwd=root, text=True)
    if output != "6 before\n10\n":
        raise AssertionError(output)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as directory:
        ironc = Path(sys.argv[1]).resolve()
        check_positions(ironc, Path(directory))
        check_embedded(ironc, Path(directory))
