#!/usr/bin/env python3
"""IRON_TASKS=virtual: tasks as virtual threads (#3655, docs/dev/virtual-threads.md).

Each program runs with an OS thread for every task and with virtual threads,
and must do the same. On few carriers, so that tasks do change them: guards,
the random numbers of a task and the handles it waits for go with it; what
blocks in C or computes for long does not hold up the others, and a call that
is known to block does not even for a moment; what a task allocates counts for
the regions it has open itself; more tasks
than there can be threads wait at the same time; a C function that calls back
finds its own OS thread again; a stack that is used up says so. Then the same
programs under schedules chosen by a seed, where the same seed must do the
same, under the thread sanitizer, the address sanitizer and valgrind.

Usage: virtual_tasks.py IRONC TESTS_DIR [SEEDS]
"""
import os
import pathlib
import platform
import re
import shutil
import subprocess
import sys
import tempfile

ironc = str(pathlib.Path(sys.argv[1]).resolve())
tests = pathlib.Path(sys.argv[2]).resolve()
SEEDS = int(sys.argv[3]) if len(sys.argv) > 3 else 40
LIMIT = 600
failures = []


def check(what, ok, detail=""):
    if not ok:
        failures.append(what)
        print(f"FAIL {what}\n{detail[-3000:]}", flush=True)


def build(name, source, mode="virtual", cflags="", *flags):
    pathlib.Path(f"{name}.iron").write_text(source)
    p = subprocess.run([ironc, "build", *flags, f"{name}.iron", "-o", name], capture_output=True, text=True,
                       errors="replace", env=dict(os.environ, IRON_TASKS=mode, IRON_CFLAGS=cflags))
    return p.returncode == 0, p.stdout + p.stderr


def run(command, **more):
    env = dict(os.environ, **more)
    try:
        p = subprocess.run(command, env=env, capture_output=True, text=True, errors="replace", timeout=LIMIT)
        return p.returncode, p.stdout, p.stderr
    except subprocess.TimeoutExpired as e:
        return "timeout", str(e.stdout or ""), str(e.stderr or "")


# What a task holds goes with it from one carrier to the next.
KEPT = """
import time
import math
import atomic

func move_all(from: shared Mutex[Int], to: shared Mutex[Int], n: Int) {
    for i in range(n) {
        val a = from.lock()
        a.set(a.get() - 1)
        if i % 16 == 0 { Time.sleep_ns(20000) }
        val b = to.lock()
        b.set(b.get() + 1)
    }
}

func numbers(seed: Int, naps: Bool) -> Int {
    Math.seed(seed)
    var x = 0
    for i in range(200) {
        x = (x * 31 + Math.random_int(0, 1000)) % 1000003
        if naps and i % 20 == 0 { Time.sleep_ns(10000) }
    }
    return x
}

func tree(depth: Int) -> Int {
    if depth == 0 { return 1 }
    val left = spawn("left") { return tree(depth - 1) }
    val right = tree(depth - 1)
    return right + await left
}

func main() {
    val low = shared Mutex(1000)
    val high = shared Mutex(1000)
    var movers: [Task[Void]] = []
    for i in range(6) {
        val t = spawn("mover") { move_all(low, high, 50) }
        movers.push(t.take())
    }
    for i in range(6) { await movers[i] }
    if true {
        val a = low.lock()
        val b = high.lock()
        println("{a.get()} {b.get()}")
    }

    var expected: [Int] = []
    for i in range(8) { expected.push(numbers(i + 1, false)) }
    var draws: [Task[Int]] = []
    for i in range(8) {
        val seed = i + 1
        val t = spawn("draw") { return numbers(seed, true) }
        draws.push(t.take())
    }
    var same = 0
    for i in range(8) { if await draws[i] == expected[i] { same += 1 } }
    println("random {same}")

    println("tree {tree(7)}")

    val table = RWLock(0)
    val stop = AtomicInt.new(0)
    var readers: [Task[Int]] = []
    for i in range(4) {
        val t = spawn("reader") {
            var last = 0
            var bad = 0
            while stop.get() == 0 {
                val v = table.read().get()
                if v < last { bad += 1 }
                last = v
            }
            return bad
        }
        readers.push(t.take())
    }
    for i in range(100) {
        val w = table.write()
        w.set(w.get() + 1)
    }
    stop.set(1)
    var bad = 0
    for i in range(4) { bad += await readers[i] }
    println("read {bad} {table.read().get()}")

    val jobs = Pool("jobs", 2)
    val ch = Channel[Int](1)
    val from_pool = spawn("pooled", jobs) {
        for i in range(200) { ch.send(i) }
        return 0
    }
    var sum = 0
    for i in range(200) { sum += ch.recv() }
    await from_pool
    println("pool {sum}")
}
"""
KEPT_OUT = "700 1300\nrandom 8\ntree 128\nread 0 100\npool 19900\n"

