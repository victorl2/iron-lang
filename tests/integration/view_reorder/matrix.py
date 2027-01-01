#!/usr/bin/env python3
"""A view whose bytes are given to another value where they are (#3081).

`reverse()`, `sort()`, `sort_by()`, the `insert()` of a bounded vector, an element that is
assigned in a list kept in columns, `StringBuilder.clear()`: nothing is freed
and no buffer moves, so a view of bytes that lie in an element itself (the text
of a short String) goes on with those of another value. Each cell is

  source   what the view is of, and how the values are kept
  change   what is done to it
  route    `named`: a function that is called makes the change. The checker
           sees it, and the program is an error of every build (E0377)
           `value`: a function value makes it, which no rule follows: the
           program stops before the view is read again
           `task`: a task makes it, whose handle is kept in a list
           `lent`: the element is given to a function that returns a view of
           it, and the change is made while that call runs (LENT)

and a change that leaves the bytes of the view where they are, or takes them
along in a buffer of their own, is accepted and runs with the right output. No
cell makes an invalid read or write.

Usage: matrix.py IRONC [--jobs N] [--only TEXT] [--part K/N] [--release]
"""
import os
import re
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

HEAD = '''func s(i: Int) -> String { return "s{i}" }
func long(i: Int) -> String { return "text number {i} long enough for the heap" }
object Row {
    val text: String
    val n: Int
}
object Deep {
    val pair: [String; 2]
    val maybe: String?
    val both: (Int, String)
}
object Holder {
    val items: [String]
    val nums: [Int]
    val cells: [Int; 3]
}
object ByteRow {
    val raw: [UInt8; 3]
    val text: String
}
object Small { val xs: [String; <=3] }
object Few { val xs: [Int; <=3] }
object Built {
    var sb: StringBuilder
    init() { self.sb = StringBuilder() }
}
enum Tag { Named(String), None }
var downs: Int = 0
func down() -> Int {
    downs -= 1
    return downs
}
func deep(i: Int) -> Deep { return Deep([s(i), s(i + 1)], s(i + 2), (i, s(i + 3))) }
func put(var to: Row, text: String) { to = Row(text, 1) }
func holder(i: Int) -> Holder { return Holder([s(i), s(i + 1)], [i, i + 1], [i, i + 1, i + 2]) }
func small(i: Int, n: Int) -> Small {
    var xs: [String; <=3] = []
    for k in range(n) { xs.push(s(i + k)) }
    return Small(xs)
}
func raw(i: Int) -> ByteRow { return ByteRow([UInt8(1), UInt8(2), UInt8(3)], s(i)) }
'''

TEXT = ("View[UInt8]", "v.to_string()")
WORDS = ("View[String]", "v[0]")
NUMBERS = ("View[Int]", '"{v[0]}"')
RAW = ("View[UInt8]", '"{v[0]}"')

