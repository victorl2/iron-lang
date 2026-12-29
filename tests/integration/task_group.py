#!/usr/bin/env python3
"""TaskGroup and tasks that are asked to stop (#3348, manual 7.6).

1. A request that races with the end of a task, many times over: an answer
   says what the task did, nothing is running afterwards, and no message is
   lost or doubled. Run as it is, under the thread sanitizer, and under
   schedules chosen by a seed (docs/dev/schedules.md), where the same seed
   must print the same.
2. What nobody reads is freed: under valgrind, with the programs of
   v4/regressions/task_group_* beside.
3. A panic ends the program at once, in the task that opened a group and in
   a task of it. Misuse stops with a message: a task of another group, and
   the same task twice.
4. A task in a plain `recv` is waited for. A schedule names that wait.

Usage: task_group.py IRONC TESTS_DIR
"""
import os
import pathlib
import shutil
import subprocess
import sys
import tempfile

ironc = str(pathlib.Path(sys.argv[1]).resolve())
fixtures = pathlib.Path(sys.argv[2]).resolve() / "integration/v4/regressions"
LIMIT = 900
failures = []


def check(what, ok, detail=""):
    if not ok:
        failures.append(what)
        print(f"FAIL {what}\n{detail}", flush=True)


def build(name, source, cflags="", *flags):
    pathlib.Path(f"{name}.iron").write_text(source)
    p = subprocess.run([ironc, "build", f"{name}.iron", "-o", name, *flags],
                       env=dict(os.environ, IRON_CFLAGS=cflags),
                       capture_output=True, text=True, errors="replace")
    if p.returncode != 0:
        print(p.stdout + p.stderr)
        sys.exit(f"FAIL: {name} does not build")


def run(name, seed=None, wrapper=(), limit=LIMIT, **more):
    env = dict(os.environ, **more)
    env.pop("IRON_SCHEDULE", None)
    if seed is not None:
        env["IRON_SCHEDULE"] = str(seed)
    try:
        return subprocess.run([*wrapper, f"./{name}"], env=env, capture_output=True, text=True,
                              errors="replace", timeout=limit)
    except subprocess.TimeoutExpired:
        return None


# Each round prints nothing when all is well. `ROUNDS` is replaced.
RACES = """
import atomic
import time

enum Fault { Cancelled, Late }

val sent = AtomicInt.new(0)
val running = AtomicInt.new(0)

-- An order that may or may not see the request before it is sent.
func order(id: Int) -> Result[Int, Fault] {
    running.add(1)
    defer running.add(-1)
    if Tasks.cancelled() { return Result.Err(Fault.Cancelled) }
    sent.add(1)
    return Result.Ok(id)
}

func filled(rs: [Result[Int, Fault]]) -> Int {
    var n = 0
    for r in rs { if r.is_ok() { n += 1 } }
    return n
}

func say(ok: Bool, what: String) {
    if not ok { println("WRONG: {what}") }
}

-- The answers tell how many were sent, and nothing runs any more.
func settled(what: String, ok: Int) {
    say(running.get() == 0, "{what}: a task is still running")
    say(sent.swap(0) == ok, "{what}: an order was sent and its answer is not Ok")
}

func cancels(round: Int) -> Int {
    val g = TaskGroup()
    val a = spawn("a", g) { return order(1) }
    val b = spawn("b", g) { return order(2) }
    if round % 2 == 0 { Time.sleep(0) }
    g.cancel()
    val ok = filled([await a, await b])
    settled("cancel", ok)
    return ok
}

func limits(round: Int) -> Int {
    val g = TaskGroup()
    val a = spawn("a", g) {
        Time.sleep(round % 3)
        return order(1)
    }
    val ok = filled([g.await_within(1, a)])
    settled("await_within", ok)
    return ok
}

func alls(round: Int) -> Int {
    val g = TaskGroup()
    val a = spawn("a", g) { return order(1) }
    val b = spawn("b", g) {
        val r: Result[Int, Fault] = Result.Err(Fault.Late)
        return r
    }
    val c = spawn("c", g) { return order(3) }
    val rs = g.all([a.take(), b.take(), c.take()])
    say(rs[1].is_err(), "all: the order of the answers")
    val ok = filled(rs)
    settled("all", ok)
    return ok
}

func races(round: Int) -> Int {
    val g = TaskGroup()
    val a = spawn("a", g) { return order(1) }
    val b = spawn("b", g) { return order(2) }
    val rs = g.race([a.take(), b.take()])
    -- nobody was asked before the first one finished
    say(rs[0].is_ok(), "race: the winner was asked to stop")
    val ok = filled(rs)
    settled("race", ok)
    return ok
}

-- Every number is received once or still in the channel, and what
-- `send_or_stop` says is what happened.
func messages(round: Int) -> Int {
    val ch = Channel[Int](2)
    val g = TaskGroup()
    val tx = spawn("tx", g) {
        var n = 0
        while ch.send_or_stop(n + 1) { n += 1 if n == 200 { break } }
        return n
    }
    val rx = spawn("rx", g) {
        var last = 0
        while last < 200 {
            val m = ch.recv_or_stop()
            if m == null { break }
            say(m == last + 1, "a message lost or doubled")
            last = m
        }
        return last
    }
    if round % 2 == 0 { Time.sleep(0) }
    g.cancel()
    val n = await tx
    var last = await rx
    while last < n {
        val m = ch.recv()
        say(m == last + 1, "a message lost or doubled after the end")
        last = m
    }
    return n
}

-- The request goes down while the groups below open and close.
func nested(round: Int) -> Int {
    val g = TaskGroup()
    val t = spawn("outer", g) {
        var n = 0
        for i in range(3) {
            val inner = TaskGroup()
            val a = spawn("a", inner) { return order(1) }
            val b = spawn("b", inner) {
                while not Tasks.cancelled() { Time.sleep(3600000) }
                return order(2)
            }
            val r = inner.race([a.take(), b.take()])
            n += filled(r)
        }
        return n
    }
    if round % 2 == 0 { Time.sleep(0) }
    g.cancel()
    val ok = await t
    settled("nested", ok)
    return ok
}

func main() {
    var ok = 0
    for i in range(ROUNDS) {
        ok += cancels(i) + limits(i) + alls(i) + races(i) + messages(i) + nested(i)
    }
    val shown = Tasks.cancelled()
    println("done {shown}")
    println("sum {ok}")
}
"""

