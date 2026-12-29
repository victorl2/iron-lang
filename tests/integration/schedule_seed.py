#!/usr/bin/env python3
"""IRON_SCHEDULE=<seed>: tasks run in an order chosen by a seed (#3259).

The same seed gives the same run and other seeds other ones, time is
virtual, a deadlock is reported, a rare lost update is found within a few
seeds, and the thread sanitizer still sees a race and sees none where there
is none. docs/dev/schedules.md.

Usage: schedule_seed.py IRONC
"""
import os
import pathlib
import re
import subprocess
import sys
import tempfile

ironc = str(pathlib.Path(sys.argv[1]).resolve())
failures = []
LINUX = sys.platform.startswith("linux")


def check(what, ok, detail=""):
    if not ok:
        failures.append(what)
        print(f"FAIL {what}\n{detail}")


def build(name, source, cflags=""):
    pathlib.Path(f"{name}.iron").write_text(source)
    env = dict(os.environ, IRON_CFLAGS=cflags)
    # (PLAIN has a data race on purpose: E0380 where the checker is on)
    mode = ["--borrow-check=off"] if source is PLAIN else []
    p = subprocess.run([ironc, "build", *mode, f"{name}.iron", "-o", name], env=env,
                       capture_output=True, text=True, errors="replace")
    if p.returncode != 0:
        print(p.stdout + p.stderr)
        sys.exit(f"FAIL: {name} does not build")


def run(name, seed=None, **more):
    env = dict(os.environ, IRON_SCHEDULE_TRACE="1", **more)
    env.pop("IRON_SCHEDULE", None)
    if seed is not None:
        env["IRON_SCHEDULE"] = str(seed)
    return subprocess.run([f"./{name}"], env=env, capture_output=True, text=True,
                          errors="replace", timeout=300)


# Every kind of switch point, and an order the program shows.
MIXED = """
import time
import atomic

func main() {
    val ch = Channel[Int](2)
    val gate = RWLock(1)
    val hits = AtomicInt.new(0)
    val a = spawn("a") {
        for i in range(5) { ch.send(i) }
        return 0
    }
    val b = spawn("b") {
        for i in range(5) { ch.send(100 + i) }
        return 0
    }
    var order = ""
    for i in range(10) {
        val x: Int = ch.recv()
        order = "{order} {x}"
    }
    await a
    await b
    val m = Mutex(0)
    for i in range(8) parallel {
        hits.add(gate.read().get())
        val g = m.lock()
        val v: Int = g.get()
        g.set(v * 3 + i)
    }
    val jobs = Pool("jobs", 2)
    val c = spawn("c", jobs) { return hits.get() }
    val got = await c
    val g = m.lock()
    println("{order} {g.get()} {got}")
}
"""

SLEEP = """
import time

func main() {
    val t0 = Time.now_ms()
    val late = spawn("late") {
        Time.sleep(3600000)
        println("late")
        return 0
    }
    Time.sleep(1800000)
    println("early")
    await late
    val passed = Time.now_ms() - t0
    println("{passed >= 3600000 and passed < 3600100}")
    while Time.now_ms() - t0 < 3600200 {}
    println("{Time.unix_ms() / 1000}")
}
"""

DEADLOCK = """
func main() {
    val a = Mutex(0)
    val b = Mutex(0)
    val t = spawn("second") {
        val gb = b.lock()
        val ga = a.lock()
        ga.set(gb.get() + 1)
        return 0
    }
    if true {
        val ga = a.lock()
        val gb = b.lock()
        gb.set(ga.get() + 1)
    }
    await t
    println("done")
}
"""

STUCK = """
func main() {
    val ch = Channel[Int](1)
    val t = spawn("reader") {
        val x: Int = ch.recv()
        return x
    }
    val r = await t
    println("{r}")
}
"""

# Two atomic operations where one was needed.
LOST = """
import atomic

func main() {
    val n = AtomicInt.new(0)
    val t = spawn("t") {
        val v = n.get()
        n.set(v + 1)
        return 0
    }
    val v = n.get()
    n.set(v + 1)
    await t
    println("{n.get()}")
}
"""

# A plain read and a plain write, reached through a function.
PLAIN = """
var total = 0

func bump() { total = total + 1 }

func main() {
    val t = spawn("t") {
        for i in range(5) { bump() }
        return 0
    }
    for i in range(5) { bump() }
    await t
    println("{total}")
}
"""

SOCKET = """
import net

func main() {
    match Net.udp_bind("127.0.0.1", 0) {
        Result.Ok(s) -> {
            match UdpSocket.recvfrom(s, 16, 1000) {
                Result.Ok(p) -> { println("packet") }
                Result.Err(e) -> { println("nothing") }
            }
        }
        Result.Err(e) -> { println("no socket") }
    }
}
"""

POLLER = """import net

func main() {
    match Net.poller() {
        Result.Ok(poller) -> {
            println("{poller.wait(0).is_ok()}")
            poller.wait(5000).is_ok()
            println("waited")
        }
        Result.Err(e) -> { println("no poller") }
    }
}
"""

IGNORE = pathlib.Path(__file__).resolve().parents[2] / "src/runtime/schedule_ignore.txt"
LOADS = f"-O0 -fsanitize-coverage=func,trace-loads,trace-stores -fsanitize-coverage-ignorelist={IGNORE}"


