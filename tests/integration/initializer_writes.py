#!/usr/bin/env python3
"""A global written by code of an initializer (#4279).

The initializer of a global runs once, before `main`. The body of a lambda
in it runs whenever what holds the lambda is called, a task in it runs
beside what follows, and what an initializer does after another one started
a task runs beside that task. A task that reads a global such code writes is
E0380, as when a function writes it.

Three parts: ways to write a global by what holds the code, each beside the
same program with a function; programs that are written out, good ones too;
and a package of several files where only the file with the initializer is
edited, so that a warm cache must give what a cold check gives.

Usage: initializer_writes.py IRONC IRON
"""
import os
import re
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

C = """object C {
    pub var n: Int
    init(n: Int) {
        self.n = n
    }
    pub func bump() {
        self.n = self.n + 1
    }
}
"""
SHAPE = """interface S {
    readonly func area() -> Int
}
object Q impl S {
    val s: Int
    readonly func area() -> Int {
        return self.s
    }
}
func mk(n: Int) -> S {
    return Q(n)
}
"""
# how it is written: (declarations, the write, a read of it)
WRITES = {
    "push": ('var w: [String] = ["a"]', 'w.push("b")', "w.len()"),
    "assign": ("var w: Int = 0", "w = w + 1", "w"),
    "compound": ("var w: Int = 0", "w += 1", "w"),
    "element": ("var w: [Int] = [1, 2]", "w[0] = 5", "w.len()"),
    "field": (C + "var w: C = C(1)", "w.n = 7", "w.n"),
    "method": (C + "var w: C = C(1)", "w.bump()", "w.n"),
    "varparam": ("func inc(var k: Int) {\n    k = k + 1\n}\nvar w: Int = 0", "inc(w)", "w"),
    "take": (SHAPE + "var w: S? = mk(1)", 'val m = w.take()\n    println("{m != null}")',
             "one(w == null)"),
    "map": ("var w: Map[Int, Int] = Map[Int, Int]()", "w.put(1, 3)", "w.len()"),
    "handle": (C + "var w: shared C = shared C(1)", "w = shared C(2)", "w.n"),
    "behind": (C + "val w: shared C = shared C(1)", "w.n = w.n + 1", "w.n"),
}
# what holds the code: (declaration, the call)
HOLDERS = {
    "func": ("func run() {\n    %s\n}", "run()"),
    "val": ("val run: func() -> Void = func() {\n    %s\n}", "run()"),
    "var": ("var run: func() -> Void = func() {\n    %s\n}", "run()"),
    "untyped": ("val run = func() {\n    %s\n}", "run()"),
    "list": ("val runs: [func() -> Void] = [func() {\n    %s\n}]", "runs[0]()"),
    "object": ("object H {\n    pub val f: func() -> Void\n}\nval h: H = H(func() {\n    %s\n})",
               "h.f()"),
    "tuple": ("val (run, other) = (func() {\n    %s\n}, 3)", "run()"),
    "nested": ("val run: func() -> Void = func() {\n    val inner = func() {\n    %s\n    }\n"
               "    inner()\n}", "run()"),
    "passed": ("func keep(f: func() -> Void) -> func() -> Void {\n    return f\n}\n"
               "val run: func() -> Void = keep(func() {\n    %s\n})", "run()"),
}
READERS = {
    "callee": ("func peek() -> Int {\n    return %s\n}\n", "return peek()"),
    "direct": ("", "return %s"),
}

