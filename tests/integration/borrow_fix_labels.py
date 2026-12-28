#!/usr/bin/env python3
"""The label of a borrow fix counts the blocks a value runs (#1622).

A fix is labelled keeps-behaviour when the code it moves does nothing that
can be seen, and a value that is copied or ends runs the `copy` and `drop`
blocks of what it holds. tests/integration/borrow_fix_labels.txt names traps
of tests/compile_fail/borrow whose fix moves such a value, with the label
every fix offered for the trap must have (a vouch aside) and, for
changes-effect-order, a word its `order` must contain. That a fix labelled
keeps-behaviour prints the same before and after is
borrow_fix_behaviour.py's to check; this pins the labels themselves, those
of the fixes that keep the behaviour included, so that the label does not
become right by never saying keeps-behaviour.

With a library linked (built here, its stub packed with the program as the
package manager does): a local of a library type runs the blocks the stub
states, a function value the library returns may hold anything of it, and
a closure written in the program holds what it captured.

Usage: borrow_fix_labels.py IRONC TESTS_DIR
Prints `borrow_fix_labels OK`.
"""
import os
import shutil
import subprocess
import sys
import tempfile

import diag_json


LIB = """pub object Closer {
    pub val n: Int
    drop { println("closed {self.n}") }
}
pub object Plain {
    pub val n: Int
}
pub func closer(n: Int) -> Closer { return Closer(n) }
pub func plain(n: Int) -> Plain { return Plain(n) }
pub func later(n: Int) -> func() -> Int {
    val c = Closer(n)
    return func() -> Int { return c.n }
}
"""

APP = """object P {
    val hp: Int
}
//iron:borrow
func main() {
    var q: ?*P = null
    {
        var x = P(5)
        HELD
        val f = func() {
            x = P(6)
        }
        f()
        q = x
    }
    println("between")
    if q != null {
        println("after {q.hp}")
    }
}
"""

# What the block holds besides the closure `f`, and the label of the fix
# that removes the block.
LIB_CASES = (
    ("val g = closer(1)", "changes-effect-order", "`val g = closer(1)` (io)"),
    ("val g = later(1)", "changes-effect-order", "`val g = later(1)` (io"),
    ("val g = plain(1)", "keeps-behaviour", None),
    ("val g = 1", "keeps-behaviour", None),
)


def library(ironc, failures):
    """The labels of LIB_CASES; the number of fixes looked at."""
    iron = os.path.join(os.path.dirname(ironc), "iron" + (".exe" if ironc.endswith(".exe") else ""))
    work = tempfile.mkdtemp(prefix="iron-fix-labels-")
    count = 0
    try:
        lib = os.path.join(work, "closer")
        os.makedirs(os.path.join(lib, "src"))
        open(os.path.join(lib, "iron.toml"), "w").write(
            '[package]\nname = "closer"\nversion = "0.1.0"\ntype = "lib"\n')
        open(os.path.join(lib, "src", "lib.iron"), "w").write(LIB)
        b = subprocess.run([iron, "build"], cwd=lib, stdout=subprocess.PIPE,
                           stderr=subprocess.STDOUT, timeout=300)
        stub_path = os.path.join(lib, "target", "closer.iron-stub")
        if b.returncode != 0 or not os.path.exists(stub_path):
            failures.append("library build: " + b.stdout.decode(errors="replace")[:500])
            return 0
        stub = open(stub_path).read()
        for held, label, word in LIB_CASES:
            packed = ('-- @file: "files.iron-stub" @line: 1 @lines: %d\n' % stub.count("\n") +
                      stub + '-- @file: "app.iron" @line: 1\n' + APP.replace("HELD", held))
            open(os.path.join(work, "package.iron"), "w").write(packed)
            p = subprocess.run([ironc, "check", "--packed-source", "--format=json", "package.iron"],
                               cwd=work, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                               timeout=300)
            try:
                report = diag_json.parse(p.stdout.decode())
            except ValueError:
                failures.append("library, %s: no JSON: %s" % (held, p.stderr.decode()[:300]))
                continue
            fixes = [f for d in report["diagnostics"] for f in diag_json.fixes(d)
                     if f.get("kind") == "scope"]
            if not fixes:
                failures.append("library, %s: no fix that removes the block" % held)
            for f in fixes:
                count += 1
                if f.get("behaviour") != label or (word and word not in (f.get("order") or "")):
                    failures.append("library, %s: %s is %s (%s), expected %s %s" %
                                    (held, f["title"], f.get("behaviour"), f.get("order"), label,
                                     word or ""))
    finally:
        shutil.rmtree(work, ignore_errors=True)
    return count


def main():
    ironc, tests = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
    traps = os.path.join(tests, "compile_fail", "borrow")
    failures = []
    count = 0
    for line in open(os.path.join(tests, "integration", "borrow_fix_labels.txt")):
        words = line.split("#")[0].split()
        if not words:
            continue
        name, label, word = words[0] + ".iron", words[1], words[2] if len(words) > 2 else None
        p = subprocess.run([ironc, "check", "--format=json", name], cwd=traps,
                           stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=300)
        try:
            report = diag_json.parse(p.stdout.decode())
        except ValueError:
            failures.append("%s: no JSON: %s" % (name, p.stderr.decode()[:300]))
            continue
        fixes = [f for d in report["diagnostics"] for f in diag_json.fixes(d)
                 if f["behaviour"] and f["behaviour"] != "vouch"]
        if not fixes:
            failures.append("%s: no fix offered" % name)
        for f in fixes:
            count += 1
            if f.get("behaviour") != label:
                failures.append("%s: %s is %s (%s), expected %s" %
                                (name, f["title"], f.get("behaviour"), f.get("order"), label))
            elif word and word not in (f.get("order") or ""):
                failures.append("%s: %s: `%s` not in %r" % (name, f["title"], word, f.get("order")))
    with_library = library(ironc, failures)
    print("fixes with a pinned label: %d, and %d with a library linked" % (count, with_library))
    for f in failures:
        print("FAIL: " + f)
    if failures or count == 0 or with_library == 0:
        print("borrow_fix_labels FAILED (%d)" % len(failures))
        return 1
    print("borrow_fix_labels OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
