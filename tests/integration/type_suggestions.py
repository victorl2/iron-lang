"""Names in type positions suggest only types (#1552)."""
from pathlib import Path
import subprocess
import sys
import tempfile


HEADER = """interface Shape { readonly func area() -> Int }
object Square { val size: Int }
enum Color { Red, Blue }
func Shap() -> Int { return 1 }
val Squaree = 5
"""
with tempfile.TemporaryDirectory() as d:
    path = Path(d) / "types.iron"
    for source, typo, candidate in [
        ("func h(x: Shap) -> Int { return 1 }", "Shap", "Shape"),
        ("func h(x: Squar) {}", "Squar", "Square"),
        ("func h(x: [Colr]) {}", "Colr", "Color"),
        ("func h() -> Strng { return \"\" }", "Strng", "String"),
        ("func h(x: Intt) {}", "Intt", "Int"),
        ("object A impl Shap { val x: Int }", "Shap", "Shape"),
        ("func h[T: Shap](x: T) {}", "Shap", "Shape"),
        ("func RareThing() {}\nfunc h(x: RareThng) {}", "RareThng", None),
        ("val Counted = 3\nfunc h(x: Countd) {}", "Countd", None),
    ]:
        path.write_text(HEADER + source + "\nfunc main() {}\n")
        r = subprocess.run([sys.argv[1], "check", path], capture_output=True, text=True)
        assert r.returncode == 1 and f"error[E0202]: unknown type '{typo}'" in r.stderr, (source, r.stderr)
        if candidate:
            assert f"did you mean '{candidate}'?" in r.stderr, (source, r.stderr)
        else:
            assert "did you mean" not in r.stderr, (source, r.stderr)
