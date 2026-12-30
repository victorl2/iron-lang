#!/usr/bin/env python3
"""unused_code.py IRONC DIR -- what a program does not use does not change
how a value is given to a call (#3098).

An operand read by value is copied where a lock or an atomic may order the
write of another task. Every function of an imported module is in the module
the compiler decides on, called or not: a library that has a lock, imported
and not used, must leave the C as it is, and one that is used must not.
"""
import os
import subprocess
import sys

BASE = """
object Wide {
    var r: Int
    var xs: [Int]
    init(r: Int) {
        self.r = r
        self.xs = [r, r + 1, r + 2]
    }
    readonly func total() -> Int { return self.xs[0] * 10 + self.r }
}
var w = Wide(3)
func go(v: Wide) -> Int {
    w.r += 100
    val t = spawn("a") { println("task") }
    await t
    return v.total()
}
func main() {
    println("callee {go(w)}")
%s}
"""
# name: (imports, a line of main, whether the operand is copied)
CASES = {
    "nothing": ("", "", False),
    "atomic_unused": ("import atomic", "", False),
    "regex_unused": ("import regex", "", False),
    "both_unused": ("import atomic\nimport regex", "", False),
    "lock_used": ("", "    val m = Mutex[Int](0)\n    m.lock().set(1)\n", True),
    "atomic_used": ("import atomic", '    val n = AtomicInt.new(1)\n    println("{n.get()}")\n', True),
    # (the lock and the atomic are inside the library)
    "regex_used": ("import regex", '    println("{Regex.compile("a+").is_ok()}")\n', True),
}


def main():
    ironc, out = os.path.abspath(sys.argv[1]), sys.argv[2]
    env = dict(os.environ, IRON_OFFLINE="1")
    fails = 0
    for name, (imports, line, copied) in CASES.items():
        d = os.path.join(out, name)
        os.makedirs(d, exist_ok=True)
        with open(os.path.join(d, name + ".iron"), "w") as f:
            f.write(imports + BASE % line)
        r = subprocess.run([ironc, "build", "--emit-c", name + ".iron"], cwd=d, env=env,
                           capture_output=True, text=True, timeout=300)
        c = os.path.join(d, ".iron-build")
        text = "".join(open(os.path.join(c, n)).read() for n in sorted(os.listdir(c)) if n.endswith(".c")) \
            if r.returncode == 0 and os.path.isdir(c) else ""
        if "Iron_go(" not in text:
            print("FAIL %s: no C\n%s%s" % (name, r.stdout, r.stderr))
            fails += 1
        elif ("_lent_copy(" in text) != copied:
            print("FAIL %s: the operand is %scopied" % (name, "not " if copied else ""))
            fails += 1
    if fails:
        sys.exit(1)
    print("lent_unused_code OK (%d programs)" % len(CASES))


main()
