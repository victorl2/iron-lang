#!/usr/bin/env python3
"""The matrix of #2453: does a call change what it is called on, asked by
the thread rule for every kind of method and every way to name the value.

Columns, the method: every method of a list, a map, a set and a
StringBuilder in METHODS of borrow_builtins.c, and the methods of a small
interface, of an object and of a `Hasher`, whose state is behind a handle
only native code reads.
Rows, how the value is named: ROWS below.

    truth   each method is run once, and what its receiver holds is printed
            before and after: the table must say that a method changes its
            receiver exactly when it does. Built without the checker, which
            refuses some of these programs.
    turns   a function the turns of a parallel `for` call makes the call on
            a global: E0380 for a change, in every mode (with
            --borrow-check=on and strict only where the global is written
            under another name by a method that writes one element, which
            may be the turn's own, #3788), and nothing for a read.
    task    a task and the code beside it make the call: an error of the
            checked modes for a change, and nothing for a read of a value
            that both only read.

A method added to METHODS fails this test until it has a call in CALLS, and
one added to the type checker alone is no method (E0220).

Usage: receiver_writes_matrix.py IRONC REPOSITORY [--keep DIR] [--race OTHER]

`--race OTHER` has a task and the code beside it make each change, builds
that with a compiler that accepts it and the thread sanitizer, and says
which of the calls it saw race: not a part of the test.
"""
import concurrent.futures
import os
import re
import subprocess
import sys
import tempfile

KINDS = {
    "L":  dict(type="[Int]", new="[3, 1, 2]", show="{R.len()} {R[0]}"),
    "M":  dict(type="Map[Int, Int]", new="table()", show="{R.len()} {R.get_or(7, 0)}"),
    "S":  dict(type="Set[Int]", new="items()", show="{R.len()} {R.has(7)}"),
    "SB": dict(type="StringBuilder", new="StringBuilder.new()", show="{R.len()}",
               first="r.push_str(\"ab\")"),
    "I":  dict(type="Act", new="Counter()", show="{R.count()}"),
    "O":  dict(type="Counter", new="Counter()", show="{R.count()}"),
    "H":  dict(type="Hasher", new="Hasher.new(HashAlgorithm.Sha256)", show=None),
}

# The call of the method on the value R.
CALLS = {
    "L": {
        "len": "val q = R.len()", "get": "val q = R.get(0)", "get_unchecked": "val q = R.get_unchecked(0)",
        "contains": "val q = R.contains(1)", "copy": "val q = R.copy()",
        "view": "val q = R.view().len()", "map": "val q = R.map(func(x: Int) -> Int { return x + 1 })",
        "filter": "val q = R.filter(func(x: Int) -> Bool { return x > 1 })",
        "reduce": "val q = R.reduce(0, func(a: Int, x: Int) -> Int { return a + x })",
        "forEach": "R.forEach(func(x: Int) -> Void { val y = x })", "sum": "val q = R.sum()",
        "push": "R.push(7)", "pop": "val q = R.pop()", "set": "R.set(0, 7)",
        "set_unchecked": "R.set_unchecked(0, 7)", "insert": "R.insert(0, 7)", "remove": "R.remove(0)",
        "clear": "R.clear()", "reverse": "R.reverse()", "sort": "R.sort()", "take": "val q = R.take()",
        "view_mut": "val v = R.view_mut()\n    v[0] = 7", "spare": "val v = R.spare(4)\n    v[0] = 7",
        "commit": "val v = R.spare(4)\n    v[0] = 7\n    R.commit(1)", "free": "R.free()",
    },
    "M": {
        "len": "val q = R.len()", "get": "val q = R.get(1)", "get_or": "val q = R.get_or(9, 0)",
        "find": "val q = R.find(1)", "has": "val q = R.has(1)", "keys": "val q = R.keys()",
        "values": "val q = R.values()", "copy": "val q = R.copy()", "put": "R.put(7, 1)",
        "remove": "val q = R.remove(1)", "clear": "R.clear()", "take": "val q = R.take()",
    },
    "S": {
        "len": "val q = R.len()", "has": "val q = R.has(1)", "values": "val q = R.values()",
        "copy": "val q = R.copy()", "add": "val q = R.add(7)", "remove": "val q = R.remove(1)",
        "clear": "R.clear()", "take": "val q = R.take()",
    },
    "SB": {
        "len": "val q = R.len()", "bytes": "val q = R.bytes().len()", "push_byte": "R.push_byte(UInt8(65))",
        "push_bytes": "val s = \"abc\"\n    R.push_bytes(s.bytes())", "push_str": "R.push_str(\"abc\")",
        "push_int": "R.push_int(7)", "push_uint": "R.push_uint(UInt64(7))",
        "spare": "val v = R.spare(4)\n    v[0] = UInt8(65)", "commit": "val v = R.spare(4)\n    v[0] = UInt8(65)\n    R.commit(1)",
        "reserve": "R.reserve(4096)", "finish": "val q = R.finish()", "clear": "R.clear()",
    },
    "I": {"hit": "R.hit()", "touch": "R.touch()", "idle": "R.idle()", "count": "val q = R.count()"},
    "O": {"hit": "R.hit()", "touch": "R.touch()", "idle": "R.idle()", "count": "val q = R.count()"},
    "H": {"update": "R.update(\"x\")", "finish": "val q = R.finish()"},
}
# What the methods that are not built in do. `idle` is not `readonly` and
# changes nothing: a function's summary says so.
DECLARED = {"I": {"hit": True, "touch": True, "idle": False, "count": False},
            "O": {"hit": True, "touch": True, "idle": False, "count": False},
            "H": {"update": True, "finish": True}}
