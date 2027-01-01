#!/usr/bin/env python3
"""The value of a turn of `for (k, v) in m` is the one of its entry (#4081).

The loop copies the key, and a `copy` block may make the copy equal to
another key of the map or to none. The value was looked up with that copy: a
turn had the value of another entry, or the program stopped. Each program
fills a map, loops over it with one kind of key, one place the map lies in,
one kind of value and one body, and prints what each turn has. What it must
print follows from the program alone.

    map_loop_entry_matrix.py IRONC [--jobs N] [--part K/N]
"""
import os, re, shutil, subprocess, sys, tempfile
from concurrent.futures import ThreadPoolExecutor

# Without valgrind (macOS, Windows, some Linux runners) the output and the exit
# code are still compared.
VALGRIND = shutil.which("valgrind") is not None

HEAD = """interface Shape { readonly func id() -> Int }
object Sq impl Shape { val n: Int
    val name: String
    readonly func id() -> Int { return self.n } }
object Big impl Shape { val n: Int
    val xs: [Int]
    readonly func id() -> Int { return self.n } }
nocopy object Own { val n: Int
    val name: String
    init(n: Int) { self.n = n
        self.name = text(n) }
    readonly func id() -> Int { return self.n } }
object C { var k: Int
    init(k: Int) { self.k = k }
    copy { self.k = CHANGE } }
func text(n: Int) -> String { return "a text that is too long to be kept in place {n}" }
"""

EQ = """    pure func hash() -> Int { return %s }
    pure func equals(o: Hashable) -> Bool { if o is K { return %s }
        return false } }
"""
# The number of a key is `num(k)`.
KEYS = {
    "own": ("object K impl Hashable { var k: Int\n    init(k: Int) { self.k = k }\n    copy { self.k = CHANGE }\n"
            + EQ % ("self.k", "self.k == o.k") + "func num(k: K) -> Int { return k.k }\n"),
    "one hash": ("object K impl Hashable { var k: Int\n    val s: String\n    init(k: Int) { self.k = k\n        self.s = text(1) }\n"
                 "    copy { self.k = CHANGE }\n"
                 + EQ % ("1", "self.k == o.k") + "func num(k: K) -> Int { return k.k }\n"),
    "field": ("object K impl Hashable { var c: C\n    init(k: Int) { self.c = C(k) }\n"
              + EQ % ("self.c.k", "self.c.k == o.c.k") + "func num(k: K) -> Int { return k.c.k }\n"),
    "list": ("object K impl Hashable { var xs: [C]\n    init(k: Int) { self.xs = [C(k)] }\n"
             + EQ % ("self.xs[0].k", "self.xs[0].k == o.xs[0].k") + "func num(k: K) -> Int { return k.xs[0].k }\n"),
}
# What the block does: to the number of another key, or to none.
CHANGES = {"swap": ("7 - self.k", lambda k: 7 - k), "none": ("self.k + 100", lambda k: k + 100),
           "same": ("self.k + 0", lambda k: k)}

VALUES = {
    "Int": ("Int", "%s", "v"),
    "String": ("String", "text(%s)", "v"),
    "list": ("[Int]", "[%s, 1]", "v[0]"),
    "interface": ("Shape", "Sq(%s, text(1))", "v.id()"),
    "nocopy": ("Own", "Own(%s)", "v.id()"),
}

# (declarations, statements before, the map in `main`, in the loop)
PLACES = {
    "local": ("", "var m: $M = Map()\nload(m)\n", "m", "m"),
    "global": ("var gm: $M = Map()\n", "load(gm)\n", "gm", "gm"),
    "field": ("object Box1 { var m: $M\n    init() { self.m = Map() } }\n", "var b = Box1()\nload(b.m)\n", "b.m", "b.m"),
    "shared": ("", "val m: shared $M = shared Map()\nloadh(m)\n", "m", "m"),
    "shared field": ("object Box1 { var m: $M\n    init() { self.m = Map() } }\n",
                     "val b = shared Box1()\nload(b.m)\n", "b.m", "b.m"),
    "made": ("func make() -> $M {\n    var m: $M = Map()\n    load(m)\n    return m\n}\n", "", None, "make()"),
    "made field": ("object Box1 { var m: $M\n    init() { self.m = Map() } }\n"
                   "func make() -> Box1 {\n    var b = Box1()\n    load(b.m)\n    return b\n}\n", "", None, "make().m"),
    "made handle": ("object Box1 { var m: $M\n    init() { self.m = Map() } }\nval kept = shared Box1()\n"
                    "func make() -> shared Box1 { return kept }\n", "load(kept.m)\n", None, "make().m"),
}
PLAIN = ("Int", "String", "list")      # values that are copied, so the map can be

LOOP = "for (k, v) in $m {\n    println(\"{num(k)} {%s}\")\n%s}\n"
ALL = [1, 2, 3, 4, 5, 6]

# A body and the modes it is accepted in; `verdict` says what comes of it.
BODIES = {
    "reads": ("", ("off", "on", "strict")),
    # Values put under keys that are there are seen by the turns to come.
    "puts": ("    for i in range(6) { $m.put(K(i + 1), %V(70 + i)) }\n", ("off", "on")),
    # The table grows, and its entries move.
    "grows": ("    for i in range(50) { $m.put(K(i + 1000), %V(7)) }\n", ("off", "on")),
    # An entry that left: its own turn has begun, or the program stops there.
    "removes after": ("    if seen() == 6 { $m.remove(K(1)) }\n", ("off",)),
    "clears": ("    $m.clear()\n    for i in range(6) { $m.put(K(i + 1), %V(7)) }\n", ("off",)),
    "replaced": ("    $m = Map()\n    load($m)\n", ("off",)),
    "leaves": ("    if seen() == 2 { break }\n", ("off", "on", "strict")),
    "returns": ("    if seen() == 2 { return }\n", ("off", "on", "strict")),
    # Two loops walk one table, and it grows under both.
    "nested": ("    for (p, q) in $m { if num(p) > 50 { n += 1 } }\n", ("off", "on", "strict")),
    "nested grows": ("    var c = 0\n    for (p, q) in $m {\n        c += 1\n        $m.put(K(c + n * 10 + 1000), %V(7))\n    }\n"
                     "    n += 1\n", ("off", "on")),
}