# More tasks at the same time than a program may have threads.
MANY = """
func main() {
    val n = 6000
    val gate = Channel[Int](1)
    val done = Channel[Int](n)
    var tasks: [Task[Void]] = []
    for i in range(n) {
        val t = spawn("waits") {
            done.send(0)
            val x: Int = gate.recv()
            done.send(x)
        }
        tasks.push(t.take())
    }
    for i in range(n) { val started: Int = done.recv() }
    for i in range(n) { gate.send(i) }
    var sum = 0
    for i in range(n) { sum += done.recv() }
    for i in range(n) { await tasks[i] }
    println("{sum}")
}
"""

# Each call blocks its OS thread until 60 are there.
BLOCKED = """
extern func vtmeet(all: Int) -> Int

//iron:noborrow: the C function keeps only a count, under a lock of its own
func meet(all: Int) -> Int { return vtmeet(all) }

func main() {
    var tasks: [Task[Int]] = []
    for i in range(60) {
        val t = spawn("blocks") { return meet(60) }
        tasks.push(t.take())
    }
    var met = 0
    for i in range(60) { met += await tasks[i] }
    println("{met}")
}
"""

# Calls that sleep in C, again and again: the place is known after the first,
# and each later call gives its carrier's other work away at once.
SLEEPS = """
import atomic

extern func usleep(us: Int32) -> Int32

//iron:noborrow: it takes a number and keeps nothing
func block(us: Int32) { usleep(us) }

func main() {
    var tasks: [Task[Int]] = []
    val quick = AtomicInt.new(0)
    for i in range(24) {
        val t = spawn("sleeps") {
            for k in range(20) {
                block(2000)
                val other = spawn("quick") { quick.add(1) }
                await other
            }
            return 1
        }
        tasks.push(t.take())
    }
    var n = 0
    for i in range(24) { n += await tasks[i] }
    println("{n} {quick.get()}")
}
"""

# Tasks that compute until another one, started last, says that they may stop.
BUSY = """
import atomic

func main() {
    val go_on = AtomicInt.new(1)
    var tasks: [Task[Int]] = []
    for i in range(5) {
        val t = spawn("computes") {
            var n = 0
            while go_on.get() == 1 { n += 1 }
            return n
        }
        tasks.push(t.take())
    }
    val last = spawn("stops them") { go_on.set(0) }
    await last
    var some = 0
    for i in range(5) { some += await tasks[i] }
    println("stopped")
}
"""

OVERFLOW = """
func deeper(n: Int) -> Int {
    if n == 0 { return 0 }
    return deeper(n + 1) * 3 + deeper(n + 2)
}

func main() {
    val t = spawn("bottomless") { return deeper(1) }
    println("{await t}")
}
"""

PANICS = """
func main() {
    val xs = [1, 2, 3]
    val t = spawn("panics") {
        var i = 0
        while true { i += xs[i] + 1 }
        return i
    }
    println("{await t}")
}
"""

TWICE = """
func look(gate: shared RWLock[Int]) -> Int { return gate.read().get() }

func main() {
    val t = spawn("again") {
        val gate = shared RWLock(1)
        val w = gate.write()
        return look(gate) + w.get()
    }
    println("{await t}")
}
"""

