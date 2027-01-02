#!/usr/bin/env python3
"""A function a null check found is the one that is called (#4337).

`if o.f != null { o.f(clear(o)) }` read `o.f` after the arguments: one that
set the field to null made the call jump to address 0, and one that stored
another function had that one called. A function in a field that is not
optional is read before the arguments; so is one a null check found, in a
field or in a binding, and it is kept for the call. With a `try` in an argument
both were read after the tried call.

Each cell is a place the function lies in, a kind of function, what an
argument does to the place, and the form of the call. All cells of a part are
functions of one program, which is run under valgrind. What a call must print
follows from the cell alone: the function stored first, and the arguments as
they are written. A cell that changes nothing must be accepted in every mode.
With the borrow checker off the others are accepted too, but for a field of an
object that is optional itself, whose own test an argument may end (E0377 in
every mode). With it on they may be refused. What is accepted must be right.

    narrowed_callee_matrix.py IRONC [--part K/N]
"""
import os, re, shutil, subprocess, sys, tempfile

VALGRIND = shutil.which("valgrind") is not None

HEAD = """func named(n: Int, s: String) -> String { return "named {n} {s}" }
func other(n: Int, s: String) -> String { return "other {n} {s}" }
func text(n: Int) -> String { return "a text that is too long to be kept in place {n}" }
func made(tag: Int) -> func(Int, String) -> String {
    val own = text(tag)
    return func(n: Int, s: String) -> String { return "made {own} {n} {s}" }
}
func join(a: String, b: String) -> String { return "{a} and {b}" }
object Opt[T] {
    var f: T?
    init(f: T?) { self.f = f }
    func wipe() -> Int {
        self.f = null
        return 1
    }
    func put(f: T) -> Int {
        self.f = f
        return 1
    }
}
object Hold {
    var o: Opt[func(Int, String) -> String]
    var p: Opt[func(Int, String) -> String]?
    init(f: func(Int, String) -> String) {
        self.o = Opt[func(Int, String) -> String](f)
        self.p = Opt[func(Int, String) -> String](f)
    }
}
func clear[T](var f: T?) -> Int {
    f = null
    return 1
}
func store[T](var f: T?, g: T) -> Int {
    f = g
    return 1
}
func same() -> Int { return 1 }
func good(n: Int) -> Result[Int, String] { return Result.Ok(n) }
func fails(n: Int) -> Result[Int, String] {
    if n == 1 { return Result.Err(text(n)) }
    return Result.Ok(n)
}
object Plain {
    var f: func(Int, String) -> String
    init(f: func(Int, String) -> String) { self.f = f }
    func put(f: func(Int, String) -> String) -> Int {
        self.f = f
        return 1
    }
}
object Fix {
    val p: Plain
    init(f: func(Int, String) -> String) { self.p = Plain(f) }
}
var G = Plain(named)
func put_g(f: func(Int, String) -> String) -> Int { return G.put(f) }
"""
FN = "func(Int, String) -> String"
OPT = "Opt[%s]" % FN

