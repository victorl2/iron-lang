#!/usr/bin/env python3
"""The round of a `for` loop over a view whose element has left its list or
its bounded vector keeps nothing of it (#2772).

A view does not follow what it is a view of: after a `pop()`, a `remove()`
or a `clear()` under the loop, the view still counts the slots the
elements were in. The keep of the round (#2136, #2287, #2759) is taken
from the bytes of the slot when the round starts, also when the body does
not read the variable in that round. So a slot that a list or a bounded
vector gives up is left with bytes that own nothing (IRON_SLOT_LEFT in
iron_runtime.h): the round over it retains, pins and releases nothing.

This writes one program for every combination that makes sense of

  element the kinds of ../for_view_route/matrix.py
  list    a bounded vector, a growable list, a growable list of an object
          that another list of the program keeps in columns (three
          elements)
  place   a global, a field of a global object, a field of an element of a
          global list, a field of `self`
  form    `xs.view()` in the header, a `val` or a `var` bound before the
          loop, a slice, the result of a function that hands its view on,
          `xs.view_mut().as_view()`
  route   a function called by name, a function value read out of a field
  change  made in the first round, before anything is read:
            pop       the last element is popped and dropped
            pop2      the last two
            keep      the last element is popped and kept in a global
            remove0   the first element (the one of the round) is removed
            remove1   the second
            clear     all of them
            refill    the last is popped and another one pushed
            assign    the vector is assigned a shorter one (bounded only)
            around    the object around it is replaced by one whose
                      vector is shorter (bounded only)

Each round reads its variable only while its index is below the length
the list has by then. The program is built with `--no-borrow-check`, so
that the generated code is what is tested whatever the rules reject, and
run under valgrind: it may make no memory error. It runs to its end, or is
stopped by a panic (the loop over `xs.view()` of a list written in the
header is the loop over the list and stops at its pin; the element of the
round itself that is removed and dropped may stop at a pin of the round).

  matrix.py IRONC WORKDIR [-j N] [--list] [--only SUBSTRING] [--stride N]
            [--report FILE] [--elems A,B]

--report writes one line per program: its name and what the run did.
"""
import importlib.util
import os
import re
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
_spec = importlib.util.spec_from_file_location(
    "for_view_route_matrix", os.path.join(HERE, "..", "for_view_route", "matrix.py"))
route = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(route)
ELEMS, NAME = route.ELEMS, route.NAME

# `rows`: a growable list of an object type that the program also keeps in
# columns somewhere (`layout: soa`), whose lists are all written by the
# template that serves both layouts (emit_structs.c).
KINDS = {"bounded": "[T; <=4]", "growable": "[T]", "rows": "[T]"}
WHERES = ["global", "field", "element", "self"]
FORMS = ["header", "val", "var", "slice", "call", "mut"]
ROUTES = ["direct", "fnfield"]
CHANGES = ["pop", "pop2", "keep", "remove0", "remove1", "clear", "refill", "assign", "around"]