# name: (declaration of the globals, the view, its type and how it is read,
#        what it reads, {change: (statements, does it end the view)})
LIST = "var g: [String] = [s(1), s(3), s(2)]"
BOUNDED = "var g: [String; <=4] = [s(1), s(3), s(2)]"
FIXED = "var g: [String; 3] = [s(1), s(3), s(2)]"
SOURCES = {
    # (A view of an array of fixed size reads what its slots hold.)
    "slots": ("var g: Deep = deep(1)", "g.pair.view()", WORDS, "s1", {
        "assign": ("g = deep(1)", False)}),
    "slots_text": ("var g: Deep = deep(1)", "g.pair[0].bytes()", TEXT, "s1", {
        "assign": ("g = deep(4)", True)}),
    # (Nothing moves, which the rule does not know.)
    "in_order": ("var g: [String] = [s(1), s(2), s(2), s(3)]", "g[0].bytes()", TEXT, "s1", {
        "sort": ("g.sort()", "rule")}),
    "list": (LIST, "g[0].bytes()", TEXT, "s1", {
        "reverse": ("g.reverse()", True),
        "insert": ("val p = g.pop() g.insert(0, p)", True),
        "assign": ("g[0] = s(9)", True),
        "len": ("println(\"{g.len()}\")", False),
    }),
    "list_second": (LIST, "g[1].bytes()", TEXT, "s3", {
        "sort": ("g.sort()", True),
        "insert": ("val p = g.pop() g.insert(1, p)", True),
        "remove": ("val p = g.remove(0)", True),
    }),
    # (The rule does not tell elements apart; the stop does.)
    "list_middle": (LIST, "g[1].bytes()", TEXT, "s3", {"reverse": ("g.reverse()", "rule")}),
    "list_long": ("var g: [String] = [long(1), long(2)]", "g[0].bytes()", TEXT,
                  "text number 1 long enough for the heap", {"reverse": ("g.reverse()", "rule")}),
    "list_whole": (LIST, "g.view().slice(1, 2)", WORDS, "s3", {"reverse": ("g.reverse()", False)}),
    "numbers": ("var g: [Int] = [5, 5]", "g.view()", NUMBERS, "5", {
        "reverse": ("g.reverse()", False), "sort": ("g.sort()", False)}),
    "bounded": (BOUNDED, "g[1].bytes()", TEXT, "s3", {
        "sort": ("g.sort()", True),
        "insert": ("g.insert(0, s(9))", True),
        "remove": ("val p = g.remove(0)", True),
        "pop_push": ("val p = g.pop() val q = g.pop() g.push(s(9))", True),
        "insert_behind": ("g.insert(2, s(9))", "rule"),
        "push": ("g.push(s(9))", False),
        "clear": ("g.clear()", True),
    }),
    "bounded_whole": (BOUNDED, "g.view()", WORDS, "s1", {
        "remove": ("val p = g.remove(0)", True),
        "assign_short": ("g = [s(9)]", True),
        "push": ("g.push(s(9))", False),
    }),
    "fixed": (FIXED, "g[0].bytes()", TEXT, "s1", {
        "reverse": ("g.reverse()", True), "assign": ("g = [s(7), s(8), s(9)]", True)}),
    "field": ("var g: [Row] = [Row(s(1), 1), Row(s(2), 2)]", "g[0].text.bytes()", TEXT, "s1", {
        "reverse": ("g.reverse()", True), "assign": ("g[0] = Row(s(9), 1)", True)}),
    "columns": ("var g: [Row, layout: soa] = [Row(s(1), 1), Row(s(2), 2)]", "g[0].text.bytes()", TEXT,
                "s1", {
        "reverse": ("g.reverse()", True),
        "assign": ("g[0] = Row(s(9), 1)", True),
        "set": ("g.set(0, Row(s(9), 1))", True),
        "remove": ("val p = g.remove(0)", True),
        "insert": ("val p = g.pop() g.insert(0, p)", True),
        "clear": ("g.clear()", True),
    }),
    # (A `var` parameter is assigned by one function wherever the row lies, in
    # a program that keeps rows of its type in columns.)
    "columns_var": ("var g: [Row, layout: soa] = [Row(s(1), 1), Row(s(2), 2)]", "g[0].text.bytes()", TEXT,
                    "s1", {"assign": ("put(g[0], s(9))", True)}),
    "beside_columns": ("var held: [Row, layout: soa] = [Row(s(5), 5)]\nvar g: Row = Row(s(1), 1)",
                       "g.text.bytes()", TEXT, "s1", {
        "assign": ("g = Row(s(9), 1)", True), "var": ("put(g, s(9))", True)}),
    "columns_other": ("var g: [Row, layout: soa] = [Row(s(1), 1), Row(s(2), 2)]", "g[0].text.bytes()",
                      TEXT, "s1", {"assign": ("g[1] = Row(s(9), 1)", "rule")}),
    "inner": ("var g: [[String; 2]] = [[s(1), s(2)], [s(3), s(4)]]", "g[0][1].bytes()", TEXT, "s2", {
        "reverse": ("g.reverse()", True), "assign": ("g[0] = [s(8), s(9)]", True)}),
    "deep_pair": ("var g: [Deep] = [deep(1), deep(5)]", "g[0].pair[1].bytes()", TEXT, "s2", {
        "reverse": ("g.reverse()", True), "assign": ("g[0] = deep(5)", True)}),
    "small": ("var g: [Small] = [small(1, 3), small(5, 1)]", "g[0].xs.view()", WORDS, "s1", {
        "reverse": ("g.reverse()", True), "assign": ("g[0] = small(5, 1)", True)}),
    "small_text": ("var g: [Small] = [small(1, 3), small(5, 1)]", "g[0].xs[1].bytes()", TEXT, "s2", {
        "reverse": ("g.reverse()", True), "assign": ("g[0] = small(5, 2)", True)}),
    # What an element owns in a buffer of its own goes along with it.
    "own_list": ("var g: [Holder] = [holder(1), holder(5)]", "g[0].items.view()", WORDS, "s1", {
        "reverse": ("g.reverse()", False)}),
    "own_text": ("var g: [Holder] = [holder(1), holder(5)]", "g[0].items[0].bytes()", TEXT, "s1", {
        "reverse": ("g.reverse()", False),
        "reverse_items": ("var xs = g[0].items.copy() xs.reverse()", False)}),
    "own_row": ("var g: [[String]] = [[s(1), s(2)], [s(3)]]", "g[0][0].bytes()", TEXT, "s1", {
        "reverse": ("g.reverse()", False), "reverse_row": ("g[0].reverse()", True)}),
    "own_builder": ("var g: [Built] = [Built(), Built()]", "g[0].sb.bytes()", TEXT, "s1", {
        "reverse": ("g.reverse()", False),
        "clear": ("g[0].sb.clear() g[0].sb.push_str(\"xx\")", True)}),
    "builder": ("var g: StringBuilder = StringBuilder()", "g.bytes()", TEXT, "s1", {
        "clear": ("g.clear() g.push_str(\"xx\")", True)}),
    # Bytes that are no text: the view reads the array that is there.
    "raw": ("var g: [ByteRow] = [raw(1), raw(1)]", "g[0].raw.view()", RAW, "1", {
        "reverse": ("g.reverse()", False), "assign": ("g[0] = raw(1)", False)}),
    "raw_text": ("var g: [ByteRow] = [raw(1), raw(2)]", "g[0].text.bytes()", TEXT, "s1", {
        "reverse": ("g.reverse()", True), "assign": ("g[0] = raw(2)", True)}),
    "few": ("var g: [Few] = [Few([1, 2]), Few([1, 2])]", "g[0].xs.view()", NUMBERS, "1", {
        # (The row that comes may be shorter, #3167; this one is not.)
        "reverse": ("g.reverse()", "rule")}),
    "few_shorter": ("var g: [Few] = [Few([1, 2, 3]), Few([1])]", "g[0].xs.view()", NUMBERS, "1", {
        "reverse": ("g.reverse()", True)}),
    "few_columns": ("var g: [Few, layout: soa] = [Few([1, 2, 3]), Few([1])]", "g[0].xs.view()", NUMBERS, "1", {
        "reverse": ("g.reverse()", True)}),
    "small_columns": ("var g: [Small, layout: soa] = [small(1, 3), small(5, 1)]", "g[0].xs.view()", WORDS, "s1", {
        "reverse": ("g.reverse()", True)}),
    "raw_columns": ("var g: [ByteRow, layout: soa] = [raw(1), raw(1)]", "g[0].raw.view()", RAW, "1", {
        "reverse": ("g.reverse()", False)}),
    # (A bounded vector that gets shorter, #3167: here for library.py, the
    # rest of it is ../bounded_shorter/matrix.py.)
    "counted": ("var g: [Int; <=4] = [1, 2, 3]", "g.view()", NUMBERS, "1", {
        "pop": ("val last = g.pop()", True), "assign": ("g = [1]", True),
        "push": ("g.push(1)", False), "same": ("g = [1, 2, 3]", "rule")}),
    "other": (LIST + "\nvar h: [String] = [s(1), s(2)]", "g[0].bytes()", TEXT, "s1", {
        "reverse": ("h.reverse()", False), "sort": ("h.sort()", False)}),
}
# A sort_by() whose keys count down puts the elements in the order a reverse()
# does, and ends the same views (#4113).
for _decl, _, _, _, _changes in SOURCES.values():
    _list = re.search(r"var g: \[(\w+|\[.*?\])(?:, layout: soa)?\] =", _decl)
    if _list and _changes.get("reverse", ("",))[0] == "g.reverse()":
        _changes["sort_by"] = ("g.sort_by(func(e: %s) -> Int { return down() })" % _list.group(1),
                               _changes["reverse"][1])