# name: (parameters of the function of the cell, what its caller runs before,
# the arguments it is given, its first statements, the place, clear, store).
# No null check holds for a field behind a handle, a pointer, a global or a
# captured variable.
PLACES = {
    "local": ("", "", "", "var o = %s($V)" % OPT, "o.f", "o.wipe()", "o.put($W)"),
    "local by parameter": ("", "", "", "var o = %s($V)" % OPT, "o.f", "clear(o.f)", "store(o.f, $W)"),
    "part": ("", "", "", "var h = Hold($V)", "h.o.f", "h.o.wipe()", "h.o.put($W)"),
    "optional part": ("", "", "", "var h = Hold($V)", "h.p.f", "h.p.wipe()", "h.p.put($W)"),
    "var parameter": ("var o: %s" % OPT, "var o = %s($V)" % OPT, "o", "", "o.f", "o.wipe()", "o.put($W)"),
    "optional local": ("", "", "", "val s = %s($V)\n    var f = s.f" % OPT, "f", "clear(f)", "store(f, $W)"),
    # The same calls of a field that is not optional, which no check finds.
    "plain": ("", "", "", "var o = Plain($V)", "o.f", "o.put(other)", "o.put($W)"),
    "plain, by a handle": ("", "", "", "val o = shared Plain($V)\n    val q = o", "o.f", "q.put(other)", "q.put($W)"),
    "plain global": ("", "", "", "G.f = $V", "G.f", "put_g(other)", "put_g($W)"),
    # In a method of an object of its own, which the caller also holds.
    "self": ("", "var m = M$I($V)", "m.", "", "self.o.f", "self.o.wipe()", "self.o.put($W)"),
    "self, by a global": ("", "G$I.o.f = $V", "G$I.", "", "self.o.f", "wipe$I()", "put$I($W)"),
    "self, by a handle": ("q: shared M$I", "val m = shared M$I($V)", "m.", "", "self.o.f", "q.o.wipe()", "q.o.put($W)"),
}
# The object whose method the cell is.
OWNER = """object M$I {
    var o: Opt[func(Int, String) -> String]
    init(f: func(Int, String) -> String) { self.o = Opt[func(Int, String) -> String](f) }
%s}
var G$I = M$I(named)
func wipe$I() -> Int { return G$I.o.wipe() }
func put$I(f: func(Int, String) -> String) -> Int { return G$I.o.put(f) }
"""
# What is tested, where it is not the place alone.
TESTED = {"optional part": "h.p != null and h.p.f != null", "plain": "true", "plain, by a handle": "true",
          "plain global": "true"}
VALUES = {"named": ("named", "named"), "closure": ("made(7)", "made a text that is too long to be kept in place 7")}
CHANGES = ("nothing", "clear", "store named", "store closure")
FORMS = {
    "value": ('val r = $P($C, "x")\n        println(r)', "$F 1 x"),
    "printed": ('println("<{$P($C, text(2))}>")', "<$F 1 a text that is too long to be kept in place 2>"),
    "text first": ('println(join($P(3, text($C)), "z"))', "$F 3 a text that is too long to be kept in place 1 and z"),
    "nested": ('println($P(4, $P($C, "y")))', "$F 4 $F 1 y"),
    "statement": ('$P($C, "x")\n        println("ran")', "ran"),
    # A call that a `try` of an argument returns before, or does not.
    "try": ('println($P(try good($C), "x"))', "$F 1 x\ntrue"),
    "try, nested": ('println($P(4, $P(try good($C), "y")))', "$F 4 $F 1 y\ntrue"),
    "try, text first": ('println(join($P(3, text(try good($C))), "z"))',
                        "$F 3 a text that is too long to be kept in place 1 and z\ntrue"),
    "try that fails": ('println($P(try fails($C), "x"))', "false"),
}


def cells():
    for place in PLACES:
        for value in VALUES:
            for change in CHANGES:
                for form in FORMS:
                    yield place, value, change, form


def may_be_refused(cell, mode):
    place, _, change, form = cell
    if mode == "off":
        return place == "optional part" and change != "nothing"
    # (Inside `G.f(4, G.f(..))` any function may be called, one that assigns `G.f` too.)
    return change != "nothing" or (place == "plain global" and "nested" in form)


def program(which):
    """The program, what it must print, and the cell of each line."""
    src, want, calls, owner = HEAD, [], [], {}
    for i, (place, value, change, form) in enumerate(which):
        params, before, given, first, where, clear, store = PLACES[place]
        body, shown = FORMS[form]
        made, label = VALUES[value]
        does = {"nothing": "same()", "clear": clear, "store named": store.replace("$W", "other"),
                "store closure": store.replace("$W", "made(8)")}[change]
        fill = lambda t: t.replace("$V", made).replace("$I", str(i))
        call = body.replace("$C", does).replace("$P", where)
        block = "    if %s {\n        %s\n    }\n" % (TESTED.get(place, where + " != null"), call)
        tried = form.startswith("try")
        cell = "func c%d(%s)%s {\n%s%s%s}\n" % (
            i, params, " -> Result[Int, String]" if tried else "", "    %s\n" % first if first else "", block,
            "    return Result.Ok(0)\n" if tried else "")
        if place.startswith("self"):
            cell = OWNER.replace("%s", cell)
            given = given + "c%d(%s)" % (i, "m" if params else "")
        else:
            given = "c%d(%s)" % (i, given)
        if tried:
            given = "println(\"{%s.is_ok()}\")" % given
        start = src.count("\n")
        src += fill(cell)
        for line in range(start + 1, src.count("\n") + 1):
            owner[line] = i
        if before or tried:
            src += fill("func r%d() {\n    %s\n    %s\n}\n" % (i, before or "val none = 0", given))
        calls.append("    println(\"%d:\")\n    %s%d()\n" % (i, "r" if before or tried else "c", i))
        want.append("%d:\n%s\n" % (i, shown.replace("$F", label)))
    return src + "func main() {\n" + "".join(calls) + "}\n", want, owner


