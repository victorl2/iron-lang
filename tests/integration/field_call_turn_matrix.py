#!/usr/bin/env python3
"""A parallel `for` whose turns call a function held in a field (#2437).

Two turns run the function at once and nothing where the loop is shows what
it does, so the call is E0380 in every build unless the type says
`threadsafe`. The matrix is the ways a turn reaches the function, by what
the function does; the second table has the programs beside the rule, which
a build without the borrow checker accepts.

Usage: field_call_turn_matrix.py IRONC [--only SUBSTRING] [--emit DIR]
"""
import os
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

HEAD = """\
object Tot {
    var n: Int
    init() { self.n = 0 }
    func add(i: Int) { self.n = self.n + i }
}
var last: Int = 0
val gate = Mutex(0)
func note(i: Int) { last = i }
func locked(i: Int) {
    val g = gate.lock()
    g.set(g.get() + i)
}
func plain(i: Int) { val k = i * 2 }
func apply(f: func(Int) -> Void, i: Int) { f(i) }
func apply_two(a: func(Int) -> Void, b: func(Int) -> Void, i: Int) {
    a(i)
    b(i)
}
func apply_deep(f: func(Int) -> Void, i: Int) { apply(f, i) }
object H {
    val cb: func(Int) -> Void
    init(cb: func(Int) -> Void) { self.cb = cb }
    readonly func fire(i: Int) { self.cb(i) }
    readonly func fire_deep(i: Int) { self.fire(i) }
    readonly func give(i: Int) { apply(self.cb, i) }
    readonly func by_val(i: Int) {
        val f = self.cb
        f(i)
    }
    readonly func by_var(i: Int) {
        var f = plain
        f = self.cb
        f(i)
    }
}
object Outer {
    val h: H
}
object Many {
    val cbs: [func(Int) -> Void]
    readonly func fire(i: Int) {
        for cb in self.cbs {
            cb(i)
        }
    }
    readonly func first(i: Int) { self.cbs[0](i) }
}
object Opt {
    val h: H?
}
object Tup {
    val pair: (func(Int) -> Void, Int)
}
object Gen[T] {
    val item: T
    val cb: func(T) -> Void
    readonly func fire(i: T) { self.cb(i) }
}
interface Sink { readonly func put(i: Int) }
object ToField impl Sink {
    val cb: func(Int) -> Void
    readonly func put(i: Int) { self.cb(i) }
}
object Quiet impl Sink {
    val k: Int
    readonly func put(i: Int) { val z = i + self.k }
}
func fire_free(h: H, i: Int) { h.cb(i) }
func make(cb: func(Int) -> Void) -> H { return H(cb) }
"""

# What only some routes need: these are refused wherever they stand, or
# make the checked modes refuse a loop that holds any function value.
EXTRA = {
    "in_method": """\
object All {
    val cb: func(Int) -> Void
    readonly func all(n: Int) {
        for i in range(n) parallel {
            self.cb(i)
        }
    }
}
""",
    "in_function": """\
func loop_over(h: H, n: Int) {
    for i in range(n) parallel {
        h.cb(i)
    }
}
""",
    "drop_block": """\
object Ender {
    val cb: func(Int) -> Void
    drop { self.cb(1) }
}
""",
    "drop_block_function": """\
object Ender {
    val cb: func(Int) -> Void
    drop { self.cb(1) }
}
func end_one(f: func(Int) -> Void) { val e = Ender(f) }
""",
}

LOOP = "    for i in range(64) parallel {\n        %s\n    }\n"


def loop(call, before="    val h = H(F)\n"):
    return before + LOOP % call