UNREAD = """
import time

func text(n: Int) -> String { return "answer {n} ".repeat(5) }
func maybe(n: Int) -> Result[String, String] {
    if n % 2 == 0 { return Result.Err(text(n)) }
    return Result.Ok(text(n))
}

func leaves(n: Int) -> Int {
    val g = TaskGroup()
    spawn("no handle", g) { return text(n) }
    val h = spawn("handle", g) { return text(n) }
    val _ = spawn("dropped", g) { return maybe(n) }
    val list = [start(g, 1), start(g, 2)]
    val _ = g.await_within(3600000, start(g, 3))
    val _ = g.await_within(0, start(g, 4))
    val _ = g.all([start(g, 5), start(g, 6), start(g, 7)])
    val _ = g.race([start(g, 8), start(g, 9), start(g, 10)])
    val ch = Channel[String](1)
    ch.send(text(1))
    val s = spawn("sends", g) { return ch.send_or_stop(text(2)) }
    val gave_up = not g.await_within(1, s)
    if n > 0 and gave_up { return 1 }
    g.cancel()
    return 2
}

func start(g: TaskGroup, n: Int) -> Task[Result[String, String]] {
    val t = spawn("work", g) {
        if n > 3 { Time.sleep(3600000 * (n % 2)) }
        return maybe(n)
    }
    return t.take()
}

func main() {
    val everywhere = [TaskGroup(), TaskGroup()]
    spawn("in a list", everywhere[1]) { return text(1) }
    println("{leaves(1)} {leaves(0)}")
}
"""

PANIC = """
import atomic

val turns = AtomicInt.new(0)
func pick(xs: [Int], i: Int) -> Int { return xs[i] }

func main() {
    val g = TaskGroup()
    spawn("forever", g) { while true { turns.add(1) } }
    while turns.get() == 0 {
    }
    WHERE
    println("not reached")
}
"""

OTHER = """
func main() {
    val g = TaskGroup()
    val other = TaskGroup()
    val t = spawn("mine", other) { return 1 }
    println("{g.await_within(1000, t)}")
}
"""

NO_GROUP = """
func main() {
    val g = TaskGroup()
    val t = spawn("alone") { return 1 }
    val both = g.all([t.take()])
    println("{both.len()}")
}
"""

RECV = """
import io

func main() {
    val ch = Channel[Int](1)
    val g = TaskGroup()
    val t = spawn("reader", g) { return ch.recv() }
    g.cancel()
    val _ = IO.write_stderr("asked\\n")
    println("{await t}")
}
"""