def program(elem, kind, where, form, rt, change):
    edecl, T, mk, read, _part = ELEMS[elem]
    # A list of interface values has no view (E0220).
    if elem == "iface" and kind != "bounded":
        return None
    # (An object whose interface field is assigned in `init` does not
    # build in a list kept in columns: #2358.)
    if kind == "rows" and (not elem.startswith("obj") or elem == "objiface"):
        return None
    ty = KINDS[kind].replace("T", T)
    def m(i): return mk.replace("{i}", str(i))
    init = f"[{m(1)}, {m(2)}, {m(3)}]"
    place = {"global": "xs", "field": "g.xs", "element": "gs[0].xs", "self": "store.xs"}[where]
    if change == "pop": ch = f"val gone = {place}.pop()"
    elif change == "pop2": ch = f"val gone = {place}.pop()\n    val gone2 = {place}.pop()"
    elif change == "keep": ch = f"kept.push({place}.pop())"
    elif change == "remove0": ch = f"val gone = {place}.remove(0)"
    elif change == "remove1": ch = f"val gone = {place}.remove(1)"
    elif change == "clear": ch = f"{place}.clear()"
    elif change == "refill": ch = f"val gone = {place}.pop()\n    {place}.push({m(7)})"
    elif change == "assign": ch = f"{place} = [{m(7)}]" if kind == "bounded" else None
    elif change == "around":
        ch = {"field": "g = Crate(1)", "element": "gs[0] = Crate(1)"}.get(where) if kind == "bounded" else None
    if ch is None:
        return None
    src = NAME + edecl
    if change == "keep":
        src += f"var kept: [{T}] = []\n"
    if kind == "rows":
        src += f"var columns: [{T}, layout: soa] = [{m(5)}]\n"
    crate = (f"object Crate {{\n    var n: Int\n    var xs: {ty}\n"
             f"    init(k: Int) {{\n        self.n = k\n"
             f"        if k == 1 {{ self.xs = [{m(7)}] }} else {{ self.xs = {init} }}\n    }}\n}}\n")
    it = {"header": "PLACE.view()", "val": "v", "var": "v",
          "slice": "PLACE.view().slice(0, 3)", "call": "same(PLACE.view())",
          "mut": "PLACE.view_mut().as_view()"}[form]
    if form == "call":
        src += f"func same(v: View[{T}]) -> View[{T}] {{ return v }}\n"
    def loop(pl, call, ind):
        s = f"{ind}var i = 0\n"
        if form == "val": s += f"{ind}val v = {pl}.view()\n"
        if form == "var": s += f"{ind}var v = {pl}.view()\n"
        s += f"{ind}for s in {it.replace('PLACE', pl)} {{\n"
        s += f"{ind}    if i == 0 {{ {call} }}\n"
        s += f"{ind}    if i < {pl}.len() {{\n{ind}        {read}\n{ind}    }}\n"
        s += f"{ind}    i += 1\n{ind}}}\n"
        return s + f'{ind}println("done {{{pl}.len()}}")\n'
    chg = f"func chg() {{\n    {ch}\n}}\n"
    if where == "self":
        if rt == "direct":
            call, fld, finit, late = "chg()", "", "", ""
        else:
            call, fld, finit, late = "self.f()", "    var f: func() -> Void\n", "        self.f = func() {}\n", "    store.f = chg\n"
        src += (f"object Store {{\n    var xs: {ty}\n{fld}    init() {{\n        self.xs = {init}\n{finit}    }}\n"
                "    func run() {\n" + loop("self.xs", call, "        ") + "    }\n}\n")
        src += "var store = Store()\n" + chg
        src += "func main() {\n" + late + "    store.run()\n}\n"
        return src
    if where == "global": src += f"var xs: {ty} = {init}\n"
    elif where == "field": src += crate + "var g: Crate = Crate(3)\n"
    else: src += crate + "var gs: [Crate] = [Crate(3)]\n"
    src += chg
    if rt == "fnfield":
        src += "object Hooks {\n    var f: func() -> Void\n    init(f: func() -> Void) { self.f = f }\n}\n"
        mkr, call = "    val h = Hooks(chg)\n", "h.f()"
    else:
        mkr, call = "", "chg()"
    src += "func main() {\n" + mkr + loop(place, call, "    ") + "}\n"
    return src


def cases():
    for elem in ELEMS:
        for kind in KINDS:
            for where in WHERES:
                for form in FORMS:
                    for rt in ROUTES:
                        for change in CHANGES:
                            if program(elem, kind, where, form, rt, change) is not None:
                                yield (elem, kind, where, form, rt, change)


# The programs of the issue, run whatever the stride: the element with a
# String and a list popped under `xs.view()` in the header of a bounded
# vector and under a `val` view of a bounded vector and of a list, and the
# element that holds an interface value.
ALWAYS = [
    ("objlist", "bounded", "global", "header", "direct", "pop"),
    ("objlist", "bounded", "global", "val", "direct", "pop"),
    ("objlist", "growable", "global", "val", "direct", "pop"),
    ("objpoly", "bounded", "global", "header", "direct", "pop"),
    ("objopt", "bounded", "global", "val", "direct", "pop"),
    ("objiface", "growable", "self", "val", "fnfield", "clear"),
]


