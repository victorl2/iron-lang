#!/usr/bin/env python3
"""The entry view of `check --report-borrow` (#3338).

    borrow_entry_test.py IRONC IRON

What `main`, or the function --borrow-entry names, can reach that the
checker takes on trust or did not verify, with one call path each; where
each conclusion comes from; and that the counts of the package, which were
there before, do not change with it. Prints "borrow_entry_test OK".
"""
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

IRONC, IRON = (str(Path(p).resolve()) for p in sys.argv[1:3])
failures = []
work = Path(tempfile.mkdtemp(prefix="iron_entry_"))


def run(*args, cwd=work):
    p = subprocess.run(args, cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    return (p.returncode, p.stdout.decode("utf-8", "replace").replace("\r\n", "\n"),
            p.stderr.decode("utf-8", "replace").replace("\r\n", "\n"))


def check(what, ok, out=""):
    if not ok:
        failures.append(what)
        print(f"FAIL {what}\n{out}")


def report(source, *flags, mode="strict"):
    (work / "p.iron").write_text(source, encoding="utf-8")
    rc, out, err = run(IRONC, "check", f"--borrow-check={mode}", "--report-borrow=json",
                       "--no-borrow-cache", *flags, "p.iron")
    try:
        r = json.loads(out)
    except ValueError:
        sys.exit(f"no report (exit {rc})\n{out}\n{err}")
    r["exit"], r["raw"], r["err"] = rc, out, err
    return r


def own(r):
    """The assumptions outside the standard library, by name."""
    return {a["name"]: a for a in r["entry"]["assumptions"] if a["group"] != "stdlib"}


def path(a):
    return " -> ".join(s["name"] for s in a["path"])


# ── The two programs of #3309 ──────────────────────────────────────────────
BRIDGE = """extern func c_fill(p: *Int)
//iron:noborrow
func bridge() {
    val x = 7
    c_fill(x)
}
"""
first = report(BRIDGE + "func main() { bridge() }\n")
second = report(BRIDGE + "func main() {}\n")
check("version", first["version"] == 2)
for key in ("totals", "fully_verified", "foreign_boundary"):
    check(f"the package counts are the same: {key}", first[key] == second[key],
          f"{first[key]}\n{second[key]}")
check("package counts", first["foreign_boundary"]["assumed"] == 1
      and first["totals"]["package"] == {"verified": 1, "vouched": 1, "unverified": 0, "foreign": 1})
a = own(first)
check("first: what main reaches", set(a) == {"bridge", "c_fill"}, first["raw"])
if set(a) == {"bridge", "c_fill"}:
    check("origins", a["c_fill"]["origin"] == "missing_summary"
          and a["bridge"]["origin"] == "trusted_declaration" and a["bridge"]["stamp"] == "vouched")
    check("path", path(a["c_fill"]) == "main -> bridge -> c_fill")
    check("path is linked to the source",
          [(s["file"], s["line"]) for s in a["c_fill"]["path"]]
          == [("p.iron", 7), ("p.iron", 3), ("p.iron", 1)]
          and [s["call"]["line"] for s in a["c_fill"]["path"][1:]] == [7, 5]
          and "call" not in a["c_fill"]["path"][0], json.dumps(a["c_fill"], indent=1))
check("second: main reaches nothing", second["entry"]["assumptions"] == []
      and second["entry"]["unresolved"] == [] and second["entry"]["name"] == "main", second["raw"])
check("the same report twice", report(BRIDGE + "func main() { bridge() }\n")["raw"] == first["raw"])
origins = {f["name"]: f["origin"] for f in first["functions"] if f["group"] == "package"}
check("an origin for every function", origins == {
    "c_fill": "missing_summary", "bridge": "trusted_declaration", "main": "inferred"}
    and all("origin" in f for f in first["functions"]), str(origins))
check("rule limits", [x["rule"] for x in first["rule_limits"]]
      == [x["rule"] for x in first["elision"]["rules"] if "open gaps" in x.get("blocked", "")]
      and len(first["rule_limits"]) > 0)
(work / "p.iron").write_text(BRIDGE + "func main() { bridge() }\n", encoding="utf-8")
rc, out, _ = run(IRONC, "check", "--borrow-check=strict", "--report-borrow", "p.iron")
check("text", rc == 0 and
      "main -> bridge (vouched) at p.iron:7 -> c_fill (assumed) at p.iron:5\n" in out, out)

# ── Only the helper the entry point calls changes ──────────────────────────
HELPERS = BRIDGE + """func plain() -> Int { return 1 }
func pick() { %s }
func main() { pick() }
"""
one = report(HELPERS % "println(\"{plain()}\")")
two = report(HELPERS % "bridge() println(\"{plain()}\")")
for key in ("totals", "fully_verified", "foreign_boundary"):
    check(f"another helper: {key}", one[key] == two[key], f"{one[key]}\n{two[key]}")
check("another helper: newly reachable", set(own(one)) == set()
      and set(own(two)) == {"bridge", "c_fill"}
      and path(own(two)["c_fill"]) == "main -> pick -> bridge -> c_fill", two["raw"])

# ── A changed foreign declaration ──────────────────────────────────────────
READS = """extern func c_read(p: %s) -> Int
//iron:noborrow
func bridge() -> Int {
    val x = 7
    return c_read(x)
}
func main() { println("{bridge()}") }
"""
plain = report(READS % "Int")
pointer = report(READS % "*Int")
check("a changed foreign declaration", plain["totals"] == pointer["totals"]
      and own(plain)["c_read"]["origin"] == "trusted_declaration"
      and own(pointer)["c_read"]["origin"] == "missing_summary", pointer["raw"])

# ── Initializers, interfaces, callbacks, inserted calls ────────────────────
SHAPES = """extern func c_area() -> Int
extern func c_seed() -> Int
extern func c_cb(n: Int) -> Int
extern func c_unused(n: Int) -> Int
extern func c_drop()

//iron:noborrow
func seed() -> Int { return c_seed() }
val START: Int = seed()

interface Shape {
    func area() -> Int
}
object Square impl Shape {
    val side: Int
    //iron:noborrow
    func area() -> Int { return c_area() }
}
object Unit impl Shape {
    val id: Int
    func area() -> Int { return 1 }
}
nocopy object Guard {
    val id: Int
    //iron:noborrow
    drop { c_drop() }
}
//iron:noborrow
func cb(n: Int) -> Int { return c_cb(n) }
//iron:noborrow
func unused_cb(n: Int) -> Int { return c_unused(n) }
func never_called() -> [Int] { return [1].map(unused_cb) }
func apply(f: func(Int) -> Int, n: Int) -> Int { return f(n) }
func area_of(n: Int) -> Int {
    var s: Shape = Unit(n)
    return s.area()
}
func make_guard() { val g = Guard(1) }

func by_value() -> Int { return apply(cb, 1) }
func by_list() -> [Int] { return [1, 2].map(cb) }
func by_lambda() -> Int { return apply(func(n: Int) -> Int { return n + 1 }, 1) }

func main() {
    println("{area_of(1)} {by_value()} {len(by_list())} {by_lambda()}")
    make_guard()
}
"""
r = report(SHAPES)
a = own(r)
check("the program is accepted", r["exit"] == 0, r["err"])
check("every way to be reached", set(a) == {
    "c_seed", "seed", "c_area", "Square.area", "cb", "c_cb", "Guard.drop", "c_drop"}, str(sorted(a)))


def via(name):
    return [s["call"]["via"] for s in a[name]["path"][1:]] if name in a else None


check("an initializer", a.get("c_seed", {}).get("from") == "initializer"
      and path(a["c_seed"]) == "global START -> seed -> c_seed"
      and a["c_area"]["from"] == "entry", str(a.get("c_seed")))
check("an interface", via("Square.area") == ["call", "interface"], str(via("Square.area")))
check("a callback", via("cb") == ["call", "value"], str(via("cb")))
check("a drop block", via("Guard.drop") == ["call", "inserted"], str(via("Guard.drop")))
open_calls = {(u["kind"], u["in"]): u for u in r["entry"]["unresolved"]}
check("a call through a function value", open_calls.get(("function_value", "apply"), {})
      .get("candidates") == ["cb", "lambda in by_lambda"], str(open_calls))
check("a call through an interface", open_calls.get(("interface", "area_of"), {})
      .get("candidates") == ["Square.area", "Unit.area"], str(open_calls))

# ── Another entry point ────────────────────────────────────────────────────
r = report(SHAPES, "--borrow-entry=never_called")
a = own(r)
check("another entry point", r["entry"]["name"] == "never_called"
      and set(a) == {"seed", "c_seed", "unused_cb", "c_unused"}, str(sorted(a)))
# Handed to `map` only, which has no Iron body: no call in the tree names it.
r = report(SHAPES, "--borrow-entry=by_list")
check("a callback given to code without a body", "c_cb" in own(r), str(sorted(own(r))))
r = report(SHAPES, "--borrow-entry=missing")
check("no such function", r["exit"] == 1 and r["entry"] is None)
rc, _, err = run(IRONC, "check", "--borrow-entry=main", "p.iron")
check("--borrow-entry alone", rc == 1 and "--report-borrow" in err, err)
r = report("func helper() {}\n", "--borrow-entry=helper")
check("a program without main", r["entry"] and r["entry"]["name"] == "helper", r["raw"][-300:])

# ── A function that fails a rule ───────────────────────────────────────────
r = report("""object P { val hp: Int }
func stale() -> Int {
    val p = heap P(1)
    free p
    return p.hp
}
func main() { println("{stale()}") }
""", mode="off")
bad = own(r).get("stale", {})
check("a function that fails a rule", bad.get("origin") == "failed_rule"
      and bad.get("reason", {}).get("code", "").startswith("E03"), r["raw"][-900:])

# ── A library: what its stub states ────────────────────────────────────────
(work / "lib/src").mkdir(parents=True)
(work / "lib/iron.toml").write_text('[package]\nname = "shapes"\nversion = "0.1.0"\ntype = "lib"\n')
(work / "lib/src/lib.iron").write_text("""pub object P {
    pub val hp: Int
}
pub func stronger(a: *P, b: *P) -> *P {
    if a.hp > b.hp { return a }
    return b
}
pub func unused() -> Int { return 1 }
""")
rc, out, err = run(IRON, "build", cwd=work / "lib")
stubs = sorted((work / "lib/target").rglob("*.iron-stub"))
if os.name == "nt":
    check("a library is refused on Windows",
          rc != 0 and "library packages cannot be built on Windows yet" in out + err, out + err)
else:
    check("the library builds", rc == 0 and len(stubs) == 1, out + err)
rc, out, err = run(IRONC, "check", "--borrow-check=on", "--report-borrow=json", "src/lib.iron",
                   cwd=work / "lib")
check("a library has no entry point of its own", json.loads(out)["entry"] is None, err)
if stubs:
    USES = """func main() {
    val a = P(1)
    val b = P(2)
    println("{stronger(a, b).hp}")
}
"""
    stub = stubs[0].read_text(encoding="utf-8")

    def library_report(text):
        # The form `iron` hands a package and its libraries over in.
        (work / "app.iron").write_text(
            f'-- @file: "shapes.iron-stub" @line: 1 @lines: {len(text.splitlines())}\n{text}'
            f'-- @file: "main.iron" @line: 1\n{USES}', encoding="utf-8")
        rc, out, err = run(IRONC, "check", "--packed-source", "app.iron", "--borrow-check=on",
                           "--report-borrow=json", "--no-borrow-cache")
        try:
            return json.loads(out)
        except ValueError:
            sys.exit(f"no report\n{out}\n{err}")

    before = library_report(stub)
    after = library_report(re.sub(r"//iron:summary a>result, b>result", "//iron:summary a>result", stub))
    x, y = own(before).get("stronger", {}), own(after).get("stronger", {})
    check("a function of a library", x.get("origin") == "generated_contract"
          and "unused" not in own(before), json.dumps(own(before), indent=1))
    check("a changed foreign summary", x.get("summary") == "a>result, b>result"
          and y.get("summary") == "a>result" and before["totals"] == after["totals"],
          f"{x}\n{y}\n{stub}")

shutil.rmtree(work, ignore_errors=True)
if failures:
    sys.exit(f"{len(failures)} failed: {', '.join(failures)}")
print("borrow_entry_test OK")