WORK = "func work() -> Int {\n    return n\n}\n"
LIST = 'var words: [String] = ["a"]\nfunc work() -> Int {\n    return words.len()\n}\n'
START = 'func start() -> Task[Int] {\n    val t = spawn("x") { return work() }\n    return t.take()\n}\n'
MAIN = 'func main() {\n    val t = spawn("x") { return work() }\n    %s\n    println("{await t}")\n}\n'
AWAIT = 'func main() {\n    println("{await t}")\n}\n'
POINTED = C + """var g: C = C(1)
var p: ?*C = null
%s
func main() {
    run()
    val q = p
    if q == null {
        return
    }
    val t = spawn("x") { return q.n }
    g.n = 3
    println("{await t}")
}
"""
# name: (the code expected, or None for a good program, the program)
PROGRAMS = {
    # Over before any task: these must stay accepted.
    "map_in_place": (None, "var n: Int = 0\n" + WORK + """val sq: [Int] = [1, 2].map(func(x: Int) -> Int {
    n = n + x
    return x * x
})
""" + MAIN % 'println("{sq.len()}")'),
    "callee_in_place": (None, "var n: Int = 0\n" + WORK + """func each(f: func(Int) -> Void) -> Int {
    for i in range(4) { f(i) }
    return 4
}
val k: Int = each(func(x: Int) { n = n + x })
""" + MAIN % 'println("{k}")'),
    "pop_before": (None, LIST + "val first: String? = words.pop()\n"
                   + MAIN % 'println("{first != null}")'),
    "pop_then_task": (None, LIST + "val first: String? = words.pop()\n"
                      'val t: Task[Int] = spawn("x") { return work() }\n' + AWAIT),
    "awaited_then_pop": (None, LIST + """func once() -> Int {
    val t = spawn("x") { return work() }
    return await t
}
val k: Int = once()
val first: String? = words.pop()
func main() {
    println("{k} {first != null}")
}
"""),
    "only_reads": (None, LIST + "val size: func() -> Int = func() -> Int { return words.len() }\n"
                   + MAIN % 'println("{size()}")'),
    "other_global": (None, "var n: Int = 0\nvar m: Int = 0\n" + WORK
                     + "val run: func() -> Void = func() { m = m + 1 }\n" + MAIN % "run()"),
    "own_local": (None, "val n: Int = 0\n" + WORK + """val run: func() -> Int = func() -> Int {
    var n = 1
    n = n + 1
    return n
}
""" + MAIN % 'println("{run()}")'),
    "locked": (None, """val n = Mutex(0)
func work() -> Int {
    return n.lock().get()
}
val run: func() -> Void = func() { n.lock().set(3) }
""" + MAIN % "run()"),
    # A task of an initializer, and what runs beside it.
    "task_then_pop": ("E0380", LIST + 'val t: Task[Int] = spawn("x") { return work() }\n'
                      "val first: String? = words.pop()\n" + AWAIT),
    "started_then_pop": ("E0380", LIST + START + "val t: Task[Int] = start()\n"
                         "val first: String? = words.pop()\n" + AWAIT),
    "task_then_map": ("E0380", "var n: Int = 0\n" + WORK
                      + 'val t: Task[Int] = spawn("x") { return work() }\n'
                      """val sq: [Int] = [1, 2].map(func(x: Int) -> Int {
    n = n + x
    return x
})
""" + AWAIT),
    "map_starts": ("E0380", "var n: Int = 0\n" + WORK + """val ts: [Task[Int]] = [1, 2].map(func(x: Int) -> Task[Int] {
    n = n + x
    val t = spawn("x") { return work() }
    return t.take()
})
func main() {
    println("{ts.len()}")
}
"""),
    "one_call": ("E0380", "var n: Int = 0\n" + WORK + START + """func both(f: func() -> Void, t: Task[Int]) -> Int {
    f()
    return 1
}
val k: Int = both(func() { n = n + 1 }, start())
func main() {
    println("{k}")
}
"""),
    # The callee runs the lambda beside a task of its own.
    "callee_has_task": ("E0380", "var n: Int = 0\n" + WORK + """func beside(f: func() -> Void) -> Int {
    val t = spawn("x") { return work() }
    f()
    return await t
}
func deeper(f: func() -> Void) -> Int {
    return beside(f)
}
val k: Int = deeper(func() { n = n + 1 })
func main() {
    println("{k}")
}
"""),
    "lambda_has_task": ("E0380", "var n: Int = 0\n" + WORK + """val both: func() -> Int = func() -> Int {
    val t = spawn("x") { return work() }
    n = n + 1
    return await t
}
func main() {
    println("{both()}")
}
"""),
    # What a pointer in a global may point to: a lambda assigns it.
    "pointer_by_func": ("E0379", POINTED % "func run() {\n    p = g\n}"),
    "pointer_by_lambda": ("E0379", POINTED % "val run: func() -> Void = func() { p = g }"),
}

