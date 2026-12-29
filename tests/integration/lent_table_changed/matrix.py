#!/usr/bin/env python3
"""A set or a map that is lent by value is not changed while the callee
reads it (#2862).

A call that is given a set or a map by value, or a value that owns one, is
given the bytes of the header: the length, and the pointers to the arrays
the table shares with the place it was read from. The table is pinned for
the call, like a list. A change of the table where it is kept, made while
the call runs, would leave the callee a length that no longer says what
the arrays hold: `2000` for a set that was cleared (two items by its
length, none to visit), `23` for a set of two that was added to. Every
`put`, `remove`, `clear` and `take` of a map stopped at the pin; `add`,
`remove`, `clear` and `take` of a set did not look at it and ran.

This writes one program for every combination that makes sense of

  table   a set, a map
  kept    how the lent value holds the table: it is the table (direct), a
          field of an object (field), a field of an object in a field
          (nested), an optional field (optional), a field of an element of
          an array of fixed size that is lent whole (array), a field of an
          element of a list that is lent (element)
  place   where the value is kept: a local, a global
  route   how the change is reached while the call runs: the table given
          as a `var` parameter beside the value (varparam), a function
          value the call is given (lambda), a function the callee calls by
          name (named, a global only), a later argument of the same call
          (later), a method of the value that is given the value (receiver,
          for an object that holds the table)
  change  an entry added (new), added again (same), added until the table
          grows (grow), removed (remove), an absent one removed (absent),
          the table cleared (clear), taken (take), assigned (assign); and
          has, len, values, copy, which only read, and a change made
          before the call (before)

and holds each program to this. Each prints what a direct read gives just
before the call (the length, a thousand times, plus the number of entries
a walk visits), then what the callee read in the same way.

  - a change under the call stops the program with the panic of the pin,
    having printed nothing of the callee (must_stop), for a set as for a
    map, whether or not the entry was there: what stops is the operation,
    not what the table happens to hold (must_stop);
  - the table itself given to one call as a `var` parameter and by value
    is rejected on every build (E0328), whatever the callee does with it
    (must_reject);
  - every other program runs to its end, and the callee read what the
    direct read gave: the table as it was at the call (must_run). Among
    them an object whose table is optional and an array of fixed size:
    these are copied for the call, tables included, so the change goes on
    and the callee reads its own copy.

A set and a map must come out the same in every cell; the test fails on a
cell where they differ.

  matrix.py IRONC WORKDIR [-j N] [--list] [--only SUBSTRING] [--stride N]
            [--valgrind] [--report FILE]

--stride N takes every Nth program. --valgrind runs each program that must
run under valgrind and fails on a memory error. --report writes one line
per program: its name and what it did.
"""
import os
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

PIN_MESSAGE = "iron: list changed while a pointer to one of its elements is in use"
# What the compiler says of a combination it does not accept on any build:
# a table given to one call as a `var` parameter and by value (E0328).
REJECTIONS = ("E0328",)

TABLES = ["set", "map"]
KEPT = ["direct", "field", "nested", "optional", "array", "element"]
PLACES = ["local", "global"]
ROUTES = ["varparam", "lambda", "named", "later", "receiver"]
CHANGES = ["new", "same", "grow", "remove", "absent", "clear", "take", "assign"]
READS = ["has", "len", "values", "copy", "before"]

HEAD = """func name(i: Int) -> String { return "name number {i} long enough for the heap" }
func sink(n: Int) {}
"""


def table_type(table):
    return "Set[String]" if table == "set" else "Map[String, Int]"


def statement(table, t, change):
    """The statement that changes, or reads, the table `t`."""
    s = table == "set"
    if change == "new":
        return "%s.add(name(3))" % t if s else "%s.put(name(3), 3)" % t
    if change == "same":
        return "%s.add(name(1))" % t if s else "%s.put(name(1), 10)" % t
    if change == "grow":
        add = "%s.add(name(i))" % t if s else "%s.put(name(i), i)" % t
        return "var i = 10\n    while i < 50 {\n        %s\n        i += 1\n    }" % add
    if change == "remove":
        return "%s.remove(name(1))" % t
    if change == "absent":
        return "%s.remove(name(9))" % t
    if change == "clear":
        return "%s.clear()" % t
    if change == "take":
        return "val gone = %s.take()\n    sink(gone.len())" % t
    if change == "assign":
        return "%s = %s()" % (t, table_type(table))
    if change == "has":
        return "if %s.has(name(1)) { sink(1) }" % t
    if change == "len":
        return "sink(%s.len())" % t
    if change == "values":
        return "sink(%s.values().len())" % t
    if change == "copy":
        return "val c = %s.copy()\n    sink(c.len())" % t
    raise ValueError(change)