# (The start of a builder is an element of the sources that need one.)
SETUP = {"own_builder": "g[0].sb.push_str(\"s1\")", "builder": "g.push_str(\"s1\")"}
ROUTES = ("named", "value", "task")
# An element that is lent for the view the call returns: the declaration of the
# list, the type of the parameter, the argument, the view the function returns
# and how it is read, and what it reads.
LENT = {
    "text": (LIST, "String", "g[0]", "t.bytes()", TEXT, "s1"),
    "bounded": (BOUNDED, "String", "g[0]", "t.bytes()", TEXT, "s1"),
    "fixed": (FIXED, "String", "g[0]", "t.bytes()", TEXT, "s1"),
    "field": ("var g: [Row] = [Row(s(1), 1), Row(s(3), 3)]", "String", "g[0].text",
              "t.bytes()", TEXT, "s1"),
    "pair": ("var g: [Deep] = [deep(1), deep(3)]", "[String; 2]", "g[0].pair", "t[1].bytes()",
             TEXT, "s2"),
    "pair_words": ("var g: [Deep] = [deep(1), deep(3)]", "[String; 2]", "g[0].pair", "t.view()",
                   WORDS, "s1"),
    "small": ("var g: [Small] = [small(1, 2), small(3, 3)]", "[String; <=3]", "g[0].xs",
              "t[0].bytes()", TEXT, "s1"),
    "held_view": (LIST, "String", "w[0]", "t.bytes()", TEXT, "s1"),
    "own_list": ("var g: [Holder] = [holder(1), holder(3)]", "[String]", "g[0].items",
                 "t.view()", WORDS, "s1"),
}
# Where the change is made: the parameters the function has beside the one that
# is lent, the statement before its return, and what they are given.
LENT_BY = {
    "inside": ("", "change()", ""),
    "method": ("", "Turner().turn()", ""),
    "relay": ("", "", ""),
    "later": (", n: Int", "", ", turned()"),
    "lambda": (", f: func() -> Void", "f()", ", func() { g.reverse() }"),
    "function": (", f: func() -> Void", "f()", ", change"),
}
STOP = "value changed while a view of it is in use"