# Who may leave a task running while the initializers go on (`put`), and who
# only looks like it. After each the same write, in an initializer of its own.
PUT = "var n: Int = 0\n" + LIST.replace("words.len()", "words.len() + n") + """var held: [Task[Int]] = []
func put() {
    val t = spawn("x") { return work() }
    held.push(t.take())
}
func await_it(x: Int) -> Int {
    val t = spawn("x") { return work() }
    return await t
}
func g1(f: func() -> Void) -> Int {
    f()
    return 1
}
interface R {
    readonly func go(f: func(Int) -> Int) -> Int
}
"""
POP = """
val first: String? = words.pop()
func main() {
    val t = spawn("y") { return work() }
    println("{await t} {held.len()} {first != null}")
}
"""
DROPS = "object O {\n    val a: Int\n    init(a: Int) {\n        self.a = a\n    }\n    drop { put() }\n}\n"
COPIES = "object V {\n    val a: Int\n    init(a: Int) {\n        self.a = a\n    }\n    copy { put() }\n}\n"
HOLDS = "object H {\n    pub val f: func() -> Void\n}\n"
STARTS = {
    "named_argument": "val k: Int = g1(put)",
    "named_in_function": "func go() -> Int {\n    return g1(put)\n}\nval k: Int = go()",
    "named_in_val": "val q: func() -> Void = put\nval k: Int = g1(q)",
    "named_in_var": "var q: func() -> Void = put\nval k: Int = g1(q)",
    "lambda_in_val": "val q: func() -> Void = func() { put() }\nval k: Int = g1(q)",
    "list_of_functions": "val fs: [func() -> Void] = [put]\nval k: Int = g1(fs[0])",
    "destructured": "val (q, z) = (func() { put() }, 1)\nval k: Int = g1(q)",
    "field": HOLDS + "func runs(h: H) -> Int {\n    h.f()\n    return 1\n}\nval h: H = H(put)\n"
             "val k: Int = runs(h)",
    "stored_then_run": "func idle() {\n}\nvar kept: func() -> Void = idle\n"
                       "func store(f: func() -> Void) -> Int {\n    kept = f\n    return 1\n}\n"
                       "func again() -> Int {\n    kept()\n    return 1\n}\n"
                       "val a: Int = store(put)\nval b: Int = again()",
    "map_named": "func launch(x: Int) -> Task[Int] {\n    val t = spawn(\"x\") { return work() }\n"
                 "    return t.take()\n}\nval ts: [Task[Int]] = [1, 2].map(launch)",
    "run_and_kept": "func kc(f: func() -> Void) -> func() -> Void {\n    f()\n    return f\n}\n"
                    "val k: func() -> Void = kc(func() { put() })",
    "two_functions": "func both(f: func() -> Void, g: func() -> Void) -> Int {\n    g()\n    f()\n"
                     "    return 1\n}\nval k: Int = both(func() { n = n + 1 }, put)",
    "interface": "object Q impl R {\n    val a: Int\n    readonly func go(f: func(Int) -> Int) -> Int {\n"
                 "        put()\n        return f(1)\n    }\n}\n"
                 "func use(r: R) -> Int {\n    return r.go(func(x: Int) -> Int { return x })\n}\n"
                 "val k: Int = use(Q(1))",
    "drop_argument": DROPS + "func eat(o: O) -> Int {\n    return 1\n}\nval k: Int = eat(O(1))",
    "drop_in_list": DROPS + "val k: Int = [O(2), O(3)].len()",
    "drop_popped": DROPS + "var os: [O] = [O(1), O(2)]\nval k: Bool = os.pop() == null",
    "copied": COPIES + "val v: V = V(1)\nval u: V = v.copy()",
    # Kept in something, taken out of it and run.
    "got_from_list": "var fs: [func() -> Void] = [put]\nval k: Int = g1(fs.get(0))",
    "got_by_method": "object W {\n    val fs: [func() -> Void]\n    readonly func one() -> func() -> Void {\n"
                     "        return self.fs.get(0)\n    }\n}\nvar w: W = W([put])\nval k: Int = g1(w.one())",
    "got_for_callee": "var fs: [func() -> Void] = [put]\n"
                      "func both(f: func() -> Void, g: func() -> Void) -> Int {\n    g()\n    f()\n"
                      "    return 1\n}\nval k: Int = both(func() { n = n + 1 }, fs.get(0))",
    "map_over_list": "val fs: [func() -> Void] = [put]\nval k: [Int] = fs.map(g1)",
    "map_lambda_over_list": "val fs: [func() -> Void] = [put]\n"
                            "val k: [Int] = fs.map(func(f: func() -> Void) -> Int {\n    f()\n    return 1\n})",
    "field_in_lambda": HOLDS + "val hs: [H] = [H(put)]\nval k: [Int] = hs.map(func(h: H) -> Int {\n"
                       "    h.f()\n    return 1\n})",
    "map_in_callee": "func all(f: func() -> Void) -> Int {\n    return [f].map(g1).len()\n}\nval k: Int = all(put)",
    "map_over_copy": "var fs: [func() -> Void] = [put]\nval k: Int = fs.copy().map(g1).len()",
    "copied_in_list": COPIES + "val v: V = V(1)\nval u: [V] = [v, v]",
}
STARTS_NONE = {
    "casts": "val k: Int = Int(3.7)\nval j: UInt8 = UInt8(3)",
    "built_in": "val k: Int = min(3, 4) + abs(0 - 4) + len(\"abc\")",
    "constructed": "object P {\n    val a: Int\n}\nval k: P = P(1)",
    "lambda_in_view": "val dbl: func(Int) -> Int = func(x: Int) -> Int { return x * 2 }\nval k: Int = dbl(3)",
    "lambda_in_list": "val fs: [func(Int) -> Int] = [func(x: Int) -> Int { return x * 2 }]\n"
                      "val k: Int = fs[0](3)",
    "only_named": "val q: func(Int) -> Int = await_it\nval k: Int = q(1)",
    "awaited_in_map": "val ks: [Int] = [1, 2].map(func(x: Int) -> Int {\n"
                      "    val t = spawn(\"x\") { return work() }\n    return await t\n})",
    "length_of_list": "val fs: [func() -> Void] = [put]\nval k: Int = fs.len()",
    "beside_function": "object Srv {\n    pub val port: Int\n    pub val on: func() -> Void\n}\n"
                       "func twice(x: Int) -> Int {\n    return x * 2\n}\n"
                       "val srv: Srv = Srv(80, put)\nval k: Int = twice(srv.port)",
    "through_interface": "object Q impl R {\n    val a: Int\n    readonly func go(f: func(Int) -> Int) -> Int {\n"
                         "        return f(1)\n    }\n}\nval q: R = Q(1)\n"
                         "val k: Int = q.go(func(x: Int) -> Int {\n    n = n + x\n    return n\n})",
}


