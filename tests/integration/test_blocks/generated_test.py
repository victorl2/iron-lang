#!/usr/bin/env python3
"""Generated input for `test` blocks (#3262), through the commands.

    generated_test.py IRONC IRON

A test that fails for one generated value only is found by --fuzz, made
smaller and replayed from its token; every kind of value of Gen is made
smaller to the case expected; the default run is the same twice; what is not
a token, a count or a time is refused; `iron test` takes the same flags.
Prints "generated_test OK".
"""
import os
import re
import shutil
import signal
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
IRONC, IRON = (str(Path(p).resolve()) for p in sys.argv[1:3])
failures = []
# Smallest cases are compared below: no time limit on finding them.
os.environ["IRON_TEST_SHRINK_SECONDS"] = "3600"


def run(*args, cwd=None, env=None):
    p = subprocess.run(args, cwd=cwd, env={**os.environ, **(env or {})},
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    return p.returncode, p.stdout.decode("utf-8", "replace").replace("\r\n", "\n")


def check(what, ok, out=""):
    if not ok:
        failures.append(what)
        print(f"FAIL {what}\n{out}")


def report(out, name):
    """The lines a failed test printed under its name."""
    m = re.search(rf"^test {re.escape(name)} \.\.\. FAILED\n((?:    .*\n)*)", out, re.M)
    return m.group(1) if m else ""


def token(text):
    m = re.search(r"^    replay: .* --replay (\S+)$", text, re.M)
    return m.group(1) if m else ""


SHRINK = r'''
import testing

object Order {
    val id: Int
    val side: String
}

test "int" {
    val g = Gen()
    val x = g.int(-100, 100)
    assert(x > -10, "low")
}
test "list" {
    val g = Gen()
    val xs = g.list(0, 50, func(g: Gen) -> Int { return g.int(-1000, 1000) })
    for x in xs {
        assert(x < 700)
    }
}
test "index" {
    val g = Gen()
    val xs = [1, 2, 3, 4, 5]
    println("before the panic")
    println("{xs[g.int(1, 100)]}")
}
test "string" {
    val g = Gen()
    val s = g.string(0, 30)
    assert_eq(s.len(), s.byte_len())
}
test "bytes" {
    val g = Gen()
    assert(g.bytes(2, 30).byte_at(1) < 200)
}
test "float" {
    val g = Gen()
    assert(g.float(-10.0, 10.0) < 7.5)
}
test "objects" {
    val g = Gen()
    val orders = g.list(0, 10, func(g: Gen) -> Order {
        return Order(g.int(1, 1000000), g.pick(["buy", "sell"]))
    })
    var sells = 0
    for o in orders {
        if o.side == "sell" and o.id > 5000 {
            sells += 1
        }
    }
    assert(sells < 2)
}
test "nested" {
    val g = Gen()
    val rows = g.list(0, 10, func(g: Gen) -> [Bool] {
        return g.list(0, 5, func(g: Gen) -> Bool { return g.bool() })
    })
    var n = 0
    for row in rows {
        for b in row {
            if b {
                n += 1
            }
        }
    }
    assert(n < 3)
}
test "length first" {
    val g = Gen()
    var xs: [Int] = []
    for i in range(g.int(0, 20)) {
        xs.push(g.int(0, 9))
    }
    assert(not xs.contains(7))
}
test "every Int" {
    val g = Gen()
    assert(g.int(-9223372036854775807 - 1, 9223372036854775807) > -5000)
}
test "simplest" {
    val g = Gen()
    val s = "{g.int(3, 9)} {g.int(-9, -3)} {g.bool()} [{g.string(2, 9)}] {g.pick([8, 9])}"
    assert_eq(s, "")
}
test "ranges hold" {
    val g = Gen()
    val a = g.int(-3, 5)
    assert(a >= -3 and a <= 5)
    val b = g.float(0.25, 0.5)
    assert(b >= 0.25 and b <= 0.5)
    val n = g.string(2, 6).len()
    assert(n >= 2 and n <= 6)
    val m = g.bytes(0, 4).byte_len()
    assert(m <= 4)
    val k = len(g.list(1, 3, func(g: Gen) -> Int { return g.int(7, 7) }))
    assert(k >= 1 and k <= 3)
}
test "bad range" {
    val g = Gen()
    println("{g.int(9, 3)}")
}
test "task" {
    val g = Gen()
    println("{g.int(0, 3)}")
    val h = spawn("t") {
        println("{g.int(0, 3)}")
    }
    await h
}
'''

# The input and the message each of them ends with.
EXPECTED = {
    "int": ("int(-100, 100): -10", "low"),
    "list": ("list(0, 50):\nint(-1000, 1000): 700", "shrink.iron:18"),
    "index": ("int(1, 100): 5", "before the panic"),
    "string": ('string(0, 30): "\u00e9"', "expected 2, got 1"),
    "bytes": ('bytes(2, 30): "\\x00\\xc8"', "shrink.iron:34"),
    "float": ("float(-10, 10): 7.5", "shrink.iron:38"),
    "objects": ("list(0, 10):\nint(1, 1000000): 5001\npick: item 1 of 2\n"
                "int(1, 1000000): 5001\npick: item 1 of 2", "assertion failed"),
    "length first": ("int(0, 20): 1\nint(0, 9): 7", "assertion failed"),
    "every Int": ("int(-9223372036854775808, 9223372036854775807): -5000", "assertion failed"),
    "simplest": ('int(3, 9): 3\nint(-9, -3): -3\nbool: false\nstring(2, 9): "aa"\npick: item 0 of 2',
                 "got 3 -3 false [aa] 8"),
    "bad range": ("", "Gen.int with a max below its min"),
    "task": ("int(0, 3): 0", "a Gen was used by a task"),
}

work = Path(tempfile.mkdtemp(prefix="iron_generated_"))
try:
    one = str(HERE / "generated.iron")

    # The default run: 16 fixed seeds, none of which finds the one value.
    rc, out = run(IRONC, "test", one)
    check("default run", rc == 0 and "holds for every input ... ok (16 cases)" in out
          and "takes no input ... ok\n" in out and "3 passed, 0 failed" in out, out)

    # Found, made smaller, replayed.
    rc, out = run(IRONC, "test", one, "one value", "--fuzz", "100000")
    text = report(out, "one value fails")
    check("fuzz finds the value", rc == 1 and "int(0, 255): 201\n" in text
          and "expected 201, got 202" in text and "0 passed, 1 failed, 2 filtered out" in out, out)
    tok = token(text)
    first = run(IRONC, "test", one, "--replay", tok)
    check("replay", first[0] == 1 and "int(0, 255): 201\n" in first[1]
          and "expected 201, got 202" in first[1] and "0 passed, 1 failed" in first[1], first[1])
    check("replay is exact", run(IRONC, "test", one, f"--replay={tok}") == first)

    # A count is met; a time ends.
    rc, out = run(IRONC, "test", one, "holds", "--fuzz=40")
    check("fuzz count", rc == 0 and "holds for every input ... ok (56 cases)" in out, out)
    rc, out = run(IRONC, "test", one, "holds", "--fuzz", "1s")
    check("fuzz time", rc == 0 and re.search(r"ok \(\d+ cases\)", out), out)
    rc, out = run(IRONC, "test", one, "takes no", "--fuzz", "10")
    check("nothing to fuzz", rc == 0 and "nothing to fuzz" in out, out)

    # What is refused.
    for args, message in [
        (["--fuzz", "x"], "--fuzz takes a number of cases"),
        (["--fuzz", "0"], "--fuzz takes a number of cases"),
        (["--fuzz", "3d"], "--fuzz takes a number of cases"),
        (["--fuzz"], "--fuzz requires a value"),
        (["--replay", tok[:-1]], "is not a whole --replay token"),
        (["--replay", tok.replace(".t.", ".t.A")], "is not a whole --replay token"),
        (["--replay", tok, "--fuzz", "3"], "it takes no --fuzz"),
        (["one", "--replay", tok], "it takes no filter"),
    ]:
        rc, out = run(IRONC, "test", one, *args)
        check(f"refused: {args}", rc == 1 and message in out, out)

    # Every kind of value, and the same report twice.
    shrink = work / "shrink.iron"
    shrink.write_text(SHRINK, encoding="utf-8")
    rc, out = run(IRONC, "test", "shrink.iron", cwd=work)
    check("ranges hold", rc == 1 and "test ranges hold ... ok (16 cases)" in out, out)
    for name, (values, message) in EXPECTED.items():
        text = report(out, name)
        shown = "\n".join(l.strip() for l in text.splitlines() if l.startswith("      "))
        check(f"shrink {name}", shown.startswith(values) and message in text, text or out)
        check(f"token {name}", bool(token(text)), text)
    nested = report(out, "nested")
    check("shrink nested", nested.count("bool: true") == 3 and "false" not in nested, nested)
    rc, again = run(IRONC, "test", "shrink.iron", "list", cwd=work)
    check("the same report twice", rc == 1 and report(again, "list") == report(out, "list"), again)
    rc, js = run(IRONC, "test", "shrink.iron", "bad range", cwd=work, env={"IRON_PANIC_FORMAT": "json"})
    check("json panic", '{"panic":"test_input","message":"Gen.int with a max below its min"}' in js, js)

    # A token of a test that changed, and of one that is gone.
    tok = token(report(out, "length first"))
    shrink.write_text(SHRINK.replace("g.int(0, 20)", "g.int(0, 0)"), encoding="utf-8")
    rc, out2 = run(IRONC, "test", "shrink.iron", "--replay", tok, cwd=work)
    check("token of a changed test", rc == 0 and "this is not the same case" in out2.replace("\n    so ", " "), out2)
    shrink.write_text(SHRINK.replace('test "length first"', 'test "renamed"'), encoding="utf-8")
    rc, out2 = run(IRONC, "test", "shrink.iron", "--replay", tok, cwd=work)
    check("token of a renamed test", rc == 1 and "no test here has the name" in out2, out2)

    # Two tests of one name, a failure that does not come back, a Gen
    # outside a test.
    state = work / "seen"
    (work / "odd.iron").write_text(r'''
import testing
import io

func draw() -> Int {
    val g = Gen()
    return g.int(1, 9)
}

func main() {
    println("{draw()}")
}

test "twin" {
    assert(draw() > 0)
}
test "twin" {
    assert(draw() < 5)
}
test "once" {
    if draw() == 1 {
        val seen = IO.read_file("seen").is_ok()
        IO.write_file("seen", "x").expect("write")
        assert(seen)
    }
}
''', encoding="utf-8")
    rc, out = run(IRONC, "test", "odd.iron", cwd=work)
    check("twin", "test twin ... ok (16 cases)" in out and "int(1, 9): 5\n" in report(out, "twin"), out)
    rc, out2 = run(IRONC, "test", "odd.iron", "--replay", token(report(out, "twin")), cwd=work)
    check("replay of the second twin", rc == 1 and "int(1, 9): 5\n" in out2, out2)
    check("a failure that does not come back", "passed when it was run again" in report(out, "once"), out)
    rc, out = run(IRONC, "run", "odd.iron", cwd=work)
    check("a Gen outside a test", rc != 0 and "only inside a `test` block" in out, out)

    # Ctrl-C ends --fuzz with its report.
    if os.name == "posix":
        p = subprocess.Popen([IRONC, "test", one, "holds", "--fuzz", "1h"], stdout=subprocess.PIPE,
                             stderr=subprocess.STDOUT, start_new_session=True)
        head = p.stdout.readline()
        os.killpg(p.pid, signal.SIGINT)
        rest = p.communicate()[0].decode()
        check("interrupt", b"fuzzing 1 test" in head and p.returncode == 0 and "interrupted" in rest
              and "1 passed, 0 failed" in rest, rest)

    # A package, whose program is built without the tests.
    (work / "pkg/src").mkdir(parents=True)
    (work / "pkg/tests").mkdir()
    (work / "pkg/iron.toml").write_text('[package]\nname = "pkg"\nversion = "0.1.0"\n')
    (work / "pkg/src/main.iron").write_text(
        'import testing\n\nfunc half(x: Int) -> Int {\n    return x / 2\n}\n\n'
        'func main() {\n    println("half {half(8)}")\n}\n\n'
        'test "half" {\n    val g = Gen()\n    val x = g.int(0, 1000)\n    assert_eq(half(x) * 2, x)\n}\n')
    (work / "pkg/tests/test_whole.iron").write_text('func main() {\n    println("whole program")\n}\n')
    rc, out = run(IRON, "test", cwd=work / "pkg")
    text = report(out, "half")
    check("package", rc == 1 and "int(0, 1000): 1\n" in text and "replay: iron test --replay iron1." in text
          and "whole program" in out, out)
    rc, out = run(IRON, "test", "--replay", token(text), cwd=work / "pkg")
    check("package replay", rc == 1 and "int(0, 1000): 1\n" in out and "whole program" not in out, out)
    rc, out = run(IRON, "test", "nothing", "--fuzz", "5", cwd=work / "pkg")
    check("package filter and fuzz", rc == 0 and "no test matches the filter" in out, out)
    rc, out = run(IRON, "test", "--fuzz", cwd=work / "pkg")
    check("package --fuzz without a value", rc == 1 and "--fuzz requires a value" in out, out)
    rc, out = run(IRON, "run", cwd=work / "pkg")
    check("package run", rc == 0 and "half 4" in out, out)
finally:
    shutil.rmtree(work, ignore_errors=True)

if failures:
    sys.exit(f"{len(failures)} failed: {', '.join(failures)}")
print("generated_test OK")