def quiet(what, p, out=None):
    ok = p is not None and p.returncode == 0 and "WRONG" not in p.stdout \
        and "ThreadSanitizer" not in p.stderr and (out is None or p.stdout == out)
    check(what, ok, "over the time limit" if p is None else
          f"exit {p.returncode}\n{p.stdout[-3000:]}{p.stderr[-6000:]}")


def stops(name, source, message):
    build(name, source)
    p = run(name)
    check(f"{name} stops", p is not None and p.returncode != 0 and message in p.stderr
          and "not reached" not in p.stdout,
          "over the time limit" if p is None else f"exit {p.returncode}\n{p.stdout}{p.stderr}")


with tempfile.TemporaryDirectory() as work:
    os.chdir(work)

    build("races", RACES.replace("ROUNDS", "300"), "", "--borrow-check=strict")
    quiet("races", run("races"))

    build("few", RACES.replace("ROUNDS", "2"))
    sums = set()
    for seed in range(150):
        p = run("few", seed)
        quiet(f"races under schedule {seed}", p)
        if p is None or p.returncode != 0:
            break
        sums.add(p.stdout)
        if seed % 15 == 0:
            again = run("few", seed)
            check(f"schedule {seed} repeats", again is not None and again.stdout == p.stdout)
    check("the seeds reach different ends", len(sums) > 5, str(sums))

    stops("panic_here", PANIC.replace("WHERE", 'println("{pick([1], 1)}")'), "index out of bounds")
    stops("panic_task", PANIC.replace(
        "WHERE", 'val t = spawn("bad", g) { return pick([1], 1) }\n    println("{await t}")'),
        "index out of bounds")
    stops("other_group", OTHER, "TaskGroup.await_within")
    stops("no_group", NO_GROUP, "TaskGroup.all")

    build("recv", RECV)
    for limit in (3, 30, 240):
        with open("recv.err", "w+") as err:
            child = subprocess.Popen(["./recv"], stdout=subprocess.PIPE, stderr=err)
            try:
                child.wait(limit)
                check("a plain recv is waited for", False, "the program ended")
                break
            except subprocess.TimeoutExpired:
                child.kill()
                child.wait()
            err.seek(0)
            if "asked" in err.read():
                break
    p = run("recv", 1)
    check("a schedule names the wait", p is not None and p.returncode != 0 and
          "reader waits for an item in an empty channel (recv)" in p.stderr,
          p.stderr if p else "over the time limit")

    programs = {f.stem: f.read_text() for f in sorted(fixtures.glob("task_group_*.iron"))}
    check("the fixtures are there", len(programs) >= 3)
    expected = {name: (fixtures / f"{name}.expected").read_text() for name in programs}
    programs["unread"], expected["unread"] = UNREAD, "1 2\n"

    memcheck = "no valgrind"
    if shutil.which("valgrind"):
        for name, source in programs.items():
            build(name, source)
            p = run(name, wrapper=("valgrind", "-q", "--fair-sched=yes", "--leak-check=full",
                                   "--show-leak-kinds=definite,indirect", "--error-exitcode=77"))
            quiet(f"{name} under valgrind", p, expected[name])
        memcheck = "valgrind clean"

    tsan = "-fsanitize=thread -g -O1"
    pathlib.Path("probe.iron").write_text('func main() { println("ok") }\n')
    probe = subprocess.run([ironc, "build", "probe.iron", "-o", "probe"], capture_output=True,
                           env=dict(os.environ, IRON_CFLAGS=tsan))
    if probe.returncode == 0 and (p := run("probe")) and p.stdout == "ok\n":
        build("races_tsan", RACES.replace("ROUNDS", "60"), tsan)
        quiet("races under the thread sanitizer", run("races_tsan"))
        build("few_tsan", RACES.replace("ROUNDS", "2"), tsan)
        for seed in range(10):
            quiet(f"races under the thread sanitizer, schedule {seed}", run("few_tsan", seed))
        for name, source in programs.items():
            build(f"{name}_tsan", source, tsan)
            quiet(f"{name} under the thread sanitizer", run(f"{name}_tsan"), expected[name])
        sanitizer = "thread sanitizer clean"
    else:
        sanitizer = "no thread sanitizer"

if failures:
    sys.exit(f"task_group: {len(failures)} failures")
print(f"task_group OK ({memcheck}, {sanitizer})")