# name -> the body of main, `F` for the function
ROUTES = {
    "field": loop("h.cb(i)"),
    "field_parens": loop("(h.cb)(i)"),
    "field_of_field": loop("o.h.cb(i)", "    val o = Outer(H(F))\n"),
    "shared": loop("h.cb(i)", "    val h = shared H(F)\n"),
    "heap": loop("h.cb(i)", "    val h = heap H(F)\n"),
    "made_elsewhere": loop("h.cb(i)", "    val h = make(F)\n"),
    "made_in_turn": loop("make(F).cb(i)", ""),
    "element_object": loop("hs[0].cb(i)", "    val hs = [H(F)]\n"),
    "optional_object": loop("if o.h != null { o.h.cb(i) }", "    val o = Opt(H(F))\n"),
    "optional_val": loop("val h = o.h\n        if h != null { h.cb(i) }", "    val o = Opt(H(F))\n"),
    "tuple_field": loop("val (f, n) = t.pair\n        f(i)", "    val t = Tup((F, 1))\n"),
    "generic": loop("g.cb(i)", "    val g = Gen[Int](1, F)\n"),
    "list_field": loop("m.cbs[0](i)", "    val m = Many([F])\n"),
    "list_field_get": loop("m.cbs.get(0)(i)", "    val m = Many([F])\n"),
    "list_field_loop": loop("for cb in m.cbs { cb(i) }", "    val m = Many([F])\n"),
    "over_list_field": "    val m = Many([F, F])\n"
                       "    val cbs = m.cbs.copy()\n    for cb in cbs parallel {\n        cb(1)\n    }\n",
    "val_outside": loop("f(i)", "    val h = H(F)\n    val f = h.cb\n"),
    "val_chain": loop("g(i)", "    val h = H(F)\n    val f = h.cb\n    val g = f\n"),
    "val_inside": loop("val f = h.cb\n        f(i)"),
    "var_init": loop("var f = h.cb\n        f(i)"),
    "var_assigned": loop("var f = plain\n        f = h.cb\n        f(i)"),
    "given": loop("apply(h.cb, i)"),
    "given_second": loop("apply_two(plain, h.cb, i)"),
    "given_after_element": loop("apply_two(fs[0], h.cb, i)",
                                "    val h = H(F)\n    val fs = [plain]\n"),
    "given_deep": loop("apply_deep(h.cb, i)"),
    "given_val": loop("val f = h.cb\n        apply(f, i)"),
    "lambda_outside": loop("go(i)", "    val h = H(F)\n    val go = func(i: Int) { h.cb(i) }\n"),
    "lambda_given": loop("apply(func(k: Int) { h.cb(k) }, i)"),
    "method": loop("h.fire(i)"),
    "method_deep": loop("h.fire_deep(i)"),
    "method_gives": loop("h.give(i)"),
    "method_val": loop("h.by_val(i)"),
    "method_var": loop("h.by_var(i)"),
    "method_list": loop("m.first(i)", "    val m = Many([F])\n"),
    "method_list_loop": loop("m.fire(i)", "    val m = Many([F])\n"),
    "method_generic": loop("g.fire(i)", "    val g = Gen[Int](1, F)\n"),
    "function": loop("fire_free(h, i)"),
    "interface": loop("s.put(i)", "    val s: Sink = ToField(F)\n    val q: Sink = Quiet(1)\n"),
    "drop_block": loop("val e = Ender(F)", ""),
    "drop_block_function": loop("end_one(F)", ""),
    "in_method": "    val h = All(F)\n    h.all(64)\n",
    "in_function": "    val h = H(F)\n    loop_over(h, 64)\n",
    "task_of_turn": loop("val t = spawn(\"w\") {\n            h.cb(i)\n            return 0\n"
                         "        }\n        await t"),
    "loop_in_task": "    val h = H(F)\n    val t = spawn(\"w\") {\n" + LOOP % "h.cb(i)" +
                    "        return 0\n    }\n    await t\n",
    "loop_in_lambda": "    val h = H(F)\n    val go = func() {\n" + LOOP % "h.cb(i)" + "    }\n    go()\n",
    "nested_loops": loop("for j in range(4) parallel { h.cb(j) }"),
    # The checked modes report the first call only: the loop's still counts.
    "task_before": "    val h = H(F)\n    val go = func(i: Int) { h.cb(i) }\n"
                   "    val t = spawn(\"w\") {\n        go(1)\n        return 0\n    }\n    await t\n" +
                   LOOP % "go(i)",
    "task_before_method": "    val h = H(F)\n    val t = spawn(\"w\") {\n        h.fire(1)\n"
                          "        return 0\n    }\n    await t\n" + LOOP % "h.fire(i)",
}

FUNCTIONS = {
    "global": "note",
    "shared": "func(i: Int) { t0.add(i) }",
    "locked": "locked",
    "plain": "plain",
}

SAFE = """\
object S {
    val cb: threadsafe func(Int) -> Void
    init(cb: threadsafe func(Int) -> Void) { self.cb = cb }
    readonly func fire(i: Int) { self.cb(i) }
}
object SafeMany { val cbs: [threadsafe func(Int) -> Void] }
"""