def known_gap(c):
    """The open issue that holds this cell, or None."""
    return None


def sh(cmd, limit):
    try:
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=limit, errors="replace")
        return r.returncode, r.stdout + r.stderr
    except subprocess.TimeoutExpired:
        return 124, "TIMEOUT"


def run_one(ironc, work, c):
    tag = "-".join(c)
    path = os.path.join(work, tag + ".iron")
    with open(path, "w") as f:
        f.write(program(*c))
    exe = os.path.join(work, tag + ".bin")
    rc, out = sh([ironc, "build", "--no-borrow-check", path, "-o", exe], 300)
    if rc != 0:
        return tag, "fail", f"does not build: {out[-300:]}"
    rc, out = sh(["valgrind", "-q", "--error-exitcode=77", exe], 300)
    try:
        os.remove(exe)
    except OSError:
        pass
    bad = re.search(r"Invalid (read|write)|uninitialised|Invalid free|Mismatched free|Process terminating", out)
    gap = known_gap(c)
    if gap:
        if bad:
            return tag, "gap", f"#{gap}"
        return tag, "fail", f"a known gap (#{gap}) runs without a memory error now: take it out of known_gap"
    if bad and not (bad.group(0) == "Process terminating" and "iron:" in out and rc in (-6, 134)):
        return tag, "fail", f"memory error: {bad.group(0)}"
    if rc == 124:
        return tag, "fail", "timeout"
    if rc == 0:
        if "done " not in out:
            return tag, "fail", f"did not reach its end: {out[-200:]}"
        return tag, "clean", ""
    if rc in (-6, 134) and ("iron:" in out or "panic" in out.lower()):
        why = re.search(r"iron: ([^\n]*)", out)
        return tag, "stop", why.group(1) if why else ""
    return tag, "fail", f"ended with {rc}: {out[-200:]}"


def main():
    args = sys.argv[1:]
    if len(args) < 2:
        print(__doc__)
        return 2
    ironc, work = args[0], args[1]
    jobs, stride, only, listing, report, elems = 4, 1, None, False, None, None
    i = 2
    while i < len(args):
        if args[i] == "-j":
            jobs = int(args[i + 1]); i += 2
        elif args[i] == "--stride":
            stride = int(args[i + 1]); i += 2
        elif args[i] == "--only":
            only = args[i + 1]; i += 2
        elif args[i] == "--report":
            report = args[i + 1]; i += 2
        elif args[i] == "--list":
            listing = True; i += 1
        elif args[i] == "--elems":
            elems = set(args[i + 1].split(",")); i += 2
        else:
            print(f"unknown argument {args[i]}")
            return 2
    todo = [c for n, c in enumerate(cases())
            if (n % stride == 0 or c in ALWAYS) and (not only or only in "-".join(c))
            and (not elems or c[0] in elems)]
    if listing:
        for c in todo:
            print("-".join(c))
        return 0
    try:
        subprocess.run(["valgrind", "--version"], capture_output=True, check=True)
    except (OSError, subprocess.CalledProcessError):
        print("for_view_left_matrix SKIPPED (no valgrind)")
        return 0
    os.makedirs(work, exist_ok=True)
    counts = {"clean": 0, "stop": 0, "gap": 0, "fail": 0}
    failed, lines = [], []
    with ThreadPoolExecutor(max_workers=jobs) as ex:
        for tag, status, detail in ex.map(lambda c: run_one(ironc, work, c), todo):
            counts[status] += 1
            lines.append(f"{tag}\t{status}\t{detail}")
            if status == "fail" and len(failed) < 12:
                failed.append((tag, detail))
    if report:
        with open(report, "w") as f:
            f.write("\n".join(lines) + "\n")
    for tag, detail in failed:
        print(f"FAIL {tag}: {detail}")
    summary = (f'{len(todo)} programs: {counts["clean"]} clean, '
               f'{counts["stop"]} stopped by a panic, {counts["gap"]} known gaps')
    if counts["fail"]:
        print(f'FAIL: for_view_left_matrix: {counts["fail"]} of {summary}')
        return 1
    print(f"for_view_left_matrix OK ({summary})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