PINNED = """
import time

extern func vtheldcall(handler: threadsafe func() -> Void) -> Int

//iron:noborrow: the C function calls the handler before it returns, and does not keep it
func held_call(handler: threadsafe func() -> Void) -> Int { return vtheldcall(handler) }

func main() {
    var bad = 0
    var tasks: [Task[Int]] = []
    for i in range(12) {
        val t = spawn("calls C") {
            var bad = 0
            for k in range(10) {
                val ch = shared Channel[Int](1)
                bad += held_call(func() {
                    Time.sleep_ns(100000)
                    val helper = spawn("helper") { ch.send(k) }
                    val got: Int = ch.recv()
                    await helper
                    if got != k { println("wrong") }
                })
            }
            return bad
        }
        tasks.push(t.take())
    }
    for i in range(12) { bad += await tasks[i] }
    println("bad {bad}")
}
"""

# Over at once: the carriers are still starting when the program ends. And
# tasks that block now and then, so that carriers are added, which end again.
SHORT = """
import time

extern func usleep(us: Int32) -> Int32

//iron:noborrow: it takes a number and keeps nothing
func block(us: Int32) { usleep(us) }

func tree(depth: Int) -> Int {
    if depth == 0 { return 1 }
    val left = spawn("left") { return tree(depth - 1) }
    val right = tree(depth - 1)
    return right + await left
}

func main(args: [String]) {
    var sum = tree(4)
    if args.len() > 0 {
        for round in range(40) {
            val t = spawn("blocks") { block(3000) }
            sum += tree(5) - 32
            await t
            Time.sleep(2)
        }
    }
    println("{sum}")
}
"""

# Tasks that read JSON share the string pages of the OS thread they are on.
READER = r"""
import json
import time

func word(task: Int, doc: Int, k: Int) -> String {
    return "a text of more than a few bytes {task * 1000003 + doc * 1009 + k} and its end"
}

func one(task: Int, docs: Int) -> Int {
    var bad = 0
    for doc in range(docs) {
        var text = "["
        for k in range(20) {
            if k > 0 { text = text + "," }
            text = text + "\"" + word(task, doc, k) + "\""
        }
        text = text + "]"
        var kept: [String] = []
        var r = JsonReader.parse(text).expect("the array is JSON")
        if not r.begin_array() { bad += 1000 }
        while r.next_item() {
            val s = r.string_or("none")
            if kept.len() % 7 == 3 { Time.sleep(0) }
            kept.push(s)
        }
        if doc % 5 == 0 { Time.sleep(1) }
        if kept.len() != 20 { bad += 1 }
        for k in range(kept.len()) {
            if kept[k] != word(task, doc, k) { bad += 1 }
        }
    }
    return bad
}

func main() {
    var tasks: [Task[Int]] = []
    for i in range(24) {
        val t = spawn("reads") { return one(i, 30) }
        tasks.push(t.take())
    }
    var bad = 0
    for i in range(24) { bad += await tasks[i] }
    println("bad {bad}")
}
"""

RACE = """
var total = 0

func bump() { total = total + 1 }

//iron:noborrow: a race on purpose, for the thread sanitizer to find
func main() {
    val t = spawn("t") {
        for i in range(500) { bump() }
        return 0
    }
    for i in range(500) { bump() }
    await t
    println("done")
}
"""


