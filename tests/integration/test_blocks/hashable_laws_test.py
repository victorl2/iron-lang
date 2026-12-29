#!/usr/bin/env python3
"""Testing.check_hashable (#3340), through `ironc test`.

    hashable_laws_test.py IRONC

Each test of hashable_laws.iron passes, or fails with the law and the sample
indices below, in every mode of the borrow checker; and a program built with
its tests left out has nothing of the check. Prints "hashable_laws_test OK".
"""
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
IRONC = str(Path(sys.argv[1]).resolve())
LAW = "assertion failed: Hashable law broken: "
EXPECTED = {
    "built-in keys": None,
    "key passes": None,
    "a set finds an equivalent key": None,
    "a set misses the key whose hash differs": None,
    "unequal keys may share a hash": None,
    "keys of several types": None,
    "generated keys": None,
    "fails: hash": LAW + "equal keys have equal hashes: samples[0] equals samples[2], "
                         "their hashes are 31 and 32",
    "fails: reflexivity": LAW + "reflexivity: samples[1] does not equal itself",
    "fails: symmetry": LAW + "symmetry: samples[0].equals(samples[2]) is true, "
                             "samples[2].equals(samples[0]) is false",
    "fails: transitivity": LAW + "transitivity: samples[0] equals samples[1] and samples[1] "
                                 "equals samples[2], but samples[0] does not equal samples[2]",
    "fails: another type": LAW + "symmetry: samples[0].equals(samples[1]) is false, "
                                 "samples[1].equals(samples[0]) is true",
    "fails: no samples": "assertion failed: Testing.check_hashable needs at least one sample key",
}
failures = []


def run(*args, cwd):
    p = subprocess.run(args, cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    return p.returncode, p.stdout.decode("utf-8", "replace").replace("\r\n", "\n")


def check(what, ok, out):
    if not ok:
        failures.append(what)
        print(f"FAIL {what}\n{out}")


work = Path(tempfile.mkdtemp(prefix="iron_laws_"))
try:
    shutil.copy(HERE / "hashable_laws.iron", work / "laws.iron")
    for expr, code in (("Int.hash()", "E0202"), ("true.equals(Bool)", "E0202"),
                       ("true.hash(1)", "E0216"), ("true.equals()", "E0216"),
                       ('"x".equals(1)', "E0217")):
        (work / "bad.iron").write_text("func main() { val x = " + expr + " }\n", encoding="utf-8")
        rc, out = run(IRONC, "check", "bad.iron", cwd=work)
        check(expr, rc != 0 and code in out, out)

    for mode in ("off", "on", "strict"):
        rc, out = run(IRONC, "test", "laws.iron", f"--borrow-check={mode}", cwd=work)
        got = dict(re.findall(r"^test (.*) \.\.\. (ok|FAILED)", out, re.M))
        check(f"{mode}: the tests that ran", rc == 1 and set(got) == set(EXPECTED), out)
        for name, message in EXPECTED.items():
            if message is None:
                check(f"{mode}: {name}", got.get(name) == "ok", out)
            else:
                check(f"{mode}: {name}", f"test {name} ... FAILED\n    {message}\n" in out, out)

    source = (work / "laws.iron").read_text(encoding="utf-8")
    (work / "app.iron").write_text(
        source + '\nfunc main() {\n    println("{Key(1, 0).hash()}")\n}\n', encoding="utf-8")
    rc, out = run(IRONC, "build", "--emit-c", "app.iron", cwd=work)
    c = work / ".iron-build" / "app.c"
    check("the C of a program without its tests", rc == 0 and c.is_file(), out)
    if c.is_file():
        text = c.read_text(encoding="utf-8")
        check("nothing of the check in it",
              "check_hashable" not in text and "law broken" not in text, "")
finally:
    shutil.rmtree(work, ignore_errors=True)

if failures:
    sys.exit(f"{len(failures)} failed: {', '.join(failures)}")
print("hashable_laws_test OK")
