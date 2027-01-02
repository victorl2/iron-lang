#!/usr/bin/env python3
"""Each thing the slices of a check stand on is needed (#3515,
src/analyzer/check_ifaces.h).

    check_ifaces_parts.py MUTANT SRC_DIR [-j N] [-v]

MUTANT is `ironc_reuse_mutant`, a compiler whose slices do without what
IRON_CHECK_IFACES_LEAVE_OUT names. Below are programs of several files, each
with an edit that makes a file report something although it was not edited, or
that a slice cannot see the reason of. With everything in place the check after
the edit reports what a check of the whole program does. Then the things are
taken away one at a time, and at least one of these checks has to come out
wrong. One that can be lost without this test noticing is a failure, and so is
one that the source has and this test does not know. ARGUED names those that no
edit can need, with the reason.
"""
import argparse
import concurrent.futures
import os
import re
import subprocess
import tempfile

ARGUED = {
    "list methods": "a program cannot write a method of every list (E0331): it would be one of a "
                    "library",
    "library names": "a declaration with a name of the library is an error (E0201), and the library "
                     "is in every slice",
    "handles": "only the thread rule reads the facts about handles, and a program with a task is "
               "checked whole; check_ifaces_edits.py (HANDED) compares the interfaces",
}

NAMES = '''\
pub func name(i: Int) -> String { return "name number {i} long enough for the heap" }
pub var gs = [name(1), name(2)]
'''
LOUD = '''\
pub object Loud {
    val n: Int
    init(n: Int) { self.n = n }
    drop { gs = [name(7)] }
}
'''


def under(does, name="under"):
    return '''\
pub func %s() {
    val v = gs.view()
    %s
    println(v[0].upper())
}
''' % (name, does)