# The globals end: tasks of a `drop` block release objects a global still
# names, and the blocks of their parts wait.
ENDING = """
import time

object Part { var k: Int
    init(k: Int) { self.k = k }
    drop { Time.sleep_ns(20000 + self.k * 1000)
        val g = ended.lock()
        g.set(g.get() + self.k) } }
object Whole { var name: String
    var a: shared Part
    var b: shared Part
    init(k: Int) { self.name = "whole {k} with a name for the heap"
        self.a = shared Part(k)
        self.b = shared Part(100 + k) } }
object Last { var k: Int
    init() { self.k = 1 }
    drop { val n = let_all_go(24)
        val g = ended.lock()
        println("{n} let go, parts {g.get()}") } }
func let_all_go(n: Int) -> Int {
    if n == 0 { return 0 }
    val t = spawn("end") { return let_go(n - 1) }
    val others = let_all_go(n - 1)
    return others + await t
}
func let_go(i: Int) -> Int {
    val g = keep[i].lock()
    g.set([])
    return 1
}
val ended = Mutex[Int](0)
val keep = places()
val last = Last()
val named = wholes()
func places() -> [shared Mutex[[shared Whole]]] {
    var all: [shared Mutex[[shared Whole]]] = []
    for i in range(24) { all.push(shared Mutex[[shared Whole]]([])) }
    return all
}
func wholes() -> [shared Whole] {
    var all: [shared Whole] = []
    for i in range(24) { all.push(shared Whole(i)) }
    return all
}
func main() {
    for i in range(24) { put(i) }
    println("end")
}
func put(i: Int) {
    val g = keep[i].lock()
    g.set([named[i]])
}
"""

ENDING_OUT = "end\n24 let go, parts 2952\n"

# Regions of `iron test --allocations` that are open while their tasks wait.
COUNTED = """
import testing

func echo(ask: Channel[Int], answer: Channel[Int], rounds: Int) -> Int {
    for i in range(rounds) { answer.send(ask.recv()) }
    return 0
}

func passes(name: String, each: Int, ask: Channel[Int], answer: Channel[Int]) -> Int {
    var n = 0
    for i in range(4) {
        Region.begin(name)
        for k in range(each) {
            val one = fill(8, k)
            ask.send(one.len())
            n += answer.recv()
        }
        Region.end(name)
    }
    return n
}

test "regions of tasks" {
    val a = Channel[Int](1)
    val b = Channel[Int](1)
    val c = Channel[Int](1)
    val d = Channel[Int](1)
    val e = Channel[Int](1)
    val f = Channel[Int](1)
    val one = spawn("one") { return passes("two each", 2, a, b) }
    val two = spawn("two") { return passes("five each", 5, c, d) }
    val three = spawn("three") { return passes("nine each", 9, e, f) }
    val x = spawn("x") { return echo(a, b, 8) }
    val y = spawn("y") { return echo(c, d, 20) }
    val z = spawn("z") { return echo(e, f, 36) }
    assert((await one) == 64)
    assert((await two) == 160)
    assert((await three) == 288)
    val ends = (await x) + (await y) + (await z)
    assert(ends == 0)
}
"""


def counted():
    pathlib.Path("counted.iron").write_text(COUNTED)
    for mode, carriers in (("threads", "1"), ("virtual", "1"), ("virtual", "3")):
        code, out, err = run([ironc, "test", "--allocations", "counted.iron"], IRON_TASKS=mode, IRON_CARRIERS=carriers)
        found = re.findall(r'region "(\w+) each".*\n *heap +(\d+) allocations', out + err)
        check(f"allocations in open regions, {mode}, {carriers} carriers",
              code == 0 and sorted(found) == [("five", "15"), ("nine", "27"), ("two", "6")], out + err)


