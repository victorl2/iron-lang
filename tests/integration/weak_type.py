"""A weak handle already has an empty value (#1669)."""
from pathlib import Path
import subprocess
import sys
import tempfile


def check(path, source, ok):
    path.write_text("object N { val id: Int }\n" + source)
    r = subprocess.run([sys.argv[1], "check", path], text=True, capture_output=True)
    if ok:
        assert r.returncode == 0, r.stderr
    else:
        assert r.returncode == 1 and r.stderr.count("error[E0297]") == 1, (source, r.stderr)
        assert "weak null" in r.stderr, r.stderr


with tempfile.TemporaryDirectory() as d:
    path = Path(d) / "weak.iron"
    for body in [
        "func f(a: weak N?) -> Bool { return a == null }\n"
        'func main() { val n = shared N(1)\n println("{f(n.weak())}") }',
        "func main() { var a: weak N? = null }",
        "object Link { var next: weak N? }\nfunc main() {}",
        "func empty() -> weak N? { return null }\nfunc main() {}",
        "func main() { var a: [weak N?] = [] }",
        "func main() { var m = Map[String, weak N?]() }",
        "func main() { var m = Map[String, [weak N?]]() }",
        "func main() { var a: weak [Int]? = null }",
    ]:
        check(path, body, False)
    check(path, """func main() {
    val n = shared N(1)
    var w: weak N = weak null
    w = n.weak()
    val s: shared N? = w.shared()
    var xs: [weak N]? = [w]
}""", True)
