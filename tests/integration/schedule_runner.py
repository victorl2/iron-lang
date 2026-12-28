#!/usr/bin/env python3
"""iron test --schedules=N and --schedule=SEED (#3259): each test runs under
the seeds 1 to N, the first that fails it is named, and that seed fails it
again. docs/dev/schedules.md, manual 10.2.2.

Usage: schedule_runner.py IRONC IRON
"""
import os
import pathlib
import re
import subprocess
import sys
import tempfile

ironc, iron = (str(pathlib.Path(a).resolve()) for a in sys.argv[1:3])
failures = []


def check(what, ok, detail=""):
    if not ok:
        failures.append(what)
        print(f"FAIL {what}\n{detail}")


def run(*args, cwd=None):
    env = dict(os.environ, IRON_OFFLINE="1")
    env.pop("IRON_SCHEDULE", None)
    p = subprocess.run(args, env=env, cwd=cwd, capture_output=True, text=True,
                       errors="replace", timeout=900)
    return p.returncode, p.stdout + p.stderr


TESTS = """
import time

var total = 0
func bump() { total = total + 1 }

test "lost update" {
    val t = spawn("t") {
        for i in range(5) { bump() }
        return 0
    }
    for i in range(5) { bump() }
    await t
    assert_eq(total, 10)
}

test "locked update" {
    val m = Mutex(0)
    val t = spawn("t") {
        for i in range(5) {
            val g = m.lock()
            g.set(g.get() + 1)
        }
        return 0
    }
    for i in range(5) {
        val g = m.lock()
        g.set(g.get() + 1)
    }
    await t
    assert_eq(m.lock().get(), 10)
}

test "sleeps an hour" {
    Time.sleep(3600000)
}

test "always fails" {
    assert_eq(1, 2)
}
"""

PROGRAM = """
func main() {
    val a = Mutex(0)
    val b = Mutex(0)
    val t = spawn("second") {
        val gb = b.lock()
        val ga = a.lock()
        ga.set(gb.get())
        return 0
    }
    if true {
        val ga = a.lock()
        val gb = b.lock()
        gb.set(ga.get())
    }
    await t
}
"""

with tempfile.TemporaryDirectory() as work:
    root = pathlib.Path(work)
    (root / "t.iron").write_text(TESTS)

    rc, out = run(ironc, "test", "t.iron", "--schedules=40", cwd=root)
    m = re.search(r"test lost update \.\.\. FAILED \(schedule (\d+)\)", out)
    check("a lost update is found in 40 schedules", rc == 1 and m, out)
    check("a correct test passes every schedule", "test locked update ... ok (40 schedules)" in out, out)
    check("a sleep takes no time", "test sleeps an hour ... ok (40 schedules)" in out, out)
    check("a test that always fails does so under the first",
          "test always fails ... FAILED (schedule 1)" in out, out)
    check("the counts are of tests", "2 passed, 2 failed" in out, out)
    if m:
        seed = m.group(1)
        check("how to run it again", f"--schedule={seed}\n" in out, out)
        first = run(ironc, "test", "t.iron", "lost", f"--schedule={seed}", cwd=root)
        again = run(ironc, "test", "t.iron", "lost", f"--schedule={seed}", cwd=root)
        check("the seed fails it again", first[0] == 1
              and f"test lost update ... FAILED (schedule {seed})" in first[1], first[1])
        check("in the same way", first == again, first[1] + again[1])

    rc, out = run(ironc, "test", "t.iron", "locked", cwd=root)
    check("nothing changes without the options", rc == 0 and "test locked update ... ok\n" in out, out)

    for bad in ("--schedules=0", "--schedules=x", "--schedules=", "--schedule=-1"):
        rc, out = run(ironc, "test", "t.iron", bad, cwd=root)
        check(f"{bad} is refused", rc == 1 and "error: --schedule" in out, out)
    rc, out = run(ironc, "test", "--schedules", "3", "t.iron", "locked", cwd=root)
    check("the value as an argument of its own", rc == 0 and "test locked update ... ok (3 schedules)" in out, out)
    rc, out = run(ironc, "test", "t.iron", "--schedule", cwd=root)
    check("an option without its value", rc == 1 and "error: --schedule requires a value" in out, out)
    rc, out = run(ironc, "test", "t.iron", "--schedules=2", "--schedule=1", cwd=root)
    check("one of the two", rc == 1 and "not both" in out, out)

    # A package: its test blocks, and a program of tests/ with its own main.
    pkg = root / "pkg"
    (pkg / "src").mkdir(parents=True)
    (pkg / "tests").mkdir()
    (pkg / "iron.toml").write_text('[package]\nname = "pkg"\nversion = "0.1.0"\n')
    (pkg / "src" / "main.iron").write_text(TESTS + '\nfunc main() { println("hi") }\n')
    (pkg / "tests" / "test_order.iron").write_text(PROGRAM)
    rc, out = run(iron, "test", "--schedules=40", cwd=pkg)
    check("a package's test blocks", rc != 0
          and re.search(r"test lost update \.\.\. FAILED \(schedule \d+\)", out)
          and "test locked update ... ok (40 schedules)" in out, out)
    m = re.search(r"\[FAIL\]\S* test_order\.iron \(exit code -?\d+\) \(schedule (\d+)\)", out)
    check("a package's test program", m and "every task waits and none can go on" in out, out)
    if m:
        rc, out = run(iron, "test", f"--schedule={m.group(1)}", "locked", cwd=pkg)
        check("one schedule of a package", rc != 0
              and "test locked update ... ok\n" in out
              and f"(schedule {m.group(1)})" in out, out)
    rc, out = run(iron, "test", "--schedules", "3", "locked", cwd=pkg)
    check("a package, with the value as an argument of its own",
          "test locked update ... ok (3 schedules)" in out and "lost update" not in out, out)
    rc, out = run(iron, "test", "--schedules", cwd=pkg)
    check("a package, without the value", rc == 1 and "error: --schedules requires a value" in out, out)

if failures:
    sys.exit(f"schedule_runner: {len(failures)} failures")
print("schedule_runner OK")