def in_both_modes():
    adapter = tests / "integration/virtual_tasks/pinned.c"
    tool = subprocess.run([ironc, "toolchain", "path"], capture_output=True, text=True).stdout.strip() + "/bin"
    subprocess.run([f"{tool}/clang", "-O2", "-I", str(tests.parent / "src"), "-c", str(adapter), "-o", "pinned.o"], check=True)
    subprocess.run([f"{tool}/llvm-ar", "rcs", "libpinned.a", "pinned.o"], check=True)
    programs = [("kept", KEPT, 0, KEPT_OUT, "", ()), ("many", MANY, 0, "17997000\n", "", ()),
                ("blocked", BLOCKED, 0, "60\n", "", ("-L.", "-lpinned")), ("busy", BUSY, 0, "stopped\n", "", ()),
                ("panics", PANICS, None, "", "out of", ()), ("twice", TWICE, None, "", "RWLock read", ()),
                ("pinned", PINNED, 0, "bad 0\n", "", ("-L.", "-lpinned")),
                ("ending", ENDING, 0, ENDING_OUT, "", ())]
    for name, source, code, out, err, flags in programs:
        ends = {}
        for mode in ("threads", "virtual"):
            for release in ((), ("--release",)):
                if mode == "threads" and (release or name == "many"):
                    continue
                exe = f"{name}_{mode}{'_r' if release else ''}"
                ok, log = build(exe, source, mode, "", *flags, *release)
                check(f"{exe} builds", ok, log)
                for carriers in ("1", "3", "16") if ok and mode == "virtual" else ("3",) if ok else ():
                    got = run([f"./{exe}"], IRON_CARRIERS=carriers)
                    what = f"{exe} on {carriers}"
                    if code is None:
                        check(what, got[0] not in (0, "timeout") and err in got[2], str(got))
                        ends[mode] = got[0]
                    else:
                        check(what, got[:2] == (code, out), str(got))
        if code is None:
            check(f"{name}: the same end in both modes", ends.get("threads") == ends.get("virtual"), str(ends))
    ok, log = build("overflow", OVERFLOW)
    check("overflow builds", ok, log)
    got = run(["./overflow"])
    check("a stack that is used up is named", got[0] == -11 and "the task 'bottomless' has used up its stack" in got[2], str(got))


def handed_over():
    ok, log = build("sleeps", SLEEPS)
    check("sleeps builds", ok, log)
    for carriers in ("1", "2", "16") if ok else ():
        code, out, err = run(["./sleeps"], IRON_CARRIERS=carriers, IRON_TASKS_STATS="1")
        calls = re.search(r"(\d+) calls handed over", err)
        check(f"calls that sleep are handed over, {carriers} carriers",
              (code, out) == (0, "24 480\n") and calls and int(calls[1]) >= 100, out + err)


def over_and_over():
    ok, log = build("short", SHORT, "virtual", "-DVT_IDLE_NS=300000")
    check("short builds", ok, log)
    for i in range(300 if ok else 0):
        got = run(["./short"], IRON_CARRIERS="16")
        check(f"short, run {i}", got == (0, "16\n", ""), str(got))
        if failures:
            return
    for carriers in ("1", "2", "4") if ok else ():
        got = run(["./short", "more"], IRON_CARRIERS=carriers)
        check(f"carriers come and go, {carriers} at first", got == (0, "16\n", ""), str(got))


def reads(under, flags):
    ok, log = build("reader", READER, "virtual", flags)
    check(f"reader builds, {under}", ok, log)
    for carriers in ("2", "8") if ok else ():
        got = run(["./reader"], IRON_CARRIERS=carriers)
        check(f"reader, {under}, {carriers} carriers", got == (0, "bad 0\n", ""), str(got))


SOCKETS_OUT = """echoes 2000 of 2000, true
large true
late timed out after 30
read closed
accepted true true
accept closed
dial refused
many: cancelled 200
poller 70 true
"""
SOCKETS_FEW = SOCKETS_OUT.replace("200\n", "200\nfew threads\n")


def sockets(under, flags, carriers, command=(), times=1):
    """What the program says does not depend on the mode. Only how many threads
    it takes does: 200 tasks that wait hold none in a virtual build."""
    source = (tests / "integration/virtual_tasks/sockets.iron").read_text()
    for mode in ("threads", "virtual") if not flags and not command else ("virtual",):
        exe = f"sockets_{mode}_{under.replace(' ', '_')}"
        ok, log = build(exe, source, mode, flags)
        check(f"{exe} builds", ok, log)
        for n in carriers if ok and mode == "virtual" else ("",) if ok else ():
            for i in range(times):
                port = 20000 + os.getpid() % 40 * 1000 + int(n or 0) * 10
                got = run([*command, f"./{exe}", str(port)], IRON_CARRIERS=n or "1")
                out = SOCKETS_FEW if mode == "virtual" else SOCKETS_OUT
                check(f"{exe} on {n}, run {i}", got == (0, out, ""), str(got))