def program(key, change, value, place, body):
    typ, make, read = VALUES[value]
    decl, before, _, at = PLACES[place]
    text = BODIES[body][0].replace("%V(", "mkv(")
    loop = LOOP % (read, text)
    src = (HEAD + KEYS[key]).replace("CHANGE", CHANGES[change][0])
    src += "var n = 0\nfunc seen() -> Int {\n    n += 1\n    return n\n}\n"
    src += "func mkv(n: Int) -> %s { return %s }\n" % (typ, make % "n")
    src += "func load(var m: $M) {\n    for i in range(6) { m.put(K(i + 1), mkv((i + 1) * 10)) }\n}\n"
    src += "func loadh(m: shared $M) {\n    for i in range(6) { m.put(K(i + 1), mkv((i + 1) * 10)) }\n}\n"
    src += decl + "func run() {\n" + before + loop.replace("$m", at) + "}\nfunc main() {\n    run()\n    println(\"end\")\n}\n"
    return src.replace("$M", "Map[K, %s]" % typ)


def shown(value, n):
    return "a text that is too long to be kept in place %d" % n if value == "String" else str(n)


def verdict(change, value, place, body, code, out, err):
    once = CHANGES[change][1]
    # (The map of a field of a temporary is copied for the loop, and its keys
    # with it: the block runs once more.)
    f = (lambda k: once(once(k))) if place == "made field" else once
    got = out.split("\n")[:-1]
    done = bool(got) and got[-1] == "end"
    turns = got[:-1] if done else got
    pair = lambda k, n: "%d %s" % (f(k), shown(value, n))
    base = {pair(k, k * 10) for k in ALL}
    if code == 9:
        return "memory: " + err[:500]
    if body in ("clears", "replaced"):
        ok = not done and len(turns) == 1 and set(turns) <= base and "key not found in map" in err
    elif body in ("leaves", "returns"):
        ok = done and code == 0 and len(set(turns)) == 2 and set(turns) <= base
    elif body == "puts":
        late = {pair(k, 70 + k - 1) for k in ALL}
        ok = done and code == 0 and len(turns) == 6 and turns[0] in base and set(turns[1:]) <= late and \
            len({t.split()[0] for t in turns}) == 6
    else:
        ok = done and code == 0 and sorted(turns) == sorted(base)
    return None if ok else "exit %d\n  stdout %s\n  stderr %s" % (code, got, err[:300])


def build_and_run(ironc, where, cell, mode):
    key, change, value, place, body = cell
    name = re.sub(r"\W", "_", "_".join(cell) + "_" + mode)
    path = os.path.join(where, name + ".iron")
    with open(path, "w") as f:
        f.write(program(*cell))
    exe = os.path.join(where, name + (".exe" if os.name == "nt" else ""))
    b = subprocess.run([ironc, "build", "--borrow-check=" + mode, path, "-o", exe],
                       capture_output=True, text=True, timeout=300)
    if b.returncode:
        return "does not build: " + (b.stderr + b.stdout)[:600]
    run = [exe]
    if VALGRIND and body not in ("clears", "replaced"):      # (which abort)
        run = ["valgrind", "-q", "--error-exitcode=9", "--leak-check=full",
               "--errors-for-leak-kinds=definite"] + run
    r = subprocess.run(run, capture_output=True, text=True, timeout=300)
    os.unlink(exe)
    return verdict(change, value, place, body, r.returncode, r.stdout, r.stderr)


def cells():
    for key in KEYS:
        for change in CHANGES:
            yield key, change, "Int", "local", "reads"
    for place in PLACES:
        for value in VALUES:
            if value in PLAIN or not place.startswith("made"):
                yield "own", "swap", value, place, "reads"
    for body in BODIES:
        for key in KEYS:
            yield key, "swap", "String", "local", body
        for place, (_, _, named, _) in PLACES.items():
            if named and not (body == "replaced" and place == "shared"):
                yield "own", "none", "Int", place, body


def main():
    ironc = os.path.abspath(sys.argv[1])
    jobs = int(sys.argv[sys.argv.index("--jobs") + 1]) if "--jobs" in sys.argv else 4
    part, parts = map(int, sys.argv[sys.argv.index("--part") + 1].split("/")) if "--part" in sys.argv else (1, 1)
    every = list(dict.fromkeys(cells()))[part - 1::parts]
    bad = 0
    with tempfile.TemporaryDirectory() as where, ThreadPoolExecutor(jobs) as pool:
        runs = [(c, m, pool.submit(build_and_run, ironc, where, c, m)) for c in every for m in BODIES[c[4]][1]]
        for c, m, run in runs:
            wrong = run.result()
            if wrong:
                bad += 1
                print("FAIL %s, --borrow-check=%s\n  %s" % (", ".join(c), m, wrong))
    if bad:
        print("map_loop_entry: %d of %d programs wrong" % (bad, len(runs)))
        return 1
    print("map_loop_entry OK: %d programs, %d runs%s" % (len(every), len(runs),
          "" if VALGRIND else ", without valgrind"))
    return 0


if __name__ == "__main__":
    sys.exit(main())