def run(ironc, where, which, mode):
    """The cells that are wrong, and the cells that are refused."""
    src, want, owner = program(which)
    path, exe = os.path.join(where, "m.iron"), os.path.join(where, "m")
    with open(path, "w") as f:
        f.write(src)
    b = subprocess.run([ironc, "build", "--borrow-check=" + mode, path, "-o", exe],
                       capture_output=True, text=True, timeout=400)
    if b.returncode:
        text = b.stderr + b.stdout
        refused, strange = set(), []
        for code, message, line in re.findall(r"error\[(E\d+)\]:? ?([^\n]*)\n\s*--> [^\n]*?:(\d+):\d+", text):
            cell = owner.get(int(line), -1)
            refused.add(cell)
            if code != "E0377" or cell < 0:
                strange.append("%s, --borrow-check=%s: %s %s (line %s: %s)" % (
                    ", ".join(which[cell]) if cell >= 0 else "the head", mode, code, message, line,
                    src.split("\n")[int(line) - 1].strip()))
        if strange or not refused:
            return strange or ["does not build with %s: %s" % (mode, text[:1500])], set()
        return [], refused
    cmd = [exe]
    if VALGRIND:
        cmd = ["valgrind", "-q", "--error-exitcode=9", "--leak-check=full",
               "--errors-for-leak-kinds=definite"] + cmd
    r = subprocess.run(cmd, capture_output=True, text=True, timeout=400)
    got = re.split(r"(?m)^(?=\d+:$)", r.stdout)[1:]
    bad = ["%s, --borrow-check=%s: printed %r, not %r" % (", ".join(which[i]), mode, got[i] if i < len(got) else None, w)
           for i, w in enumerate(want) if i >= len(got) or got[i] != w]
    if r.returncode and not bad:
        bad = ["--borrow-check=%s: exit code %d\n%s" % (mode, r.returncode, r.stderr[:2000])]
    return bad, set()


def main():
    ironc = os.path.abspath(sys.argv[1])
    part, parts = map(int, sys.argv[sys.argv.index("--part") + 1].split("/")) if "--part" in sys.argv else (1, 1)
    every = list(cells())[part - 1::parts]
    bad, refused_count = [], {}
    with tempfile.TemporaryDirectory() as where:
        for mode in ("off", "on", "strict"):
            wrong, refused = run(ironc, where, every, mode)
            bad += wrong
            bad += ["%s: refused with --borrow-check=%s" % (", ".join(every[i]), mode)
                    for i in sorted(refused)
                    if not may_be_refused(every[i], mode)]
            refused_count[mode] = len(refused)
            # What is left is accepted, and must be right.
            left = [c for i, c in enumerate(every) if i not in refused]
            if refused and not wrong:
                wrong, again = run(ironc, where, left, mode)
                bad += wrong + ["%s: refused with --borrow-check=%s, without the others" % (", ".join(left[i]), mode)
                                for i in sorted(again)]
    for b in bad:
        print("FAIL " + b)
    if bad:
        print("narrowed_callee: %d wrong" % len(bad))
        return 1
    print("narrowed_callee OK: %d cells, refused: %s%s" % (
        len(every), ", ".join("%d %s" % (n, m) for m, n in refused_count.items()), "" if VALGRIND else ", without valgrind"))
    return 0


if __name__ == "__main__":
    sys.exit(main())
