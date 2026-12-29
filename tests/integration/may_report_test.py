#!/usr/bin/env python3
"""What a function may allocate and what may stop it (#3341, a prototype).

    may_report_test.py IRONC

`ironc check --report-allocs` and `--report-panics` on small programs: the
answer for a function (`no`, `may`, `unknown`) and the last step of its
path. The first three are the programs of the issue: a pure method with a
possible division by zero, the same method guarded, an allocation hidden in
a helper."""
import json
import os
import subprocess
import sys
import tempfile

IRONC = os.path.abspath(sys.argv[1])
failures = []


def check(what, ok, detail=""):
    if not ok:
        failures.append("%s: %s" % (what, detail))


def run(source, *flags):
    with tempfile.TemporaryDirectory(prefix="iron-may-") as d:
        with open(os.path.join(d, "p.iron"), "w") as f:
            f.write(source)
        p = subprocess.run([IRONC, "check", "--borrow-check=off", "p.iron", *flags], cwd=d, capture_output=True, text=True)
    return p


def report(source, kind):
    p = run(source, "--report-%s=json" % kind)
    if p.returncode != 0:
        failures.append("does not check:\n%s\n%s" % (source, p.stderr))
        return {}
    r = json.loads(p.stdout)
    check("report", r["report"] == {"allocs": "allocates", "panics": "panics"}[kind], r["report"])
    names = [f["answer"] for f in r["functions"]]
    check("totals", r["totals"] == {"listed": len(names), "may": names.count("may"),
                                    "unknown": names.count("unknown"), "no": names.count("no")},
          r["totals"])
    return {f["name"]: f for f in r["functions"]}


def expect(source, name, allocates, panics):
    """allocates and panics: an answer, or (an answer, text of the last step)."""
    for kind, want in (("allocs", allocates), ("panics", panics)):
        f = report(source, kind).get(name)
        what = "%s of `%s` in\n%s" % (kind, name, source)
        if f is None:
            check(what, False, "not listed")
            continue
        answer, text = want if isinstance(want, tuple) else (want, None)
        check(what, f["answer"] == answer, "%s, not %s: %s" % (f["answer"], answer, f["path"]))
        check(what, bool(f["path"]) == (f["answer"] != "no"), f["path"])
        if text and f["path"]:
            check(what, text in f["path"][-1]["what"], "the path ends in %r" % f["path"][-1])


MONEY = """object Ratio {
    val total: Int
    init(total: Int) { self.total = total }
    pure func per(n: Int) -> Int {
        %s
    }
}
func main() {
    println("{Ratio(10).per(2)}")
}
"""

# ── The programs of the issue ────────────────────────────────────────────

expect(MONEY % "return self.total / n", "Ratio.per", "no",
       ("may", "divides by a value that may be zero"))
expect(MONEY % "if n == 0 { return 0 }\n        return self.total / n", "Ratio.per", "no", "no")

HELPER = """func label(n: Int) -> String {
    return "number {n}"
}
func width(n: Int) -> Int {
    return label(n).len()
}
func main() {
    println("{width(3)}")
}
"""
expect(HELPER, "width", ("may", "builds a String"), "no")
path = report(HELPER, "allocs")["width"]["path"]
check("the path of a helper", [(s["function"], s["line"], s["what"]) for s in path] ==
      [("width", 5, "calls `label`"), ("label", 2, "builds a String")], path)


# ── Operands: what the checker knows of a divisor, a count, an index ─────

def body(text, params="a: Int, b: Int"):
    args = ", ".join({"Int": "1", "[Int]": "[1]", "Float": "1.0", "String": '"x"'}[
        p.split(": ")[1].replace("var ", "")] for p in params.split(", "))
    return "func f(%s) -> Int {\n    %s\n}\nfunc main() {\n    println(\"{f(%s)}\")\n}\n" % (
        params, text, args)


