#!/usr/bin/env python3
"""A close that races with those that send, receive and wait (#3611, manual 7.2).

Every item that went in comes out once, whoever closes and when; everybody
who waits goes on; what `send_or_stop` answers is what happened. Run as it
is, under the thread sanitizer, and under schedules chosen by a seed
(docs/dev/schedules.md), where the same seed must print the same. The
fixture v4/regressions/channel_close runs under valgrind and the thread
sanitizer too.

Usage: channel_close.py IRONC TESTS_DIR
"""
import os
import pathlib
import shutil
import subprocess
import sys
import tempfile

ironc = str(pathlib.Path(sys.argv[1]).resolve())
fixture = pathlib.Path(sys.argv[2]).resolve() / "integration/v4/regressions/channel_close"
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


def run(name, seed=None, wrapper=()):
    env = dict(os.environ)
    env.pop("IRON_SCHEDULE", None)
    if seed is not None:
        env["IRON_SCHEDULE"] = str(seed)
    try:
        return subprocess.run([*wrapper, f"./{name}"], env=env, capture_output=True, text=True,
                              errors="replace", timeout=LIMIT)
    except subprocess.TimeoutExpired:
        return None


def quiet(what, p, out=None):
    ok = p is not None and p.returncode == 0 and "WRONG" not in p.stdout \
        and "ThreadSanitizer" not in p.stderr and (out is None or p.stdout == out)
    check(what, ok, "over the time limit" if p is None else
          f"exit {p.returncode}\n{p.stdout[-3000:]}{p.stderr[-6000:]}")


# Each round prints nothing when all is well. `ROUNDS` is replaced.
RACES = """
object Item {
    val from: Int
    val n: Int
    val text: String
}

object Seen {
    val count: Int
    val sum: Int
}

func make(from: Int, n: Int) -> Item { return Item(from, n, "item {from} {n}") }

func say(ok: Bool, what: String) {
    if not ok { println("WRONG: {what}") }
}

-- Reads to the end; the items of one sender come in its order.
func read_all(ch: Channel[Item]) -> Seen {
    var last = fill(3, 0)
    var count = 0
    var sum = 0
    while true {
        val item = ch.next()
        if item == null { break }
        say(item.n > last[item.from], "the items of a sender in another order")
        say(item.text == "item {item.from} {item.n}", "an item came out broken")
        last[item.from] = item.n
        count += 1
        sum += item.n
    }
    say(ch.next() == null, "an item after the end")
    return Seen(count, sum)
}

-- Until the channel is closed: how much went in.
func send_until_closed(ch: Channel[Item], from: Int) -> Seen {
    var count = 0
    var sum = 0
    while count < 50 and ch.send_or_stop(make(from, count + 1)) {
        count += 1
        sum += count
    }
    return Seen(count, sum)
}

-- Closed when nobody sends any more: readers that wait are all let go.
func to_the_end(round: Int) -> Int {
    val ch = Channel[Item](1 + round % 3)
    var readers: [Task[Seen]] = []
    for i in range(3) {
        val r = spawn("reader") { return read_all(ch) }
        readers.push(r.take())
    }
    val a = spawn("a") { for i in range(5) { ch.send(make(0, i + 1)) } }
    val b = spawn("b") { for i in range(5) { ch.send(make(1, i + 1)) } }
    await a
    await b
    ch.close()
    var count = 0
    var sum = 0
    while readers.len() > 0 {
        val s = await readers.pop()
        count += s.count
        sum += s.sum
    }
    say(count == 10 and sum == 30, "to_the_end: {count} items, sum {sum}")
    return count
}

-- Closed while two tasks send and two receive.
func in_the_middle(round: Int) -> Int {
    val ch = Channel[Item](1 + round % 2)
    val a = spawn("a") { return send_until_closed(ch, 0) }
    val b = spawn("b") { return send_until_closed(ch, 1) }
    val r = spawn("r") { return read_all(ch) }
    val s = spawn("s") { return read_all(ch) }
    val closer = spawn("closer") {
        for i in range(round % 4) { if Tasks.cancelled() { println("WRONG: asked") } }
        ch.close()
        ch.close()
    }
    val sent = await a
    val sent2 = await b
    await closer
    val got = await r
    val got2 = await s
    say(sent.count + sent2.count == got.count + got2.count and
        sent.sum + sent2.sum == got.sum + got2.sum,
        "in_the_middle: {sent.count} and {sent2.count} sent, {got.count} and {got2.count} received")
    return got.count
}

-- A request to stop and a close at the same time. What nobody took is
-- still there.
func with_a_request(round: Int) -> Int {
    val ch = Channel[Item](2)
    val g = TaskGroup()
    val a = spawn("a", g) { return send_until_closed(ch, 2) }
    val r = spawn("r", g) {
        var sum = 0
        while true {
            val item = ch.recv_or_stop()
            if item == null { return sum }
            sum += item.n
        }
        return sum
    }
    val closer = spawn("closer") { ch.close() }
    if round % 2 == 0 { g.cancel() }
    val sent = await a
    var sum = await r
    await closer
    sum += read_all(ch).sum
    say(sent.sum == sum, "with_a_request: {sent.sum} sent, {sum} received")
    return sent.count
}

func main() {
    var n = 0
    for i in range(ROUNDS) { n += to_the_end(i) + in_the_middle(i) * 1000 + with_a_request(i) }
    println("sum {n}")
}
"""

HANGS = """
func main() {
    val ch = Channel[Int](1)
    val t = spawn("reader") { return ch.next() == null }
    println("{await t}")
}
"""

with tempfile.TemporaryDirectory() as work:
    os.chdir(work)

    build("races", RACES.replace("ROUNDS", "300"), "", "--borrow-check=strict")
    quiet("races", run("races"))

    build("few", RACES.replace("ROUNDS", "4"))
    sums = set()
    for seed in range(200):
        p = run("few", seed)
        quiet(f"races under schedule {seed}", p)
        if p is None or p.returncode != 0:
            break
        sums.add(p.stdout)
        if seed % 20 == 0:
            again = run("few", seed)
            check(f"schedule {seed} repeats", again is not None and again.stdout == p.stdout)
    check("the seeds reach different ends", len(sums) > 5, str(sums))

    build("hangs", HANGS)
    p = run("hangs", 1)
    check("a schedule names the wait", p is not None and p.returncode != 0 and
          "reader waits for an item in an empty channel (next)" in p.stderr,
          p.stderr if p else "over the time limit")

    source = fixture.with_suffix(".iron").read_text()
    expected = fixture.with_suffix(".expected").read_text()
    memcheck = "no valgrind"
    if shutil.which("valgrind"):
        for name, text, out in (("fixture", source, expected), ("few", None, None)):
            if text:
                build(name, text)
            quiet(f"{name} under valgrind",
                  run(name, wrapper=("valgrind", "-q", "--fair-sched=yes", "--leak-check=full",
                                     "--show-leak-kinds=definite,indirect", "--error-exitcode=77")), out)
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
        build("fixture_tsan", source, tsan)
        quiet("fixture under the thread sanitizer", run("fixture_tsan"), expected)
        sanitizer = "thread sanitizer clean"
    else:
        sanitizer = "no thread sanitizer"

if failures:
    sys.exit(f"channel_close: {len(failures)} failures")
print(f"channel_close OK ({memcheck}, {sanitizer})")
