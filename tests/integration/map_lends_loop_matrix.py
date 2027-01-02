#!/usr/bin/env python3
"""A `for` loop over what a map lends, and what changes the map (#1627).

A map whose values hold an interface or a `nocopy` part lends what `get`
hands out, and a loop over it pins the table: every change of the map, a
`put` of a key that is there as well, stops the program. A map of other
values hands out a copy, and the map is free to change. Each program has one
kind of value, one place the loop reaches it by, one change and one way the
change is made. What must happen follows from the four:

  - the change is of the map that lends (or of the map the loop is over,
    when its values are lent): E0377 with the checker, and a stop at the pin
    without it, never freed memory;
  - the change is of something else, or the map hands out copies: accepted,
    and the program runs to its end.

    map_lends_loop_matrix.py IRONC [--jobs N] [--part K/N]
"""
import os, re, subprocess, sys, tempfile
from concurrent.futures import ThreadPoolExecutor

HEAD = """interface Show { readonly func show() -> String }
object Loud impl Show { val name: String
    readonly func show() -> String { return self.name } }
nocopy object Tok { val n: Int
    val xs: [Int] }
func shows(i: Int) -> [Show] { return [Loud("a name that is too long to be kept in place {i}"), Loud("b{i}")] }
func toks(i: Int) -> [Tok] {
    var l: [Tok] = []
    l.push(Tok(i, [i, 2, 3]))
    l.push(Tok(i, [i, 4, 5]))
    return l.take()
}
func inner(i: Int) -> Map[String, Tok] {
    var m = Map[String, Tok]()
    m.put("b", Tok(i, [i, 2, 3]))
    m.put("c", Tok(i, [i, 4, 5]))
    return m.take()
}
func texts(i: Int) -> [String] { return ["a text that is too long to be kept in place {i}", "b{i}"] }
func plain(i: Int) -> Map[String, String] {
    var m = Map[String, String]()
    m.put("b", "a text that is too long to be kept in place {i}")
    m.put("c", "c{i}")
    return m.take()
}
func run(f: func() -> Void) { f() }
"""

# type, a value, the variables of a loop over it, what reads them, lent
VALUES = {
    "interface list": ("[Show]", "shows(%d)", "s", "println(s.show())", True),
    "nocopy list": ("[Tok]", "toks(%d)", "t", 'println("{t.xs[0]}")', True),
    "nocopy map": ("Map[String, Tok]", "inner(%d)", "(k, t)", 'println("{k} {t.xs[0]}")', True),
    "text list": ("[String]", "texts(%d)", "s", "println(s)", False),
    "text map": ("Map[String, String]", "plain(%d)", "(k, s)", 'println("{k} {s}")', False),
}

# The place of the map: declarations, how `main` makes it, its name, whether
# another function can name it, and the name of a twin beside it.
PLACES = {
    "local": ("", "    var m: MAP = Map()\n    var other: MAP = Map()\n", "m", "other"),
    "global": ("var m: MAP = Map()\nvar other: MAP = Map()\n", "", "m", "other"),
    "field": ("nocopy object Box2 { var m: MAP\n    var other: MAP\n"
              "    init() { self.m = Map()\n        self.other = Map() } }\n",
              "    var b = Box2()\n", "b.m", "b.other"),
    "element": ("", "    var ms: [MAP] = []\n    ms.push(Map())\n    var other: MAP = Map()\n",
                "ms[0]", "other"),
    "handle": ("nocopy object Box2 { var m: MAP\n    var other: MAP\n"
               "    init() { self.m = Map()\n        self.other = Map() } }\n",
               "    val b = shared Box2()\n", "b.m", "b.other"),
}

# A statement on the map `M`; the last says whether it changes the table.
CHANGES = {
    "none": ("", False),
    "read": ("println(\"{M.len()} {M.has(\\\"a\\\")}\")", False),
    "remove": ("M.remove(\"a\")", True),
    "remove other": ("M.remove(\"q\")", True),
    "clear": ("M.clear()", True),
    "put same": ("M.put(\"a\", NEW)", True),
    "put new": ("M.put(\"z\", NEW)", True),
    "assign": ("M = Map()", True),
    "take": ("println(\"{M.take().len()}\")", True),
}