# A change that the value does not show.
UNSEEN = {
    ("L", "spare"): "makes and writes room past the end",
    ("L", "free"): "the storage is released", ("SB", "spare"): "makes and writes room past the end",
    ("SB", "reserve"): "makes room",
}

HEAD = """import crypto
interface Act {
    func hit()
    func touch()
    func idle()
    readonly func count() -> Int
}
object Counter impl Act {
    var n: Int
    var xs: [Int]
    init() {
        self.n = 0
        self.xs = []
    }
    func hit() { self.n += 1 }
    func touch() { self.xs.push(1) }
    func idle() { val m = self.n }
    readonly func count() -> Int { return self.n + self.xs.len() }
}
object Other impl Act {
    var n: Int
    init() { self.n = 0 }
    func hit() { self.n += 2 }
    func touch() { self.n += 3 }
    func idle() {}
    readonly func count() -> Int { return self.n }
}
func table() -> Map[Int, Int] {
    var m = Map[Int, Int]()
    m.put(1, 2)
    return m
}
func items() -> Set[Int] {
    var s = Set[Int]()
    val had = s.add(1)
    return s
}
"""

# Methods that write the element they are told: under another name an error of
# the checked modes only.
ONE_ELEMENT = {"set", "set_unchecked"}
# row: (what is declared, the value in the call, before the call, kinds,
# a write under another name)
ROWS = {
    "global":  ("var g_{m}: {T} = {new}", "g_{m}", "", None, False),
    "field":   ("var g_{m}: Box_{K} = Box_{K}()", "g_{m}.v", "", None, False),
    "deep":    ("var g_{m}: Outer_{K} = Outer_{K}()", "g_{m}.b.v", "", None, False),
    "behind":  ("val g_{m}: shared Box_{K} = shared Box_{K}()", "g_{m}.v", "", None, False),
    "handle":  ("val g_{m}: shared {T} = shared {ctor}", "g_{m}", "", ("M", "S", "O"), False),
    "element": ("var g_{m}: [shared {T}] = [shared {ctor}]", "g_{m}[0]", "", ("M", "S", "O"), False),
    "renamed": ("val g_{m}: shared Box_{K} = shared Box_{K}()", "h.v", "val h = g_{m}\n    ", None, True),
    "second":  ("val g_{m}: shared {T} = shared {ctor}", "h", "val h = g_{m}\n    ", ("M", "S", "O"), True),
}
# A view of what a handle shares is E0370 before the thread rule is asked.
NO_VIEW = {"behind", "renamed"}
VIEWS = {("L", "view"), ("L", "view_mut"), ("L", "spare"), ("L", "commit"), ("SB", "bytes"), ("SB", "spare"),
         ("SB", "commit")}