def fill(table, t, indent):
    pad = " " * indent
    if table == "set":
        return "%s%s.add(name(1))\n%s%s.add(name(2))\n" % (pad, t, pad, t)
    return "%s%s.put(name(1), 1)\n%s%s.put(name(2), 2)\n" % (pad, t, pad, t)


def program(table, kept, place, route, change):
    """The text of one program, or None for a combination that cannot be
    written."""
    T = table_type(table)
    if route == "named" and place != "global":
        return None
    if route == "receiver" and kept not in ("field", "nested"):
        return None
    if change == "before" and route != "lambda":
        return None
    # A later argument is the result of a call, and a call that returns a
    # number cannot be given the optional's table by name.
    if kept == "optional" and (route == "varparam" or change in ("before", "grow")):
        return None
    # An element of a local array of fixed size read in a lambda names a
    # temporary the generated C does not declare (#1768).
    if kept == "array" and place == "local" and route == "lambda":
        return None

    # The object that holds the table, and the type that is lent.
    decls = ""
    if kept != "direct":
        opt = "?" if kept == "optional" else ""
        decls += "object W {\n    var t: %s%s\n    var n: Int\n    init() {\n" % (T, opt)
        decls += "        var t = %s()\n" % T
        decls += fill(table, "t", 8)
        decls += "        self.t = t.take()\n        self.n = 0\n    }\n"
        if kept == "optional" and change != "before":
            # The table of an optional field is changed by a method of
            # the object, where the test of the field holds.
            inner = statement(table, "self.t", change).replace("\n", "\n    ")
            inner = inner.replace("name(1)", "one").replace("name(3)", "three").replace("name(9)", "nine")
            if change != "assign":
                inner = "if self.t != null {\n        %s\n        }" % inner
            decls += ("    func poke() {\n        val one = name(1)\n        val three = name(3)\n"
                      "        val nine = name(9)\n        %s\n    }\n" % inner)
        if route == "receiver" and kept == "field":
            decls += "    func act(o: W) -> Int {\n    %s\n    return read(o)\n    }\n" % \
                statement(table, "self.t", change).replace("\n", "\n    ")
        decls += "}\n"
    if kept == "nested":
        decls += "object Outer {\n    var w: W\n    var k: Int\n    init() {\n"
        decls += "        self.w = W()\n        self.k = 0\n    }\n"
        if route == "receiver":
            decls += "    func act(o: Outer) -> Int {\n    %s\n    return read(o)\n    }\n" % \
                statement(table, "self.w.t", change).replace("\n", "\n    ")
        decls += "}\n"

    # The lent type, how the callee reaches the table in what it was lent
    # (`o`), the place, the expression that is lent and the table in the
    # place.
    p = "g" if place == "global" else "l"
    typed = ""
    if kept == "direct":
        lent_t, reach, made, lent, target = T, "o", None, p, p
    elif kept in ("field", "optional"):
        lent_t, reach, made, lent, target = "W", "o.t", "W()", p, p + ".t"
    elif kept == "nested":
        lent_t, reach, made, lent, target = "Outer", "o.w.t", "Outer()", p, p + ".w.t"
    elif kept == "array":
        lent_t, reach, made, lent, target = "[W; 2]", "o[1].t", "[W(), W()]", p, p + "[1].t"
        typed = ": [W; 2]"
    elif kept == "element":
        lent_t, reach, made, lent, target = "W", "o.t", "[W(), W()]", p + "[1]", p + "[1].t"
    else:
        raise ValueError(kept)

    # What the callee reads: the length and what a walk visits.
    walk = "for x in %s.values() { n += 1 }" if table == "set" else "for k in %s.keys() { n += 1 }"
    if kept == "optional":
        reader = ("func tally(t: %s) -> Int {\n    var n = 0\n    %s\n"
                  "    return t.len() * 1000 + n\n}\n"
                  "func read(o: W) -> Int {\n    if o.t != null { return tally(o.t) }\n"
                  "    return -1\n}\n" % (T, walk % "t"))
    else:
        reader = ("func read(o: %s) -> Int {\n    var n = 0\n    %s\n"
                  "    return %s.len() * 1000 + n\n}\n" % (lent_t, walk % reach, reach))

    globals_, locals_ = "", ""
    if place == "global":
        if made is None:
            globals_ = "var g = %s()\n" % T
            locals_ = fill(table, "g", 4)
        else:
            globals_ = "var g%s = %s\n" % (typed, made)
    else:
        if made is None:
            locals_ = "    var l = %s()\n" % T + fill(table, "l", 4)
        else:
            locals_ = "    var l%s = %s\n" % (typed, made)

    def act_on(t):
        if kept == "optional":
            return "%s.poke()" % p
        return statement(table, t, change)

    funcs = ""
    if route == "varparam":
        funcs += "func beside(var t: %s, o: %s) -> Int {\n    %s\n    return read(o)\n}\n" % (
            T, lent_t, statement(table, "t", change))
        call = "beside(%s, %s)" % (target, lent)
    elif route == "lambda":
        funcs += "func through(o: %s, f: func() -> Void) -> Int {\n    f()\n    return read(o)\n}\n" % lent_t
        act = "" if change == "before" else act_on(target)
        call = "through(%s, func() {\n    %s\n    })" % (lent, act)
    elif route == "named":
        funcs += "func act() {\n    %s\n}\n" % act_on(target)
        funcs += "func by_name(o: %s) -> Int {\n    act()\n    return read(o)\n}\n" % lent_t
        call = "by_name(%s)" % lent
    elif route == "later":
        funcs += "func with_number(o: %s, n: Int) -> Int { return read(o) + n }\n" % lent_t
        if place == "global":
            funcs += "func bump() -> Int {\n    %s\n    return 0\n}\n" % act_on(target)
            call = "with_number(%s, bump())" % lent
        else:
            funcs += "func bump(var t: %s) -> Int {\n    %s\n    return 0\n}\n" % (
                T, statement(table, "t", change))
            if kept == "optional":
                return None
            call = "with_number(%s, bump(%s))" % (lent, target)
    elif route == "receiver":
        call = "%s.act(%s)" % (lent, lent)
    else:
        raise ValueError(route)

    body = locals_
    if change == "before":
        body += "    %s\n" % statement(table, target, "remove")
    body += '    val direct = read(%s)\n    println("direct {direct}")\n' % lent
    body += '    val callee = %s\n    println("callee {callee}")\n' % call
    body += '    println("end")\n'
    return HEAD + decls + reader + globals_ + funcs + "func main() {\n" + body + "}\n"


