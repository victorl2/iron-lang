"""Expiry, delivery, close, ownership and the thread rule for recv_timeout (#1401)."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

compiler = str(Path(sys.argv[1]).resolve())

PROGRAM = """
import time

object Batch {
    val name: String
    val rows: [Int]
}

func number(x: Int?) -> Int {
    if x == null { return -1 }
    return x
}

func drain(ch: Channel[Batch]) -> Int {
    var sum = 0
    while true {
        val b = ch.recv_timeout(9223372036854775807)
        if b == null { break }
        assert(b.name == "batch {b.rows[0]}", "broken message")
        sum += b.rows[0]
    }
    return sum
}

func main() {
    val ch = Channel[Int](2)
    val start = Time.now_ms()
    val item: Int? = ch.recv_timeout(20)
    if item == null { println("timed out") }
    assert(Time.now_ms() - start >= 15, "did not wait")
    ch.send(11)
    ch.send(22)
    println("{number(ch.recv_timeout(0))} {number(ch.recv_timeout(-1))}")
    println("{ch.recv_timeout(0) == null} {ch.recv_timeout(-1) == null}")
    ch.send(33)
    ch.close()
    println("{number(ch.recv_timeout(50000))} {ch.recv_timeout(50000) == null}")

    val jobs = Channel[Batch](1)
    val left = spawn("left") { return drain(jobs) }
    val right = spawn("right") { return drain(jobs) }
    Time.sleep(5)
    for i in range(200) { jobs.send(Batch("batch {i}", [i])) }
    jobs.close()
    val a = await left
    val b = await right
    println("{a + b}")
}
"""
EXPECTED = "timed out\n11 22\ntrue true\n33 true\n19900\n"

# Taking a message synchronizes with its sender. A wait that could have
# timed out cannot by itself prove that the write precedes the read.
SIGNAL = """
object Cell {
    var v: Int
    init(v: Int) { self.v = v }
}
func main() {
    val done = Channel[Int](1)
    val c = shared Cell(0)
    val t = spawn("writer") {
        c.v = 30
        done.send(1)
        return 0
    }
    val got = done.recv_timeout(0)
    println("{c.v} {got == null}")
    await t
}
"""


def check(source, expected, mode):
    Path("check.iron").write_text(source)
    p = subprocess.run([compiler, "check", "check.iron", mode], capture_output=True, text=True)
    if p.returncode <= 0 or expected not in p.stderr:
        sys.exit(f"wanted {expected} in {mode} for {source}\n{p.stderr}")


with tempfile.TemporaryDirectory() as work:
    os.chdir(work)
    Path("timed.iron").write_text(PROGRAM)
    for borrow in ("off", "on", "strict"):
        flag = "--borrow-check=" + borrow
        subprocess.run([compiler, "build", "timed.iron", flag, "-o", "timed"], check=True)
        out = subprocess.check_output(["./timed"], text=True, timeout=60)
        if out != EXPECTED:
            sys.exit(f"{borrow} gave {out!r}")
        for elem, args, error in (("Int?", "5", "a timeout"), ("Int", "", "expects 1"),
                                  ("Int", "1, 2", "expects 1"), ("Int", "false", "expected 'Int'")):
            check(f"func main() {{ val ch = Channel[{elem}](1)\n val x = ch.recv_timeout({args}) }}",
                  error, flag)
        if borrow != "off":
            check(SIGNAL, "E0379", flag)
    # With the checker off the received message carries the write, even
    # though the call alone could not prove it was received.
    Path("signal.iron").write_text(SIGNAL.replace("recv_timeout(0)", "recv_timeout(60000)"))
    subprocess.run([compiler, "build", "signal.iron", "--borrow-check=off", "-o", "signal"],
                   check=True)
    if subprocess.check_output(["./signal"], text=True, timeout=90) != "30 false\n":
        sys.exit("did not see the write that preceded the send")
    print("channel_timeout OK")