FILES_OUT = """files 1240
names 30
answers 300
holds 200, late too late in pool, next 200
last 200, closed 8
served 303
"""


def files(under, flags, carriers, command=()):
    """Files, names and the shared connections of an HTTP client."""
    source = (tests / "integration/virtual_tasks/files.iron").read_text()
    for mode in ("threads", "virtual") if not flags and not command else ("virtual",):
        exe = f"files_{mode}_{under.replace(' ', '_')}"
        ok, log = build(exe, source, mode, flags)
        check(f"{exe} builds", ok, log)
        for n in carriers if ok and mode == "virtual" else ("1",) if ok else ():
            os.makedirs("some_files", exist_ok=True)
            got = run([*command, f"./{exe}", "some_files"], IRON_CARRIERS=n)
            check(f"{exe} on {n}", got == (0, FILES_OUT, ""), str(got))


# Tasks in each state, for the list that a debugger can ask for.
STATES = """
import time

extern func usleep(us: Int32) -> Int32
extern func raise(signal: Int32) -> Int32

//iron:noborrow: it takes a number and keeps nothing
func block(us: Int32) { usleep(us) }
//iron:noborrow: it takes a number and keeps nothing
func stop() { raise(5) }

func main() {
    val never = Channel[Int](1)
    var tasks: [Task[Void]] = []
    for i in range(3) {
        val t = spawn("receives") { val got = never.recv() }
        tasks.push(t.take())
    }
    val s = spawn("sleeper") { Time.sleep(600000) }
    val c = spawn("in C") { block(600000000) }
    while true {
        stop()
        Time.sleep(1)
    }
}
"""


def dumped():
    if not shutil.which("gdb"):
        return
    ok, log = build("states", STATES, "virtual", "-g")
    check("states builds", ok, log)
    # The registers of a task that waits are known only after the first answer.
    p = subprocess.Popen(["gdb", "-q", "-nx", "./states"], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                         stderr=subprocess.STDOUT, text=True, errors="replace",
                         env=dict(os.environ, IRON_CARRIERS="2", DEBUGINFOD_URLS=""))

    def tell(*commands):
        text = ""
        p.stdin.write("".join(c + "\n" for c in commands) + "echo \\n-- that was it\\n\n")
        p.stdin.flush()
        for line in p.stdout:
            text += line
            if line.startswith("-- that was it"):
                break
        return text

    # The program stops again and again: it is asked until each task has got
    # to where it stays.
    ready = "iron: 1 running, 0 ready, 4 waiting; 5 alive"
    text = tell("set pagination off", "set confirm off", "run", "call (void)iron_tasks_dump()")
    for i in range(10000):
        if ready in text or "iron: " not in text:
            break
        text = tell("continue", "call (void)iron_tasks_dump()")
    waits = re.findall(r"task \d+ 'receives' waits at 0x[0-9a-f]+  pc=(\S+) sp=(\S+) fp=(\S+)", text)
    if waits:
        pc, sp, fp = waits[0]
        text += tell(f"set $sp={sp}", f"set $rbp={fp}", f"set $pc={pc}", "bt")
    p.stdin.write("kill\nquit\n")
    p.stdin.close()
    p.wait()
    if "ptrace" in text and "iron: tasks" not in text:
        return                          # (not allowed here)
    check("a debugger lists the tasks that wait", len(waits) == 3, text)
    check("and the one that sleeps", re.search(r"'sleeper' sleeps  pc=0x", text), text)
    check("and the one in a call of C code", re.search(r"'in C' runs on the thread [1-9]\d*, in a call of C code", text), text)
    check("and counts them", ready in text, text)
    check("and shows where one waits", "vt_main" in text and "vt_entry" in text, text)
    if "-v" in sys.argv:
        print(text)