def cells():
    for w, (decls, write, read) in WRITES.items():
        for h, (holder, call) in HOLDERS.items():
            for r, (reader, task) in READERS.items():
                src = decls + "\nfunc one(b: Bool) -> Int {\n    if b {\n        return 1\n    }\n" \
                    "    return 0\n}\n" + holder % write + "\n" + (reader % read if reader else "")
                src += 'func main() {\n    val t = spawn("r") { %s }\n    %s\n    println("{await t}")\n}\n' % (
                    task % read if "%s" in task else task, call)
                yield "%s_%s_%s" % (w, h, r), "E0380", src
    for name, (code, src) in PROGRAMS.items():
        yield name, code, src
    for name, text in STARTS.items():
        yield "starts_" + name, "E0380", PUT + text + POP
    for name, text in STARTS_NONE.items():
        # `put` keeps a task, but nothing here runs it.
        yield "none_" + name, None, PUT + text + POP


def check(tool, args, cwd=None, env=None):
    p = subprocess.run([tool] + args, capture_output=True, text=True, cwd=cwd, env=env, timeout=300)
    return p.returncode, sorted(set(re.findall(r"error\[(E\d+)\]", p.stdout + p.stderr)))


def judge(ironc, work, cell):
    name, want, src = cell
    path = os.path.join(work, name + ".iron")
    with open(path, "w") as f:
        f.write(src)
    bad = []
    rc, codes = check(ironc, ["check", "--borrow-check=off", path])
    if rc or codes:
        bad.append("%s: off: %d %s" % (name, rc, codes))
    for mode in "on", "strict":
        rc, codes = check(ironc, ["check", "--borrow-check=" + mode, path])
        # A race with a local of the program is E0379 beside it.
        ok = want in codes and set(codes) <= {"E0379", "E0380"} and rc == 1 if want else not rc and not codes
        if not ok:
            bad.append("%s: %s: wanted %s, got %d %s" % (name, mode, want, rc, codes))
    return bad