def cells():
    for source, (decl, make, (vtype, read), want, changes) in SOURCES.items():
        for change, (body, ends) in changes.items():
            for route in ROUTES:
                yield (source + "/" + change + "/" + route,
                       (source, decl, make, vtype, read, want, body, ends, route))


# An element of a list of interface values, which keeps the values of each type
# in an array of its own: the reading that holds the view, the change, and
# whether the view is of the bytes that are written.
SHOWN = """interface Named { func show(f: func() -> Void) }
object A impl Named {
    var text: String
    init(t: String) { self.text = t }
    func show(f: func() -> Void) {
        val v = self.text.bytes()
        println(v.to_string())
        f()
        println(v.to_string())
    }
}
object B impl Named {
    val n: Int
    func show(f: func() -> Void) { f() }
}
var g: [Named] = [A(s(1)), A(s(3)), B(2)]
"""
ROUND = """for x in g {
        if x is A {
            val v = x.text.bytes()
            println(v.to_string())
            f()
            println(v.to_string())
        }
        break
    }"""
SHOW = {
    "receiver": ("g[0].show(f)", "g[0] = A(s(2))", "s1", True),
    "var": ("lend(g[0], f)", "g[0] = A(s(2))", "s1", True),
    "other_row": ("g[1].show(f)", "g[0] = A(s(2))", "s3", False),
    "round": (ROUND, "g[0] = A(s(2))", "s1", False),
    "round_leaves": (ROUND, "g[0] = B(7)\n    g.push(A(s(8)))\n    g[1] = A(s(9))", "s1", False),
}


def shown_cells():
    for name, (body, change, want, ends) in SHOW.items():
        text = (HEAD + SHOWN + "func lend(var x: Named, f: func() -> Void) { x.show(f) }\n"
                + f"func change() {{\n    {change}\n}}\n"
                + f"func hold(f: func() -> Void) {{\n    {body}\n}}\n"
                + "func main() {\n    val hs: [func(func() -> Void) -> Void] = [hold]\n"
                + "    hs[0](change)\n}\n")
        yield "interface/" + name, (text, None, None, None, None, want, None, ends, "value")


def lent_cells():
    for source, (decl, ptype, arg, made, (vtype, read), want) in LENT.items():
        for by, (params, body, given) in LENT_BY.items():
            for change, ends in (("g.reverse()", source != "own_list"), ("other.reverse()", False)):
                inner = f"func h(t: {ptype}{params}) -> {vtype} {{\n"
                if by == "relay":
                    inner = (f"func h2(t: {ptype}) -> {vtype} {{\n    change()\n    return {made}\n}}\n"
                             + inner + "    return h2(t)\n}\n")
                else:
                    inner += f"    {body}\n    return {made}\n}}\n"
                text = (HEAD + decl + "\nvar other: [String] = [s(8), s(9)]\n"
                        + f"func change() {{ {change} }}\n"
                        + "object Turner { func turn() { change() } }\n"
                        + "func turned() -> Int {\n    change()\n    return 1\n}\n" + inner
                        + "func main() {\n"
                        + ("    val w = g.view()\n" if source == "held_view" else "")
                        + f"    val v = h({arg}{given.replace('g.reverse()', change)})\n"
                        + f"    println({read})\n}}\n")
                yield ("/".join(("lent", source, by, change.split(".")[0])),
                       (text, None, None, None, None, want, None, ends, "lent"))