ZERO, SHIFT, INDEX = "may be zero", "may be negative", "may be outside"
for text, panics in [
        ("if b != 0 { return a / b }\n    return 0", "no"),
        ("if b != 0 { return a % b }\n    return 0", "no"),
        ("if b != 0 { return 0 }\n    return a / b", ("may", ZERO)),
        ("if 0 == b { return 0 }\n    return a / b", "no"),
        ("if b > 0 and a / b > 1 { return 1 }\n    return 0", "no"),
        ("if b > 0 or a / b > 1 { return 1 }\n    return 0", ("may", ZERO)),
        ("if b >= 0 { return a / b }\n    return 0", ("may", ZERO)),
        ("if a != 0 { return a / b }\n    return 0", ("may", ZERO)),
        ("if b != 1 { return a / b }\n    return 0", ("may", ZERO)),
        ("return a / 4", "no"),
        ("return a % (b - b)", ("may", ZERO)),
        # An assignment ends what the test said.
        ("var d = b\n    if d != 0 {\n        d = a\n        return a / d\n    }\n    return 0",
         ("may", ZERO)),
        ("var d = b\n    if d == 0 { d = 1 }\n    return a / d", "no"),
        ("var d = b\n    if d == 0 { d = 0 }\n    return a / d", ("may", ZERO)),
        ("var d = 3\n    var s = 0\n    while d > 0 {\n        s += a / d\n        d -= 1\n    }\n"
         "    return s", "no"),
        ("var d = b\n    var s = 0\n    if d != 0 {\n        for i in range(3) {\n"
         "            s += a / d\n            d -= 1\n        }\n    }\n    return s", ("may", ZERO)),
        ("var s = a\n    s /= b\n    return s", ("may", ZERO)),
        ("var s = a\n    if b != 0 { s /= b }\n    return s", "no"),
        ("return a << 3", "no"),
        ("return a >> b", ("may", SHIFT)),
        ("if b >= 0 { return a >> b }\n    return 0", "no"),
        ("val t = [1, 2, 3]\n    return t[b]", ("may", INDEX)),
        ("val t: [Int; 3] = [1, 2, 3]\n    var s = 0\n    for i in range(3) { s += t[i] }\n"
         "    return s", "no"),
        ("val t: [Int; 3] = [1, 2, 3]\n    var s = 0\n    for i in range(4) { s += t[i] }\n"
         "    return s", ("may", INDEX)),
        ("assert(a > b, \"order\")\n    return 0", ("may", "the condition may be false"))]:
    f = report(body(text), "panics").get("f")
    want = panics if isinstance(panics, tuple) else (panics, None)
    if f is None:
        check(text, False, "not listed")
        continue
    check(text, f["answer"] == want[0], "%s: %s" % (f["answer"], f["path"]))
    if want[1] and f["path"]:
        check(text, want[1] in f["path"][-1]["what"], f["path"])
check("a Float division", report(body("return Int(a / b)", "a: Float, b: Float"), "panics")
      ["f"]["answer"] == "no")

# ── What is not written: copies, drops, callbacks, interfaces ────────────

expect("""object Noisy {
    val n: Int
    init(n: Int) { self.n = n }
    drop { println("{100 / self.n}") }
}
func f() -> Int {
    val x = Noisy(1)
    return x.n
}
func main() { println("{f()}") }
""", "f", ("may", "builds a String"), ("may", ZERO))
expect("""object Tag {
    val n: Int
    init(n: Int) { self.n = n }
    copy { println("copy {self.n}") }
}
func f(t: Tag) -> Int {
    val u = t
    return u.n
}
func main() { println("{f(Tag(1))}") }
""", "f", ("may", "builds a String"), "no")
CALLBACK = """func apply(f: func(Int) -> Int, n: Int) -> Int {
    return f(n)
}
func risky(n: Int) -> Int {
    return apply(func(k: Int) -> Int { return 10 / k }, n)
}
func named(n: Int) -> Int { return 10 / n }
func passes(n: Int) -> Int { return apply(named, n) }
func main() { println("{risky(2) + passes(2)}") }
"""
expect(CALLBACK, "apply", "no", "no")
check("a parameter that is called", report(CALLBACK, "panics")["apply"]["calls"] == ["f"])
expect(CALLBACK, "risky", "no", ("may", ZERO))
expect(CALLBACK, "passes", "no", ("may", ZERO))
expect("""object Job {
    val run: func() -> Int
}
func f(j: Job) -> Int { return j.run() }
func main() {
    val j = Job(func() -> Int { return 1 })
    println("{f(j)}")
}
""", "f", ("unknown", "function value"), ("unknown", "function value"))
expect("""interface Shape {
    func area() -> Int
}
object Sq impl Shape {
    val a: Int
    readonly func area() -> Int { return self.a * self.a }
}
object Odd impl Shape {
    val a: Int
    readonly func area() -> Int { return 10 / self.a }
}
func f(s: Shape) -> Int { return s.area() }
func main() { println("{f(Sq(2)) + f(Odd(1))}") }
""", "f", "no", ("may", ZERO))

