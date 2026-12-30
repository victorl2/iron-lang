"""An import serves every file of the package, but not the prelude (#1988)."""
from pathlib import Path
import subprocess
import sys
import tempfile


def check(source, unused=(), error=False):
    path.write_text(source)
    p = subprocess.run([sys.argv[1], "check", path], text=True, capture_output=True)
    assert p.returncode == int(error), (source, p.stderr)
    assert p.stderr.count("W0611") == len(unused), (source, p.stderr)
    for name in unused:
        assert f"unused import '{name}'" in p.stderr, p.stderr


with tempfile.TemporaryDirectory() as d:
    root = Path(d)
    path = root / "test.iron"
    check('import math\nfunc main() { println("no math used") }\n', ["math"])
    check('import math\nimport io\n-- Math.floor\nfunc main() { println("IO") }\n', ["math", "io"])
    check('import math\nfunc main() { println("{Math.sqrt(4.0)}") }\n')
    check('import math\nfunc main() { val Math = 1\n println("{Math}") }\n', ["math"])
    check('import math\nfunc f(x: [RandomStream]) {}\nfunc main() {}\n')
    check('import time\nfunc f(g: func(Timer) -> Void) {}\nfunc main() {}\n')
    check('import io\nfunc main() { val x: FileInfo? = null\n println("{x == null}") }\n')
    check('import websocket\nimport http\nfunc main() { val x: WebSocketMessage? = null }\n', ["http"])
    for decl in ("func f[T: NetPollable](t: T) {}",
                 "object Group[T: NetPollable] { val t: T }",
                 "enum Group[T: NetPollable] { Has(T), None }",
                 "object Group { func g[T: NetPollable](t: T) {} }"):
        check("import net\n" + decl + "\nfunc main() {}\n")
    check("import json\nfunc f[T: JsonEncodable](t: T) {}\nfunc main() {}\n")
    check("import csv\nfunc f[T: CsvSink](t: T) {}\nfunc main() {}\n")
    # DbRow comes from sqlite_sql.iron, not the module's first file.
    check("import sqlite\nobject Trade impl DbRow { val n: Int }\nfunc main() {}\n")
    check("import sqlite\nfunc f(t: DbRow) {}\nfunc main() {}\n")
    check('import math as m\nfunc main() {}\n', error=True)
    check('import nowhere\nfunc main() {}\n', error=True)

    (root / "src").mkdir()
    (root / "iron.toml").write_text('[package]\nname = "demo"\nversion = "0.1.0"\n')
    (root / "src/imports.iron").write_text("import math\nimport time\n")
    (root / "src/main.iron").write_text('func main() { println("{Math.sqrt(4.0)}") }\n')
    p = subprocess.run([sys.argv[2], "check"], cwd=root, text=True, capture_output=True)
    assert p.returncode == 0 and "unused import 'math'" not in p.stderr, p.stderr
    assert "unused import 'time'" in p.stderr, p.stderr
