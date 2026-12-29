#!/usr/bin/env python3
"""What `iron test --allocations` reports (#3270).

    allocations_test.py IRONC IRON

Reads the reports of allocations.iron: a decoder that writes into lists made
before allocates nothing after its warm-up; one that splits its line is told
each allocation with its line, the copy the compiler makes among them; an
arena, a task's bookkeeping, another thread and foreign code are kept apart;
a region without a pass after the warm-up is not reported as zero. An
ordinary run reports nothing. Prints "allocations_test OK".
"""
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
IRONC, IRON = (str(Path(p).resolve()) for p in sys.argv[1:3])
SOURCE = (HERE / "allocations.iron").read_text().splitlines()
NONE = {"heap", "arena", "runtime", "other threads"}
failures = []


def run(*args, cwd=HERE):
    p = subprocess.run(args, cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    return p.returncode, p.stdout.decode("utf-8", "replace").replace("\r\n", "\n")


def check(what, ok, out=""):
    if not ok:
        failures.append(what)
        print(f"FAIL {what}\n{out}")


def line(mark):
    """The number of the fixture's line that ends in the comment `mark`."""
    return next(i for i, text in enumerate(SOURCE, 1) if text.endswith("-- " + mark))


def region(out, name):
    """A region's report: {kind: (its text, [its lines])}."""
    m = re.search(rf'^    region "{re.escape(name)}": (.*)\n((?:        .*\n)*)', out, re.M)
    if not m:
        return "", {}
    kinds, last = {}, None
    for text in m.group(2).splitlines():
        if text.startswith("          "):
            kinds[last][1].append(text.strip())
        else:
            last = text[8:22].strip()
            kinds[last] = (text[23:], [])
    return m.group(1), kinds


def reports(flags):
    code, out = run(IRONC, "test", *flags, "--allocations", "allocations.iron")
    what = " ".join(flags) or "default"
    check(f"{what}: all pass", code == 0 and "8 passed, 0 failed" in out, out)

    head, r = region(out, "decode")
    check(f"{what}: passes counted", head == "99 passes after 1 of warm-up", out)
    check(f"{what}: the preallocated decoder", all(r.get(k, "?")[0] == "none" for k in NONE), out)
    check(f"{what}: the time of a pass", re.search(r'time of region "decode", .*: \d+\.\d+ us a pass', out), out)

    _, r = region(out, "split")
    heap = r.get("heap", ("", []))
    check(f"{what}: the splitting decoder", heap[0].startswith("30 allocations, "), out)
    for mark, op in (("parts", "push"), ("first push", "push"), ("hidden copy", "copy")):
        want = rf"allocations\.iron:{line(mark)}: 10 allocations, \d+ bytes: {op}"
        check(f"{what}: the line of {mark}", any(re.fullmatch(want, t) for t in heap[1]), out)
    check(f"{what}: the text of a line", any("val kept = m" in t for t in heap[1]), out)

    for name in ("outer", "inner"):
        _, r = region(out, name)
        check(f"{what}: growth in {name}",
              r.get("heap", "?")[0] == "6 allocations (4 to grow a block), 896 bytes", out)

    _, r = region(out, "scratch")
    check(f"{what}: the arena", r.get("heap", "?")[0] == "none" and
          r.get("arena", "?")[0] == "2 values, 48 bytes; from the heap: none", out)

    _, r = region(out, "with a task")
    check(f"{what}: the runtime's part", "allocations" in r.get("runtime", "?")[0], out)
    others = r.get("other threads", ("", []))[1]
    check(f"{what}: another thread",
          any(f"allocations.iron:{line('first push')}: 2 allocations" in t for t in others), out)

    _, r = region(out, "open")
    foreign = r.get("foreign calls", ("",))[0]
    if sys.platform.startswith("linux"):
        check(f"{what}: foreign calls", "allocation" in foreign or foreign == "not observed on this platform", out)
    else:
        check(f"{what}: foreign calls", foreign == "not observed on this platform", out)

    head, r = region(out, "once")
    check(f"{what}: only a warm-up", head == "not measured: 1 pass, and the first 1 is warm-up" and not r, out)
    check(f"{what}: what is not observed", "not observed: memory that does not come from malloc" in out, out)
    check(f"{what}: a test without a region", "test no region ... ok\n\n" in out, out)


PROJECT = """
import testing

func numbers(n: Int) -> [Int] {
    return fill(n, 7)
}

test "one" {
    Region.begin("fill")
    val xs = numbers(3)
    Region.end("fill")
    assert(xs.len() == 3)
}

test "two" {
    assert(true)
}
"""


def main():
    reports([])
    reports(["--borrow-check=on"])

    code, out = run(IRONC, "test", "allocations.iron")
    check("an ordinary run", code == 0 and "8 passed, 0 failed" in out and "region" not in out.replace("no region", ""), out)

    for flags, message in ((["--allocations", "--fuzz", "5"], "it takes no --fuzz"),
                           (["--allocations=x"], "the number of passes to leave out, not 'x'"),
                           (["--allocations="], "the number of passes to leave out, not ''")):
        code, out = run(IRONC, "test", *flags, "allocations.iron")
        check(" ".join(flags), code == 1 and message in out, out)

    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        bad = tmp / "bad.iron"
        bad.write_text('import testing\ntest "crossed" {\n    Region.begin("a")\n    Region.begin("b")\n'
                       '    Region.end("a")\n    Region.end("b")\n}\n')
        code, out = run(IRONC, "test", "--allocations", str(bad))
        check("crossed regions", code == 1 and 'Region.end("a") does not end the region begun last' in out, out)

        (tmp / "src").mkdir()
        (tmp / "iron.toml").write_text('[project]\nname = "p"\nversion = "0.1.0"\nentry = "src/main.iron"\n')
        (tmp / "src/main.iron").write_text("func main() {}\n")
        (tmp / "tests").mkdir()
        (tmp / "tests/fill.iron").write_text(PROJECT)
        # From another directory of the package: the line's text is found.
        code, out = run(IRON, "test", "--allocations=0", "one", cwd=tmp / "src")
        head, r = region(out, "fill")
        check("a package", code == 0 and head == "1 pass after 0 of warm-up" and
              r.get("heap", ("", []))[1] and "| val xs = numbers(3)" not in r["heap"][1] and
              any(t.startswith(f"tests{os.sep}fill.iron:5:") or t.startswith("tests/fill.iron:5:") for t in r["heap"][1]) and
              "| return fill(n, 7)" in r["heap"][1] and "1 passed, 0 failed" in out, out)
        code, out = run(IRON, "test", "--allocations", "two", cwd=tmp)
        check("no region at all", code == 0 and "nothing to report" in out, out)

    print("allocations_test " + ("FAILED: " + ", ".join(failures) if failures else "OK"))
    return 1 if failures else 0


sys.exit(main())