# ── Foreign code, and what is allocated by an operation ──────────────────

FOREIGN = """extern func c_work(n: Int32) -> Int32
func f(n: Int) -> Int { return Int(c_work(Int32(n))) }
func both(n: Int) -> Int {
    val xs = [n, n]
    return f(xs[0])
}
func main() { println("{f(1) + both(1)}") }
"""
expect(FOREIGN, "f", ("unknown", "extern func"), "unknown")
expect(FOREIGN, "both", ("may", "builds a list"), ("may", INDEX))
for text, allocates in [
        ("var xs: [Int] = []\n    return a", "no"),
        ("var xs: [Int] = []\n    xs.push(a)\n    return b", ("may", "push")),
        ("val t: [Int; 2] = [a, b]\n    return t[0]", "no"),
        ("val p = heap P(a)\n    val n = p.n\n    free p\n    return n", ("may", "heap")),
        ("val s = \"a\" + \"b\"\n    return s.len()", ("may", "joins strings")),
        ("val s = \"plain\"\n    return s.len()", "no"),
        ("val g = func() -> Int { return a }\n    return g()", ("may", "closure")),
        ("val p = P(a)\n    return p.n", "no"),
        ("val xs = [a]\n    return xs.map(func(x: Int) -> Int { return x + 1 })[0]",
         ("may", "list")),
        ("return big.reduce(0, func(s: Int, x: Int) -> Int { return s + x })", "no")]:
    src = "val big = [1, 2]\nobject P {\n    val n: Int\n    init(n: Int) { self.n = n }\n}\n" + body(text)
    f = report(src, "allocs").get("f")
    want = allocates if isinstance(allocates, tuple) else (allocates, None)
    if f is None:
        check(text, False, "not listed")
        continue
    check(text, f["answer"] == want[0], "%s: %s" % (f["answer"], f["path"]))
    if want[1] and f["path"]:
        check(text, want[1] in f["path"][-1]["what"], f["path"])

# The checks of pointers and held values: counted where the borrow checker
# does not verify the body.
expect("""object P {
    val n: Int
    init(n: Int) { self.n = n }
}
func fine(p: *P) -> Int { return p.n }
func stale() -> Int {
    val a = heap P(1)
    val q: *P = a
    free a
    return q.n
}
func main() { println("{stale()}") }
""", "stale", ("may", "heap"), ("may", "the borrow checker does not verify it"))
expect("""object P {
    val n: Int
    init(n: Int) { self.n = n }
}
func fine(p: *P) -> Int { return p.n }
func main() {
    val p = P(1)
    println("{fine(p)}")
}
""", "fine", "no", "no")

# A recursive function is answered by what it does, and an initializer is
# listed when it does something.
expect("func f(n: Int) -> Int {\n    if n <= 0 { return 0 }\n    return f(n - 1)\n}\n"
       "func main() { println(\"{f(3)}\") }\n", "f", "no", "no")
GLOBALS = "val names = [\"a\", \"b\"]\nval one = 1\nfunc main() { println(\"{names.len() + one}\") }\n"
listed = report(GLOBALS, "allocs")
check("initializers", listed["names"]["kind"] == "initializer" and "one" not in listed, listed)

# ── The text form and the command line ───────────────────────────────────

out = run(HELPER, "--report-allocs").stdout.splitlines()
check("text", out[-1] == "allocates: may 2, unknown 0, no 1" or out[-1].startswith("allocates: "), out)
check("text", any(l.startswith("may      width  p.iron:4") for l in out), out)
check("text", any(l.strip() == "p.iron:2  label: builds a String" for l in out), out)
for flags, text in ((["--report-allocs=xml"], "--report-allocs takes text or json, not 'xml'"),
                    (["--report-panics", "--format=json"], "run them separately")):
    p = run(HELPER, *flags)
    check(" ".join(flags), p.returncode != 0 and text in p.stderr, p.stderr)
check("no report asked", "allocates" not in run(HELPER).stdout)

if failures:
    print("\n".join("FAIL " + f for f in failures))
    print("may_report FAIL: %d" % len(failures))
    sys.exit(1)
print("may_report OK")