def switch():
    ok, log = build("odd", "func main() {}\n", "green")
    check("another value is refused", not ok and "'threads' (the default) or 'virtual'" in log, log)
    ok, log = build("odd", "func main() {}\n", "virtual", "", "--target=web")
    check("the web is refused", not ok and "Linux x86-64" in log, log)
    ok, log = build("plain", "func main() { val t = spawn(\"t\") { return 1 }\n println(\"{await t}\") }\n", "")
    got = run(["./plain"], IRON_TASKS_STATS="1")
    check("nothing of it without the switch", ok and got == (0, "1\n", ""), log + str(got))


def schedules():
    for seed in range(SEEDS):
        first = run(["./kept_virtual"], IRON_SCHEDULE=str(seed))
        check(f"kept, seed {seed}", first[:2] == (0, KEPT_OUT), str(first))
        if seed < 5:
            traces = [run(["./kept_virtual"], IRON_SCHEDULE=str(seed), IRON_SCHEDULE_TRACE="1") for _ in range(2)]
            check(f"seed {seed} does the same twice", traces[0] == traces[1])
        got = run(["./busy_virtual"], IRON_SCHEDULE=str(seed))
        check(f"busy, seed {seed}", got[:2] == (0, "stopped\n"), str(got))


def sanitized():
    tsan = "-fsanitize=thread -g -O1"
    ok, log = build("probe", RACE, "virtual", tsan)
    check("the race is not refused by the compiler", "error[E" not in log, log)
    seen = [run(["./probe"]) for _ in range(5)] if ok else []
    if not any("data race" in s[2] for s in seen):
        print("SKIP: no usable thread sanitizer")
        check("the thread sanitizer finds the race", not ok, str(seen[:1]))
    else:
        ok, log = build("kept_tsan", KEPT, "virtual", tsan)
        check("kept builds with the thread sanitizer", ok, log)
        for i in range(3):
            got = run(["./kept_tsan"], IRON_CARRIERS="4")
            check("kept has no race", got == (0, KEPT_OUT, ""), str(got))
        reads("the thread sanitizer", tsan)
        sockets("the thread sanitizer", tsan, ("2", "8"))
        files("the thread sanitizer", tsan, ("2", "8"))
    ok, log = build("kept_asan", KEPT, "virtual", "-fsanitize=address -g -O1")
    if ok:
        got = run(["./kept_asan"], IRON_CARRIERS="4")
        check("kept under the address sanitizer", got == (0, KEPT_OUT, ""), str(got))
        reads("the address sanitizer", "-fsanitize=address -g -O1")
        sockets("the address sanitizer", "-fsanitize=address -g -O1", ("4",))
        files("the address sanitizer", "-fsanitize=address -g -O1", ("4",))
    if shutil.which("valgrind"):
        got = run(["valgrind", "--quiet", "--error-exitcode=97", "--leak-check=full", "./kept_virtual"], IRON_CARRIERS="4")
        check("kept under valgrind", got == (0, KEPT_OUT, ""), str(got))
        sockets("valgrind", "", ("4",), ("valgrind", "--quiet", "--error-exitcode=97", "--leak-check=full"))
        files("valgrind", "", ("4",), ("valgrind", "--quiet", "--error-exitcode=97", "--leak-check=full"))
        got = run(["valgrind", "--quiet", "--error-exitcode=97", "--leak-check=full", "./ending_virtual"], IRON_CARRIERS="4")
        check("ending under valgrind", got == (0, ENDING_OUT, ""), str(got))


if platform.system() != "Linux" or platform.machine() != "x86_64":
    print("virtual_tasks OK (not on this platform)")
    sys.exit(0)
with tempfile.TemporaryDirectory(prefix="iron-virtual-tasks-") as work:
    os.chdir(work)
    in_both_modes()
    handed_over()
    counted()
    over_and_over()
    reads("as it is", "")
    sockets("as it is", "", ("1", "2", "16"), times=5)
    files("as it is", "", ("1", "2", "16"))
    dumped()
    switch()
    schedules()
    sanitized()
    os.chdir("/")
print("virtual_tasks FAILED" if failures else "virtual_tasks OK")
sys.exit(1 if failures else 0)
