"""An import serves every file of the package, but not the prelude (#1988)."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile


def check(source, unused=(), error=False):
    path.write_text(source)
    p = subprocess.run([sys.argv[1], "check", path], text=True, capture_output=True)
    assert p.returncode == int(error), (source, p.stderr)
    assert p.stderr.count("[W0611]") == len(unused), (source, p.stderr)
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

    # A check of the files that changed knows what the others use: an import
    # whose only use is in a file that did not change is no reason to check
    # the whole package (check_ifaces.h, which Windows does not have).
    if os.name != "nt":
        files = {
            "a": "import json\n\npub func one() -> Int { return 1 }\n",
            "b": 'pub func known(x: String) -> Bool { return Json.parse(x).is_ok() }\n',
            "c": 'pub func rest() { println("a file with nothing of the module in it") }\n',
        }
        env = dict(os.environ, IRON_BORROW_CACHE_MIN_FUNCS="0", IRON_CHECK_IFACES_TRACE="1")
        env.pop("IRON_CHECK_IFACES", None)

        def package(**change):
            files.update(change)
            (root / "all.iron").write_text("".join(
                '// @file: "src/%s.iron" @line: 1 @lines: %d\n%s\n' % (n, t.count("\n") + 1, t)
                for n, t in files.items()))
            p = subprocess.run([sys.argv[1], "check", "--packed-source", "--borrow-check=on",
                                "--borrow-cache-dir=" + str(root / "kept"), "all.iron"],
                               cwd=root, env=env, text=True, capture_output=True)
            assert p.returncode == 0, p.stderr
            return p.stderr

        said = package()
        assert "check-ifaces: kept" in said and "W0611" not in said, said
        said = package(a="import json\n\npub func one() -> Int { return 2 }\n")
        assert "nothing to report" in said and "whole program" not in said, said
        # What another version of the format kept is not read.
        kept = root / "kept" / "ifaces-v1.bin"
        old = kept.read_bytes()
        assert old[:8] == b"IRIFACE4", old[:8]
        kept.write_bytes(b"IRIFACE3" + old[8:])
        said = package(a="import json\n\npub func one() -> Int { return 3 }\n")
        assert "no interfaces are kept" in said and "W0611" not in said, said
        # The last use goes from another file: reported, and by each check after.
        for body in ("true", "false"):
            said = package(b="pub func known(x: String) -> Bool { return %s }\n" % body)
            assert said.count("unused import 'json'") == 1, said
        said = package(b='pub func known(x: String) -> Bool { return Json.parse(x).is_err() }\n')
        assert "W0611" not in said, said