# A `var` a task captures is judged by the tier of the method (#1829): one
# that is neither `readonly` nor `pure` may change it.
BY_TIER = {"idle"}
CTOR = {"M": "Map[Int, Int]()", "S": "Set[Int]()", "O": "Counter()"}
# Every mode is named: the first is a build without the checker, whatever the
# default is.
OFF = ["--borrow-check=off"]
MODES = (OFF, ["--borrow-check=on"], ["--borrow-check=strict"])


def boxes(kind):
    k = KINDS[kind]
    return (f"object Box_{kind} {{\n    var v: {k['type']}\n    init() {{ self.v = {k['new']} }}\n}}\n"
            f"object Outer_{kind} {{\n    var b: Box_{kind}\n    init() {{ self.b = Box_{kind}() }}\n}}\n")


def declaration(row, kind, m):
    return ROWS[row][0].format(m=m, T=KINDS[kind]["type"], K=kind, new=KINDS[kind]["new"],
                               ctor=CTOR.get(kind, ""))


def call(row, kind, m):
    _, value, before, _, _ = ROWS[row]
    return before.format(m=m) + re.sub(r"\bR\b", value.format(m=m), CALLS[kind][m])


def turns(row, kind, methods):
    out = HEAD + boxes(kind)
    for m in methods:
        out += (f"{declaration(row, kind, m)}\nfunc call_{m}(i: Int) {{\n    {call(row, kind, m)}\n}}\n"
                f"func cell_{m}() {{\n    for i in range(64) parallel {{ call_{m}(i) }}  -- CELL {m}\n}}\n")
    return out + "func main() {\n" + "".join(f"    cell_{m}()\n" for m in methods) + "}\n"


def task(row, kind, methods):
    """`row` is a binding of the function here: a `var`, or a handle the
    task takes another name for."""
    k = KINDS[kind]
    out = HEAD + boxes(kind)
    for m in methods:
        first, inside, beside = {
            "var": (f"var a: {k['type']} = {k['new']}", "a", "a"),
            "alias": (f"val a = shared {CTOR.get(kind, '')}\n    val b = a", "a", "b"),
            "list": (f"val b = shared {CTOR.get(kind, '')}\n    val a = [b]", "a[0]", "b"),
        }[row]
        c = CALLS[kind][m]
        out += (f"func cell_{m}() {{\n    {first}\n    val w = spawn(\"w\") {{  -- CELL {m}\n"
                f"    {re.sub(chr(92) + 'bR' + chr(92) + 'b', inside, c)}\n        return 1\n    }}\n"
                f"    {re.sub(chr(92) + 'bR' + chr(92) + 'b', beside, c)}\n    val done = await w\n}}  -- END {m}\n")
    return out + "func main() {\n" + "".join(f"    cell_{m}()\n" for m in methods) + "}\n"


def run(cmd, env=None):
    e = dict(os.environ, IRON_OFFLINE="1", **(env or {}))
    p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=e, timeout=300)
    return p.returncode, p.stdout.decode("utf-8", "replace")


def write(work, name, text):
    path = os.path.join(work, name + ".iron")
    with open(path, "w") as f:
        f.write(text)
    return path


def refused(ironc, path, mode):
    """{line: codes} of the errors of a check."""
    _, out = run([ironc, "check", *mode, path])
    found = {}
    for code, line in re.findall(r"error\[(E\d+)\][^\n]*\n\s*--> [^\n]*?:(\d+):\d+", out):
        found.setdefault(int(line), set()).add(code)
    return found, out