# name, files, the file that is edited (None: added), its text after the edit, and more flags for it
CASES = [
    ("a callee writes a global",
     {"a": NAMES, "b": "pub func change() { println(\"\") }\n", "c": under("change()")},
     "b", "pub func change() { gs = [name(3)] }\n"),
    ("the callee of a callee writes a global",
     {"a": NAMES, "b": "pub func change() { println(\"\") }\n", "c": "pub func calls() { change() }\n",
      "d": under("calls()")},
     "b", "pub func change() { gs = [name(3)] }\n"),
    ("a signature changes",
     {"a": "pub func twice(x: Int) -> Int { return x * 2 }\n",
      "b": "pub func uses() -> Int { return twice(3) }\n", "c": "pub func rest() {}\n"},
     "a", "pub func twice(x: String) -> Int { return 2 }\n"),
    ("a function goes",
     {"a": "pub func twice(x: Int) -> Int { return x * 2 }\npub func other() {}\n",
      "b": "pub func uses() -> Int { return twice(3) }\n", "c": "pub func rest() {}\n"},
     "a", "pub func other() {}\n"),
    ("a file goes",
     {"a": "pub func twice(x: Int) -> Int { return x * 2 }\n",
      "b": "pub func uses() -> Int { return twice(3) }\n", "c": "pub func rest() {}\n"},
     "a", None),
    ("a library module is not imported any more, and still there",
     {"a": "import http\n\npub func other() {}\n",
      "b": "import websocket\n\npub func rest(m: WebSocketMessage) {}\n",
      "c": "pub func uses(r: HttpRequest) {}\n"},
     "a", "pub func other() {}\n"),
    ("the last use of a library import in another file goes",
     {"a": "import websocket\n\npub func other() {}\n",
      "b": "pub func rest() { val m: WebSocketMessage? = null }\n",
      "c": "pub func extra() {}\n"},
     "b", "pub func rest() {}\n"),
    ("a file that is imported and not used goes",
     {"a": "pub func other() {}\n", "b": "import a\n\npub func uses() -> Int { return 3 }\n",
      "c": "pub func rest() {}\n"},
     "a", None),
    ("a type inside a type that is used stops being copied",
     {"a": "pub object In {\n    pub val n: Int\n}\n", "b": "pub object Out {\n    pub val i: In\n}\n",
      "c": "pub func make() -> Out { return Out(In(1)) }\n",
      "d": "pub func twice() -> Int {\n    val a = make()\n    val b = a.copy()\n    return b.i.n\n}\n"},
     "a", "pub nocopy object In {\n    pub val n: Int\n}\n"),
    ("a type with a block appears",
     {"a": NAMES, "b": "pub var call: func() -> Int = func() -> Int { return 1 }\n",
      "c": under("call = func() -> Int { return 2 }"), "d": "pub func rest() {}\n"},
     "d", LOUD),
    ("a type of an interface appears",
     {"a": NAMES + LOUD,
      "b": "pub interface Part { func weight() -> Int }\n"
           "pub object Quiet impl Part {\n    pub val n: Int\n    pub func weight() -> Int { return 1 }\n}\n",
      "c": "pub var part: Part = Quiet(1)\n" + under("part = Quiet(2)"), "d": "pub func rest() {}\n"},
     "d", "pub object Noisy impl Part {\n    val l: Loud\n    pub func weight() -> Int { return 2 }\n}\n"),
    ("a method of a number changes",
     {"a": NAMES, "b": "patch object Int {\n    pub readonly func same() -> Int { return self }\n}\n",
      "c": under("println(\"{3.same()}\")"), "d": "pub func rest() {}\n"},
     "b", "patch object Int {\n    pub readonly func same() -> Int {\n        gs = [name(3)]\n        return self\n"
          "    }\n}\n"),
    ("a type of the library stops being of an interface of the library",
     {"a": "pub func rest() {}\n",
      "b": "import regex\nimport json\n\npatch object RegexMatch impl JsonEncodable {\n"
           "    pub readonly func write_json(w: JsonWriter) { w.null() }\n}\n",
      "c": "import regex\nimport json\n\npub func says() -> String {\n"
           "    val i = Regex.compile(\"a\").expect(\"a pattern\").find_all(\"banana\".bytes())[0]\n"
           "    return Json.encode(i)\n}\n"},
     "b", "import regex\nimport json\n\npatch object RegexMatch {\n"
          "    pub readonly func write_json(w: JsonWriter) { w.null() }\n}\n"),
    ("the body of a generic ends another type",
     {"a": NAMES + LOUD.replace("    val n", "    pub val n").replace("init", "pub init"),
      "b": "pub func under[T](x: T) {\n    val v = gs.view()\n    val y = x.copy()\n    println(v[0])\n}\n",
      "c": "pub func r() { under(3) }\n", "d": "pub func s() {}\n"},
     "c", "pub func r() { under([Loud(3)]) }\n"),
    ("the body of a default method meets a method that writes a global",
     {"a": NAMES, "b": "pub interface Part {\n    func weight() -> Int\n    func twice() -> Int {\n"
                       "        val v = gs.view()\n        val n = self.weight()\n        println(v[0])\n"
                       "        return n\n    }\n}\n",
      "c": "pub func r() {}\n", "d": "pub func s() {}\n"},
     "d", "pub object L impl Part {\n    pub val n: Int\n    pub func weight() -> Int {\n"
          "        gs = [name(3)]\n        return 1\n    }\n}\n"),
    ("a global is made with one that is made with it",
     {"a": "pub val one: Int = g()\n", "b": "pub func f() -> Int { return one }\n",
      "c": "pub func g() -> Int { return 1 }\n"},
     "a", "pub val one: Int = f()\n"),
    ("a function that makes a global reads it",
     {"a": "pub val one: Int = f()\n", "b": "pub func f() -> Int { return 1 }\n", "c": "pub func r() {}\n"},
     "b", "pub func f() -> Int { return one }\n"),
    ("a function that ends a closure may do nothing",
     {"a": "pub object Says {\n    pub val n: Int\n    pub init(n: Int) { self.n = n }\n    drop { println(\"x\") }\n}\n",
      "b": "pub func make() -> func() -> Int {\n    val s = Says(1)\n    return func() -> Int { return s.n }\n}\n",
      "c": "pub var call: func() -> Int = func() -> Int { return 1 }\n",
      "d": "pub func ends() { call = func() -> Int { return 2 } }\n"},
     "d", "//iron:caps none\npub func ends() { call = func() -> Int { return 2 } }\n"),
    ("a generic is used with another type",
     {"a": "pub func twice[T](x: T) -> [T] { return [x.copy(), x.copy()] }\n",
      "b": "pub func uses() -> Int { return twice(3).len() }\n", "c": "pub nocopy object N {\n    pub val n: Int\n}\n"},
     "b", "pub func uses() -> Int { return twice(N(3)).len() }\n"),
    ("a default body of an interface meets another type",
     {"a": "pub interface Named {\n    func id() -> Int\n    func twice() -> Int {\n        return self.id() * 2\n"
           "    }\n}\n",
      "b": "pub object One impl Named {\n    val n: Int\n    pub func id() -> Int { return self.n }\n}\n",
      "c": "pub func r() {}\n"},
     "c", "pub object Two impl Named {\n    val n: Int\n}\n"),
    ("what a task reads is written",
     {"a": "pub var hits: Int = 0\n", "b": "pub func read() -> Int { return hits }\n",
      "c": "pub func starts() {\n    val t = spawn(\"t\") { return read() }\n    val r = await t\n"
           "    println(\"{r}\")\n}\n", "d": "pub func rest() {}\n"},
     "d", "pub func rest() { hits = 5 }\n"),
    ("what is evaluated at compile time changes",
     {"a": "pub func seven(x: Int) -> Int { return 7 / x }\n", "b": "pub func uses() -> Int {\n"
           "    val n = comptime seven(1)\n    return n\n}\n", "c": "pub func rest() {}\n"},
     "a", "pub func seven(x: Int) -> Int { return 7 / (x - x) }\n"),
    ("a warning is said again",
     {"a": "pub func warns() -> Int {\n    var n = 1\n    return n\n}\n", "b": "pub func r() {}\n",
      "c": "pub func s() {}\n"},
     "b", "pub func r() { println(\"\") }\n"),
    ("a file imports a library module",
     {"a": "pub func f() -> Float { return 1.0 }\n", "b": "pub func r() {}\n", "c": "pub func s() {}\n"},
     "a", "import math\npub func f() -> Float { return Math.sqrt(\"four\") }\n"),
    ("the command line asks for more",
     {"a": "pub func says() { println(\"\") }\n", "b": "pub func r() {}\n", "c": "pub func s() {}\n"},
     "b", "pub func r() { val n = 1 }\n", ["--caps=none"]),
]
OURS = re.compile(rb"^check-ifaces: .*\n", re.M)