def expectation(kept, route, change):
    # The same table as a `var` parameter and by value: E0328, whatever
    # the callee does with it.
    if kept == "direct" and route == "varparam":
        return "rejected"
    # An object with an optional table and an array of fixed size are
    # copied for the call, tables included: the callee reads its own.
    if kept in ("optional", "array"):
        return "run"
    return "run" if change in READS else "stop"


def programs():
    out = []
    for kept in KEPT:
        for place in PLACES:
            for route in ROUTES:
                for change in CHANGES + READS:
                    for table in TABLES:
                        text = program(table, kept, place, route, change)
                        if text is None:
                            continue
                        name = "%s_%s_%s_%s_%s" % (kept, place, route, change, table)
                        out.append((name, text, expectation(kept, route, change)))
    return out


def run_one(ironc, workdir, name, text, expect, valgrind):
    """Returns (name, what happened, error or None)."""
    src = os.path.join(workdir, name + ".iron")
    exe = os.path.join(workdir, name + ".bin")
    with open(src, "w") as f:
        f.write(text)
    try:
        b = subprocess.run([ironc, "build", "--borrow-check=off", src, "-o", exe], capture_output=True, text=True, timeout=600)
    except subprocess.TimeoutExpired:
        return name, "timeout", "the build timed out"
    if b.returncode != 0:
        codes = sorted({w.split("]")[0] for w in b.stdout.replace("error[", "\0").split("\0")[1:]} |
                       {w.split("]")[0] for w in b.stderr.replace("error[", "\0").split("\0")[1:]})
        what = "rejected:" + ",".join(codes)
        if expect == "rejected" and codes and all(c in REJECTIONS for c in codes):
            return name, what, None
        return name, what, "does not build: %s" % ((b.stdout + b.stderr).strip()[:600])
    try:
        cmd = [exe]
        if valgrind and expect == "run":
            cmd = ["valgrind", "-q", "--error-exitcode=97", exe]
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=300)
    except subprocess.TimeoutExpired:
        return name, "timeout", "the program timed out"
    finally:
        if os.path.exists(exe):
            os.remove(exe)
    lines = r.stdout.splitlines()
    direct = lines[0] if lines else ""
    callee = [l for l in lines if l.startswith("callee ")]
    if r.returncode == 0:
        what = "run:%s" % (callee[0][7:] if callee else "?")
        if expect != "run":
            return name, what, "ran to its end; the callee read %s after %s" % (
                callee[0] if callee else "nothing", direct)
        if not callee or lines[-1] != "end" or callee[0][7:] != direct[7:]:
            return name, what, "the callee read %r, a direct read gave %r" % (
                callee[0] if callee else "", direct)
        value = int(direct[7:])
        if value // 1000 != value % 1000:
            return name, what, "the length and the walk disagree: %d" % value
        return name, what, None
    if r.returncode == 97:
        return name, "valgrind", "valgrind: %s" % r.stderr.strip()[:600]
    if PIN_MESSAGE in r.stderr and not callee:
        if expect == "stop":
            return name, "stop", None
        return name, "stop", "stopped at the pin: a read of the table must run"
    return name, "exit:%d" % r.returncode, "exit %d: %s" % (r.returncode, r.stderr.strip()[:600])