def cells_of(text):
    """{method: (first line, last line)}."""
    at, end = {}, {}
    for i, line in enumerate(text.split("\n"), 1):
        for mark, into in ((r"-- CELL (\w+)", at), (r"-- END (\w+)", end)):
            m = re.search(mark, line)
            if m:
                into[m.group(1)] = i
    return {m: (at[m], end.get(m, at[m])) for m in at}


def check_program(ironc, work, what, row, kind, table):
    methods = [m for m in CALLS[kind] if row not in NO_VIEW or (kind, m) not in VIEWS]
    text = turns(row, kind, methods) if what == "turns" else task(row, kind, methods)
    name = f"{what}_{row}_{kind}"
    path = write(work, name, text)
    failures, count = [], 0
    for mode in MODES:
        checked = mode != OFF
        found, out = refused(ironc, path, mode)
        left = dict(found)
        for m, (first, last) in cells_of(text).items():
            codes = set()
            for line in range(first, last + 1):
                codes |= left.pop(line, set())
            changes = table[kind][m]
            if what == "turns":
                want = changes and (checked or not ROWS[row][4] or m not in ONE_ELEMENT)
                right = codes == ({"E0380"} if want else set())
            else:
                want = (changes or (row == "var" and m in BY_TIER)) and checked
                # A handle both could write through is refused by its type.
                loose = checked and not changes and row != "var"
                right = (codes <= {"E0379"} if loose else codes == ({"E0379"} if want else set()))
            count += 1
            if not right:
                failures.append(f"{name} {mode[0]}: `{m}` "
                                f"{'changes' if changes else 'only reads'} its receiver, got "
                                f"{sorted(codes) or 'no error'}")
        if left:
            failures.append(f"{name} {mode[0]}: other errors {left}\n{out[:1500]}")
    return failures, count


def truth(ironc, work, kind, table):
    show = KINDS[kind]["show"]
    if not show:
        return [], 0
    out = HEAD
    for m in CALLS[kind]:
        shown = re.sub(r"\bR\b", "r", show)
        after = "" if (kind, m) in UNSEEN else f"    println(\"{m} after {shown}\")\n"
        out += (f"func one_{m}() {{\n    var r: {KINDS[kind]['type']} = {KINDS[kind]['new']}\n"
                f"    {KINDS[kind].get('first', '')}\n    println(\"{m} before {shown}\")\n    {re.sub(chr(92) + 'bR' + chr(92) + 'b', 'r', CALLS[kind][m])}\n"
                f"{after}}}\n")
    # `take`, `clear` and `free` leave no first element to show.
    out = out.replace("{r[0]}", "{first(r)}")
    out += "func first(r: [Int]) -> Int {\n    if r.len() == 0 { return -1 }\n    return r[0]\n}\n"
    out += "func main() {\n" + "".join(f"    one_{m}()\n" for m in CALLS[kind]) + "}\n"
    path = write(work, f"truth_{kind}", out)
    rc, text = run([ironc, "build", *OFF, path, "-o", path[:-5] + ".bin"])
    if rc != 0:
        return [f"truth_{kind}: does not build\n{text[:1500]}"], 0
    rc, text = run([path[:-5] + ".bin"])
    if rc != 0:
        return [f"truth_{kind}: exit {rc}\n{text[-1500:]}"], 0
    failures, count = [], 0
    for m in CALLS[kind]:
        if (kind, m) in UNSEEN:
            if not table[kind][m]:
                failures.append(f"{kind}.{m} is in UNSEEN and is no change in METHODS")
            continue
        states = [re.search(rf"^{m} {w} (.*)$", text, re.M) for w in ("before", "after")]
        if not all(states):
            failures.append(f"truth_{kind}: `{m}` printed nothing")
            continue
        did = states[0].group(1) != states[1].group(1)
        count += 1
        if did != table[kind][m]:
            failures.append(f"{kind}.{m}: the table says {'a change' if table[kind][m] else 'a read'}, "
                            f"and the receiver went from {states[0].group(1)} to {states[1].group(1)}")
    return failures, count