# Beside the rule: accepted with the checker off. `on` says what the
# checked modes answer. The function values under "elsewhere" are held to
# `threadsafe` by the checked modes alone (#3798): turn `True` into `False`
# there when that is decided.
BESIDE = {
    "threadsafe_field": (loop("h.cb(i)", "    val h = S(locked)\n"), True),
    "threadsafe_method": (loop("h.fire(i)", "    val h = S(locked)\n"), True),
    "threadsafe_list": (loop("m.cbs[0](i)", "    val m = SafeMany([locked])\n"), True),
    "threadsafe_given": (loop("apply(h.cb, i)", "    val h = S(locked)\n"), True),
    "plain_loop": ("    val h = H(plain)\n    for i in range(64) {\n        h.cb(i)\n    }\n", True),
    "before_loop": ("    val h = H(plain)\n    h.cb(1)\n" + LOOP % "plain(i)" + "    h.cb(2)\n", True),
    "field_not_called": (loop("val k = i", "    val h = H(plain)\n"), True),
    "other_method": (loop("q.put(i)", "    val q = Quiet(1)\n"), True),
    "named_val": (loop("f(i)", "    val f = plain\n"), True),
    # A `drop` block that calls its field, of a value no turn has: a
    # function value may hide any value, which only the checked modes ask.
    "block_elsewhere": (loop("val k = i + n\n        val z = h", "    val n = 1\n    val h = H(plain)\n"), False),
    "block_elsewhere_function": (loop("hold(plain)", ""), False),
    "one_turn_at_a_time": ("    val h = H(plain)\n    val m = Mutex(0)\n"
                           "    for i in range(64) parallel {\n        val g = m.lock()\n"
                           "        g.set(g.get() + i)\n        h.cb(i)\n    }\n", False),
    "task_awaited": ("    val h = H(plain)\n    val t = spawn(\"w\") {\n        h.cb(1)\n"
                     "        return 0\n    }\n    await t\n", False),
    "elsewhere_local_list": (loop("fs[0](i)", "    val fs = [plain]\n"), False),
    "elsewhere_result": (loop("pick()(i)", ""), False),
    "elsewhere_var": (loop("f(i)", "    var f = plain\n"), False),
    "elsewhere_parameter": ("    each(plain)\n", False),
}
MORE = """\
func hold(f: func(Int) -> Void) { val g = f }
func pick() -> func(Int) -> Void { return plain }
"""
EACH = """\
func each(f: func(Int) -> Void) {
    for i in range(64) parallel {
        f(i)
    }
}
"""


# `main` is followed to the loop, and the turns through the field: the race itself
# is reported at the call, and a place has one report (#4362).
SEEN = {("task_before_method/global", "off"): "turns 0 and 1 both write `last`"}


def main():
    ironc = os.path.abspath(sys.argv[1])
    only = sys.argv[sys.argv.index("--only") + 1] if "--only" in sys.argv else ""
    emit = sys.argv[sys.argv.index("--emit") + 1] if "--emit" in sys.argv else None
    cases = []
    for route, body in ROUTES.items():
        for what, f in FUNCTIONS.items():
            text = HEAD + EXTRA.get(route, "") + "func main() {\n    val t0 = shared Tot()\n" + body.replace("(F", "(" + f) \
                .replace("[F, F]", "[%s, %s]" % (f, f)).replace("[F]", "[" + f + "]") \
                .replace(", F)", ", " + f + ")") + '    println("{last}")\n}\n'
            cases.append((route + "/" + what, text, {"off": False, "on": False, "strict": False}))
    for name, (body, on) in BESIDE.items():
        text = HEAD + SAFE + MORE + (EXTRA["drop_block"] if name.startswith("block") else "") + \
                (EACH if name.endswith("parameter") else "") + \
            "func main() {\n" + body + '    println("{last}")\n}\n'
        cases.append(("beside/" + name, text, {"off": True, "on": on, "strict": on}))
    cases = [c for c in cases if only in c[0]]
    bad = []
    env = dict(os.environ, IRON_OFFLINE="1")
    with tempfile.TemporaryDirectory() as tmp:
        root = emit or tmp
        os.makedirs(root, exist_ok=True)

        def ask(job):
            name, text, mode, want = job
            path = os.path.join(root, name.replace("/", "__") + ".iron")
            r = subprocess.run([ironc, "check", "--borrow-check=" + mode, path], env=env,
                               stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=120)
            codes = sorted({w[6:11] for w in r.stdout.split("\n") if w.startswith("error[")})
            if want:
                ok = r.returncode == 0
            else:
                # Another rule may report the loop too, and never instead.
                ok = r.returncode == 1 and "E0380" in codes and set(codes) <= {"E0379", "E0380"} and \
                    ("function value that is not `threadsafe`" in r.stdout or
                     ((name, mode) in SEEN and SEEN[name, mode] in r.stdout))
            return None if ok else "%s [%s]: wanted %s, got %s\n%s" % (
                name, mode, "accepted" if want else "E0380", codes or r.returncode, r.stdout[:600])

        jobs = []
        for name, text, want in cases:
            with open(os.path.join(root, name.replace("/", "__") + ".iron"), "w") as out:
                out.write(text)
            jobs += [(name, text, mode, want[mode]) for mode in ("off", "on", "strict")]
        with ThreadPoolExecutor(4) as pool:
            bad = [b for b in pool.map(ask, jobs) if b]
    for b in bad:
        print(b)
    print("field_call_turn_matrix: %d programs, %d of %d answers right" %
          (len(cases), len(jobs) - len(bad), len(jobs)))
    if not bad and cases:
        print("field_call_turn_matrix OK")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