def main():
    args = sys.argv[1:]
    if len(args) < 2:
        print(__doc__)
        return 2
    ironc, workdir = os.path.abspath(args[0]), os.path.abspath(args[1])
    jobs, only, stride, listing, valgrind, report = 4, None, 1, False, False, None
    i = 2
    while i < len(args):
        if args[i] == "-j":
            jobs = int(args[i + 1]); i += 2
        elif args[i] == "--only":
            only = args[i + 1]; i += 2
        elif args[i] == "--stride":
            stride = int(args[i + 1]); i += 2
        elif args[i] == "--report":
            report = args[i + 1]; i += 2
        elif args[i] == "--list":
            listing = True; i += 1
        elif args[i] == "--valgrind":
            valgrind = True; i += 1
        else:
            print("unknown option %s" % args[i])
            return 2
    progs = programs()
    if only:
        progs = [p for p in progs if only in p[0]]
    progs = progs[::stride]
    if listing:
        for name, _, expect in progs:
            print("%s %s" % (name, expect))
        return 0
    os.makedirs(workdir, exist_ok=True)
    with ThreadPoolExecutor(max_workers=jobs) as pool:
        results = list(pool.map(lambda p: run_one(ironc, workdir, p[0], p[1], p[2], valgrind), progs))
    failures = [(n, e) for n, _, e in results if e]
    did = {n: w for n, w, _ in results}
    # A set and a map come out the same, cell by cell.
    for n, w in sorted(did.items()):
        if n.endswith("_set"):
            other = did.get(n[:-4] + "_map")
            if other is not None and other.split(":")[0] != w.split(":")[0] and \
                    not any(f[0] in (n, n[:-4] + "_map") for f in failures):
                failures.append((n, "a set does %r where a map does %r" % (w, other)))
    if report:
        with open(report, "w") as f:
            for n, w, _ in results:
                f.write("%s %s\n" % (n, w))
    counts = {}
    for _, w, _ in results:
        k = w.split(":")[0]
        counts[k] = counts.get(k, 0) + 1
    for n, e in failures:
        print("FAIL %s: %s" % (n, e))
    summary = ", ".join("%d %s" % (counts[k], k) for k in sorted(counts))
    if failures:
        print("lent_table_changed_matrix FAILED: %d of %d programs (%s)" % (len(failures), len(results), summary))
        return 1
    print("lent_table_changed_matrix OK: %d programs (%s)" % (len(results), summary))
    return 0


if __name__ == "__main__":
    sys.exit(main())