def edited(iron, work):
    """Only the file with the initializer changes, and no position in it. The
    function with the task names neither the writer nor what it is kept in.
    (`build` asks the table of results, `check` the one of files.)"""
    env = dict(os.environ, IRON_BORROW_CACHE_MIN_FUNCS="0")
    peek = {
        "write": "pub func peek() -> Int {\n    return n\n}\n"
                 'pub func go() -> Int {\n    val t = spawn("x") { return peek() }\n'
                 "    return await t\n}\n",
        "pointer": "pub func go() -> Int {\n    val q = p\n    if q == null {\n        return 0\n    }\n"
                   '    val t = spawn("x") { return q.n }\n    g.n = 3\n    return await t\n}\n',
    }
    state = {
        "write": "pub var n: Int = 0\npub var m: Int = 0\n%s { %s = 1 }\n",
        "pointer": "pub " + C + "pub var g: C = C(1)\npub var h: C = C(2)\npub var p: ?*C = null\n%s { p = %s }\n",
    }
    steps = {"write": (("m", None), ("n", "E0380"), ("m", None), ("n", "E0380")),
             "pointer": (("h", None), ("g", "E0379"), ("h", None), ("g", "E0379"))}
    holders = {"func": "pub func run()", "val": "pub val run: func() -> Void = func()"}
    def package(one):
        kind, h = one
        holder, bad = holders[h], []
        pkg = os.path.join(work, "pkg_%s_%s" % (kind, h))
        os.makedirs(os.path.join(pkg, "src"))
        files = {"iron.toml": '[package]\nname = "edited"\nversion = "0.1.0"\nborrow_check = "on"\n',
                 "src/main.iron": 'func main() {\n    run()\n    println("{go()}")\n}\n',
                 "src/peek.iron": peek[kind]}
        for f, text in files.items():
            with open(os.path.join(pkg, f), "w") as out:
                out.write(text)
        for i, (what, want) in enumerate(steps[kind]):
            with open(os.path.join(pkg, "src/state.iron"), "w") as out:
                out.write(state[kind] % (holder, what))
            for args in ["build"], ["check"], ["check", "--no-borrow-cache"]:
                rc, codes = check(iron, args, pkg, env)
                if codes != ([want] if want else []) or bool(rc) != bool(want):
                    bad.append("edit %s %s, step %d, %s: wanted %s, got %d %s"
                               % (kind, h, i, " ".join(args), want, rc, codes))
        return bad

    with ThreadPoolExecutor(max_workers=4) as pool:
        every = [(kind, h) for kind in state for h in holders]
        return [b for r in pool.map(package, every) for b in r]


def main():
    ironc, iron = (os.path.abspath(a) for a in sys.argv[1:3])
    with tempfile.TemporaryDirectory(prefix="iron-initwrites-") as work:
        all_cells = list(cells())
        with ThreadPoolExecutor(max_workers=int(os.environ.get("IRON_TEST_JOBS", "4"))) as pool:
            bad = [b for r in pool.map(lambda c: judge(ironc, work, c), all_cells) for b in r]
        bad += edited(iron, work)
    for b in bad[:60]:
        print(b)
    print("initializer_writes: %d programs, %d wrong" % (len(all_cells), len(bad)))
    if not bad:
        print("initializer_writes OK")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