def pack(files):
    return "".join('// @file: "src/%s.iron" @line: 1 @lines: %d\n%s\n' % (n, t.count("\n") + 1, t)
                   for n, t in sorted(files.items()) if t is not None)


def outcome(mutant, case, part):
    """None: right. Otherwise what is wrong, and what the slice said."""
    name, files, which, text = case[:4]
    flags = ["--borrow-check=on"]
    then = flags + (case[4] if len(case) > 4 else [])
    env = {k: v for k, v in os.environ.items() if not k.startswith(("IRON_CHECK_REUSE", "IRON_CHECK_IFACES"))}
    env.update(IRON_BORROW_CACHE_MIN_FUNCS="0", IRON_CHECK_IFACES_TRACE="1")
    if part:
        env["IRON_CHECK_IFACES_LEAVE_OUT"] = part
    with tempfile.TemporaryDirectory(prefix="iron-ifaces-") as cwd:
        def check(what, *flags, **extra):
            with open(os.path.join(cwd, "all.iron"), "w", encoding="utf-8") as f:
                f.write(pack(what))
            p = subprocess.run([mutant, "check", "--packed-source", *flags, "all.iron"], cwd=cwd,
                               env=dict(env, **extra), stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                               timeout=300)
            return (p.returncode, p.stdout, OURS.sub(b"", p.stderr)), p.stderr
        table = "--borrow-cache-dir=" + os.path.join(cwd, "table")
        before, trace = check(files, *flags, table)
        after = dict(files, **{which: text})
        kept, said = check(after, *then, table)
        whole, _ = check(after, *then, "--no-borrow-cache", IRON_CHECK_IFACES="off")
        note = (b"".join(OURS.findall(trace)[-1:]) + b"".join(OURS.findall(said))).decode()
        codes = sorted(set(re.findall(rb"[EW]\d{4}", whole[2])))
        note += "whole: exit %s %s" % (whole[0], b" ".join(codes).decode())
        if before[0] != 0:
            return "the program is not right before the edit:\n" + before[2].decode(), note
        if not codes:
            return "nothing to report after the edit", note
        return (None if kept == whole else "exit %s, not %s" % (kept[0], whole[0])), note


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("mutant")
    ap.add_argument("src")
    ap.add_argument("-j", type=int, default=4)
    ap.add_argument("-v", action="store_true")
    a = ap.parse_args()
    a.mutant = os.path.abspath(a.mutant)
    with open(os.path.join(a.src, "src", "analyzer", "check_ifaces.c"), encoding="utf-8") as f:
        parts = sorted(set(re.findall(r'\bON\("([^"]+)"\)', f.read())))
    bad = []
    with concurrent.futures.ThreadPoolExecutor(max_workers=a.j) as ex:
        for case, (wrong, note) in zip(CASES, ex.map(lambda c: outcome(a.mutant, c, None), CASES)):
            if a.v:
                print("%s\n    %s" % (case[0], note.strip().replace("\n", "\n    ")))
            if wrong:
                bad.append("%s: %s\n%s" % (case[0], wrong, note))
        for part in parts:
            found = [c[0] for c, (wrong, _) in
                     zip(CASES, ex.map(lambda c, p=part: outcome(a.mutant, c, p), CASES)) if wrong]
            if a.v:
                print("without %r: %s" % (part, "; ".join(found) or "nothing is wrong"))
            if not found and part not in ARGUED:
                bad.append("without %r every slice is right: is it needed? Add a program that needs it, "
                           "or say in ARGUED why none can" % part)
            if found and part in ARGUED:
                bad.append("without %r a slice is wrong (%s), but ARGUED says none can be" % (part, found[0]))
    bad += ["ARGUED names %r, which the source does not have" % p for p in ARGUED if p not in parts]
    for b in bad:
        print("FAIL " + b)
    if bad:
        raise SystemExit(1)
    print("check_ifaces_parts OK: %d things, %d programs, %d things argued" %
          (len(parts), len(CASES), len(ARGUED)))


if __name__ == "__main__":
    main()