def program(cell):
    if cell[1] is None:
        return cell[0]
    source, decl, make, vtype, read, want, body, ends, route = cell
    text = HEAD + decl + "\nfunc change() { " + "\n    ".join(split(body)) + " }\n"
    setup = SETUP.get(source, "")
    if route == "named":
        return text + f'''func main() {{
    {setup}
    val v = {make}
    println({read})
    change()
    println({read})
}}
'''
    if route == "value":
        return text + f'''func hold(f: func() -> Void) {{
    val v = {make}
    println({read})
    f()
    println({read})
}}
func main() {{
    {setup}
    val hs: [func(func() -> Void) -> Void] = [hold]
    hs[0](change)
}}
'''
    # The channel orders the change after the view is taken; the handle is
    # awaited out of a list, which ties it to no `spawn` for the check.
    return text + f'''val go = Channel[Int](1)
func start() -> Task[Int] {{
    val t = spawn("a") {{
        val n = go.recv()
        change()
        return 1
    }}
    return t.take()
}}
func main() {{
    {setup}
    var hs: [Task[Int]] = []
    hs.push(start())
    val v = {make}
    println({read})
    go.send(1)
    val r = await hs.pop()
    println({read})
}}
'''


def split(body):
    """One statement a line: each starts with `val`, `var` or a name of a global."""
    return re.split(r" (?=(?:val|var|g|h|xs)\b[ .\[](?!=|in\b))", body) if " " in body else [body]


def run_cell(ironc, flags, work, item):
    key, cell = item
    want, ends, route = cell[5], cell[7], cell[8]
    path = os.path.join(work, key.replace("/", "_") + ".iron")
    with open(path, "w") as f:
        f.write(program(cell))
    env = dict(os.environ, IRON_OFFLINE="1")
    binary = path[:-5] + ".bin"
    p = subprocess.run([ironc, "build", "--borrow-check=off", *flags, path, "-o", binary], cwd=work, env=env,
                       stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    text = p.stdout.decode(errors="replace")
    if route in ("named", "lent") and ends:
        codes = set(re.findall(r"error\[(E\d+)\]", text))
        # (A change written in the function that holds the view is E0370.)
        allowed = [{"E0377"}] + ([{"E0370"}] if key.startswith("lent/held_view/lambda") else [])
        return key, None if codes in allowed else f"expected E0377, got {sorted(codes)}\n{text}"
    if p.returncode:
        return key, "does not build:\n" + text
    p = subprocess.run(["valgrind", "-q", "--error-exitcode=77", binary], cwd=work,
                       stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    os.unlink(binary)
    err, out = p.stderr.decode(errors="replace"), p.stdout.decode(errors="replace").splitlines()
    if re.search(r"Invalid (read|write)|uninitialised", err):
        return key, "a memory error:\n" + err
    if ends is True:
        if STOP not in err or out != [want]:
            return key, f"did not stop (exit {p.returncode}), printed {out}\n{err}"
    elif p.returncode or [out[0], out[-1]] != [want, want]:
        return key, f"exit {p.returncode}, printed {out}, expected {want!r} twice\n{err}"
    return key, None


def main(argv):
    ironc = os.path.abspath(argv[1])
    opt = {"--jobs": "4", "--only": "", "--part": "0/1"}
    flags, rest = [], argv[2:]
    while rest:
        a = rest.pop(0)
        if a in opt:
            opt[a] = rest.pop(0)
        elif a == "--release":
            flags = ["--release"]
        else:
            sys.exit("unknown argument: " + a)
    if subprocess.run(["sh", "-c", "command -v valgrind"], stdout=subprocess.DEVNULL).returncode:
        print("view_reorder SKIPPED (no valgrind)")
        return 0
    k, n = (int(x) for x in opt["--part"].split("/"))
    todo = [c for c in (*cells(), *lent_cells(), *shown_cells()) if opt["--only"] in c[0]][k::n]
    bad = 0
    with tempfile.TemporaryDirectory() as work, ThreadPoolExecutor(int(opt["--jobs"])) as pool:
        for key, why in pool.map(lambda c: run_cell(ironc, flags, work, c), todo):
            if why:
                bad += 1
                print(f"FAIL {key}: {why}")
    ends = sum(bool(c[1][7]) if c[1][8] in ("named", "lent") else c[1][7] is True for c in todo)
    print(f"view_reorder: {len(todo)} programs, {ends} rejected or stopped, {bad} failed")
    return 1 if bad or not todo else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