# How the change is made: declarations, the statement of the body.
WAYS = {
    "body": ("", "STMT"),
    "function": ("func change(var x: MAP) { XSTMT }\n", "change(M)"),
    "function twice": ("func deep(var x: MAP) { XSTMT }\nfunc change(var x: MAP) { deep(x) }\n", "change(M)"),
    "closure": ("", "run(func() { STMT })"),
    "named closure": ("", "act()"),
    "twin": ("", "TWIN"),
}


def program(value, place, change, way):
    ty, make, names, use, lent = VALUES[value]
    decls, setup, m, twin = PLACES[place]
    stmt, changes = CHANGES[change]
    wdecls, body = WAYS[way]
    if way == "named closure":
        setup += "    val act = func() { STMT }\n"
        setup, tail = setup.rsplit("    val act", 1)
        after = "    val act" + tail
    else:
        after = ""
    fill = "    %s.put(\"a\", %s)\n    %s.put(\"q\", %s)\n    %s.put(\"a\", %s)\n" % (
        m, make % 1, m, make % 3, twin, make % 5)
    text = (HEAD + decls + wdecls + "func main() {\n" + setup + fill + after
            + "    for %s in %s.get(\"a\") {\n        %s\n        %s\n    }\n" % (names, m, body, use)
            + "    println(\"end\")\n}\n")
    text = text.replace("XSTMT", re.sub(r"\bM\b", "x", stmt) if stmt else "println(\"{x.len()}\")")
    text = text.replace("TWIN", re.sub(r"\bM\b", twin, stmt)).replace("STMT", stmt)
    text = re.sub(r"\bM\b", m, text).replace("NEW", make % 7).replace("MAP", "Map[String, %s]" % ty)
    return text, changes and lent and way != "twin"


def cells():
    for v in VALUES:
        for p in PLACES:
            for c in CHANGES:
                for w in WAYS:
                    if c == "none" and w != "body":
                        continue
                    if not VALUES[v][4] and w not in ("body", "function"):
                        continue
                    # (A closure that is bound may not borrow a local map, E0328.)
                    if w == "named closure" and p not in ("global", "handle"):
                        continue
                    yield v, p, c, w


def check(ironc, cell, tmp):
    text, wrong = program(*cell)
    name = os.path.join(tmp, "_".join(cell).replace(" ", "-"))
    src, exe = name + ".iron", name + (".exe" if os.name == "nt" else "")
    with open(src, "w") as f:
        f.write(text)
    errors = []
    for mode in ("on", "strict"):
        r = subprocess.run([ironc, "check", "--borrow-check=" + mode, src], capture_output=True, text=True)
        codes = sorted(set(re.findall(r"error\[(E\d+)\]", r.stdout + r.stderr)))
        want = ["E0377"] if wrong else []
        if codes != want or (r.returncode != 0) != wrong:
            errors.append("%s: %s, not %s" % (mode, codes or r.returncode, want or "accepted"))
    r = subprocess.run([ironc, "build", "--borrow-check=off", src, "-o", exe], capture_output=True, text=True)
    if r.returncode:
        return cell, errors + ["off does not build: " + (r.stdout + r.stderr)[:400]]
    r = subprocess.run([exe], capture_output=True, text=True, timeout=60)
    ran = r.returncode == 0 and r.stdout.endswith("end\n")
    stopped = r.returncode != 0 and "list changed while a pointer to one of its elements is in use" in r.stderr + r.stdout
    if wrong and not stopped:
        errors.append("off: exit %d, not a stop at the pin" % r.returncode)
    if not wrong and not ran:
        errors.append("off: exit %d %s" % (r.returncode, r.stderr[-200:]))
    os.remove(exe)
    return cell, errors


def main():
    ironc = sys.argv[1]
    jobs, part, parts = 2, 1, 1
    if "--jobs" in sys.argv:
        jobs = int(sys.argv[sys.argv.index("--jobs") + 1])
    if "--part" in sys.argv:
        part, parts = map(int, sys.argv[sys.argv.index("--part") + 1].split("/"))
    todo = [c for i, c in enumerate(cells()) if i % parts == part - 1]
    bad = 0
    with tempfile.TemporaryDirectory() as tmp, ThreadPoolExecutor(jobs) as pool:
        for cell, errors in pool.map(lambda c: check(ironc, c, tmp), todo):
            if errors:
                bad += 1
                print("FAIL %s: %s" % (" / ".join(cell), "; ".join(errors)))
    print("%d programs, %d wrong" % (len(todo), bad))
    if not bad:
        print("map_lends_loop OK")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