def mixed(name, repeats=True):
    orders = set()
    for seed in range(12):
        first, again = run(name, seed), run(name, seed)
        check(f"{name}: seed {seed} ends well", first.returncode == 0, first.stderr)
        if repeats:
            check(f"{name}: seed {seed} repeats",
                  (first.stdout, first.stderr) == (again.stdout, again.stderr),
                  first.stdout + first.stderr + again.stdout + again.stderr)
        check(f"{name}: seed {seed} is traced", f"schedule {seed}: " in first.stderr, first.stderr)
        got = first.stdout.split()
        check(f"{name}: seed {seed} loses nothing",
              sorted(got[:10], key=int) == [str(i) for i in (0, 1, 2, 3, 4, 100, 101, 102, 103, 104)]
              and got[11] == "8", first.stdout)
        orders.add(first.stdout)
    check(f"{name}: seeds differ", len(orders) >= 4, str(orders))


def first_seed(name, wrong, limit):
    for seed in range(limit):
        if wrong(run(name, seed)):
            return seed
    return None


with tempfile.TemporaryDirectory() as work:
    os.chdir(work)

    build("mixed", MIXED)
    mixed("mixed")
    build("mixed_loads", MIXED, LOADS)
    # Not on macOS: which freed block an allocation gets is not repeated there,
    # and with every load a switch point that changes the run (schedules.md).
    mixed("mixed_loads", repeats=LINUX)
    # How threads park where there is no futex (macOS).
    build("mixed_cond", MIXED, "-DIRON_SCHED_PARK_COND")
    mixed("mixed_cond")
    check("parking does not change the schedule",
          run("mixed", 3).stderr == run("mixed_cond", 3).stderr)
    p = run("mixed")
    check("no schedule without the variable", p.returncode == 0 and p.stderr == "", p.stderr)

    build("sleep", SLEEP)
    for seed in range(4):
        p = run("sleep", seed)
        check(f"virtual time, seed {seed}",
              p.stdout == "early\nlate\ntrue\n1767229200\n", p.stdout + p.stderr)

    build("deadlock", DEADLOCK)
    seen = {}
    for seed in range(20):
        p = run("deadlock", seed)
        seen.setdefault("done" if p.stdout == "done\n" else "stopped", p)
    check("some seeds deadlock and some do not", len(seen) == 2, str(seen))
    if "stopped" in seen:
        err = seen["stopped"].stderr
        check("the deadlock is explained",
              re.search(r"every task waits and none can go on \(IRON_SCHEDULE=\d+\)", err)
              and "main waits for a lock held by second" in err
              and "second waits for a lock held by main" in err, err)
    build("stuck", STUCK)
    p = run("stuck", 1)
    check("a receive nobody answers is explained",
          p.returncode != 0 and "reader waits for an item in an empty channel (recv)" in p.stderr
          and "main waits for a task it awaits" in p.stderr, p.stderr)

    build("lost", LOST)
    seed = first_seed("lost", lambda p: p.stdout == "1\n", 20)
    check("a lost update between two atomics is found in 20 seeds", seed is not None)
    build("plain", PLAIN, LOADS)
    seed = first_seed("plain", lambda p: p.stdout != "10\n", 40)
    check("a lost update between a load and a store is found in 40 seeds", seed is not None)
    if seed is not None and LINUX:
        check("and found again", run("plain", seed).stdout == run("plain", seed).stdout)

    build("socket", SOCKET)
    p = run("socket", 1)
    check("a wait for a socket is refused",
          p.returncode != 0 and "this program waits for a socket" in p.stderr
          or p.stdout == "no socket\n", p.stdout + p.stderr)
    build("poller", POLLER)
    p = run("poller", 1)
    check("a look at many sockets is allowed and a wait refused",
          p.returncode != 0 and p.stdout == "false\n" and "this program waits for a socket" in p.stderr
          or p.stdout == "no poller\n", p.stdout + p.stderr)

    for bad in ("x", "-1", "1x", "18446744073709551616"):
        p = run("lost", bad)
        check(f"seed {bad} is refused", p.returncode == 2 and "IRON_SCHEDULE is a whole number"
              in p.stderr, p.stderr)

    # The thread sanitizer: a race is a report, a correct program is none.
    tsan = "-fsanitize=thread -g -O1"
    options = {"TSAN_OPTIONS": "exitcode=0 atexit_sleep_ms=0"}
    report = "WARNING: ThreadSanitizer: data race"
    # On macOS it sees the condition variables threads park on, so it takes
    # threads that ran in turn for ordered (schedules.md).
    if LINUX:
        build("plain_tsan", PLAIN, tsan)
    if LINUX and report in run("plain_tsan", **options).stderr:
        hits = sum(report in run("plain_tsan", s, **options).stderr for s in range(10))
        check("the sanitizer reports a race under a schedule", hits >= 8, f"{hits} of 10 seeds")
        build("mixed_tsan", MIXED, tsan)
        for seed in range(6):
            p = run("mixed_tsan", seed, **options)
            check(f"the sanitizer is quiet on a correct program, seed {seed}",
                  p.returncode == 0 and "ThreadSanitizer" not in p.stderr, p.stderr)
    else:
        print("(no thread sanitizer here: that part is skipped)")

if failures:
    sys.exit(f"schedule_seed: {len(failures)} failures")
print("schedule_seed OK")