def read_table(repository):
    with open(os.path.join(repository, "src", "analyzer", "borrow_builtins.c")) as f:
        m = re.search(r"METHODS\[\] = \{(.*?)\n\};", f.read(), re.S)
    table = {k: dict(v) for k, v in DECLARED.items()}
    for kind, name, changes in re.findall(r'\{ (\w+), "(\w+)", (true|false) \}', m.group(1) if m else ""):
        table.setdefault(kind, {})[name] = changes == "true"
    failures = []
    for kind in KINDS:
        for name in table.get(kind, {}):
            if name not in CALLS[kind]:
                failures.append(f"the method {kind}.{name} has no call in CALLS")
        for name in CALLS[kind]:
            if name not in table.get(kind, {}):
                failures.append(f"{kind}.{name} is not in METHODS of borrow_builtins.c")
    return table, failures


def pair(row, kind, m, loops=30000):
    """A task and the code beside it make the call, over and over."""
    turn = f"for i in range({loops}) {{ call_{m}(i) }}"
    return (HEAD + boxes(kind) + f"{declaration(row, kind, m)}\nfunc call_{m}(i: Int) {{\n"
            f"    {call(row, kind, m)}\n}}\nfunc main() {{\n    val w = spawn(\"w\") {{\n"
            f"        {turn}\n        return 1\n    }}\n    {turn}\n    val done = await w\n}}\n")


def race(other, work, table):
    """Which changes the thread sanitizer sees race, built by `other`."""
    env = {"IRON_CFLAGS": "-fsanitize=thread -g -O1"}

    def one(job):
        row, kind, m = job
        path = write(work, f"race_{row}_{kind}_{m}", pair(row, kind, m))
        rc, out = run([other, "build", *OFF, path, "-o", path[:-5] + ".bin"], env)
        if rc != 0:
            return job, "not built"
        rc, out = run([path[:-5] + ".bin"], {"TSAN_OPTIONS": "halt_on_error=1"})
        os.remove(path[:-5] + ".bin")
        return job, "race" if "data race" in out else f"exit {rc}" if rc else "nothing seen"

    jobs = [(r, k, m) for r in ("global", "handle") for k in KINDS if ROWS[r][3] is None or k in ROWS[r][3]
            for m in CALLS[k] if table[k][m]]
    with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
        for job, what in pool.map(one, jobs):
            print(f"{' '.join(job):28} {what}")
    return 0


def main():
    if len(sys.argv) < 3:
        print(__doc__)
        return 2
    ironc, repository = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
    table, failures = read_table(repository)
    if failures:
        print("\n".join("FAIL: " + f for f in failures))
        return 1
    jobs = [(truth, (k, table)) for k in KINDS]
    jobs += [(check_program, ("turns", r, k, table)) for r in ROWS for k in KINDS
             if ROWS[r][3] is None or k in ROWS[r][3]]
    jobs += [(check_program, ("task", r, k, table)) for r in ("var", "alias", "list") for k in KINDS
             if r == "var" or k in CTOR]
    with tempfile.TemporaryDirectory() as temporary:
        work = temporary
        if "--keep" in sys.argv:
            work = os.path.abspath(sys.argv[sys.argv.index("--keep") + 1])
            os.makedirs(work, exist_ok=True)
        if "--race" in sys.argv:
            return race(os.path.abspath(sys.argv[sys.argv.index("--race") + 1]), work, table)
        ran = cells = 0
        with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
            for (what, _), (found, count) in zip(jobs, pool.map(lambda j: j[0](ironc, work, *j[1]), jobs)):
                failures += found
                ran += count if what is truth else 0
                cells += count if what is not truth else 0
    for f in failures:
        print("FAIL: " + f)
    if failures:
        return 1
    print(f"receiver_writes_matrix OK ({ran} methods run and as the table says, {cells} verdicts)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
