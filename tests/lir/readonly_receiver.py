"""A large numeric receiver can be lent only for the duration of a read."""
import subprocess
import sys
import tempfile
from pathlib import Path


CODER = """object Coder {
    var a: [UInt32]
    var b: [Int]
    var c: [UInt8]
    var big: [Int; 32]
    var n: Int
    init() { self.a = fill(16, UInt32(1))
        self.b = fill(16, 2)
        self.c = fill(16, UInt8(3))
        self.big = [0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0]
        self.n = 0 }
    //iron:noinline
    readonly func price(i: Int) -> Int { return Int(self.a[i]) + self.b[i] + self.big[i] }
    func step(i: Int) { self.n += self.price(i & 15) }
}
func main(args: [String]) {
    var z = Coder()
    for i in range(args.len() + 100) { z.step(i) }
    println("{z.n}")
}
"""
TABLE = """object Table {
    var head: Int
    val data: [Int; 5]
    init(n: Int) { self.head = n  self.data = [10,20,30,40,50] }
    //iron:noinline
    readonly func lookup(i: Int) -> Int { return self.head + self.data[i] }
    //iron:noinline
    readonly func after_call() -> Int { change()  return self.head }
    //iron:noinline
    readonly func held(i: Int) -> Int { return self.head + i }
    func tick(i: Int) { self.head = self.lookup(i) }
}
var g = Table(42)
func change() -> Int { g.head += 1  return 5 }
func from_param(t: Table) -> Int { return t.lookup(1) }
func main() {
    var t = Table(8)
    println("{t.lookup(0)}")
    t.tick(1)
    println("{from_param(t)}")
    println("{g.after_call()} {g.head}")
    println("{g.held(change())} {g.head}")
}
"""


def run(compiler, root, name, program, expected, mode):
    source = root / (name + ".iron")
    source.write_text(program, encoding="utf-8")
    exe = root / name
    cmd = [compiler, "build", "--release", "--borrow-check=" + mode, source.name]
    subprocess.run([*cmd, "--emit-c"], cwd=root, check=True)
    text = (root / ".iron-build" / (name + ".c")).read_text(encoding="utf-8")
    subprocess.run([*cmd, "-o", str(exe)], cwd=root, check=True)
    result = subprocess.check_output([str(exe)], cwd=root, text=True)
    assert result == expected, (name, mode, result)
    return text


def check(compiler, root):
    for mode in ["off", "on", "strict"]:
        text = run(compiler, root, "coder", CODER, "300\n", mode)
        assert "Iron_coder_price(Iron_Coder const *" in text, mode
        assert "Iron_coder_price((*_v1)" not in text, mode
    # Reentry while the method runs and a change in a later argument
    # must still see the same snapshots as before the optimization.
    text = run(compiler, root, "table", TABLE, "18\n48\n42 43\n48 44\n", "off")
    assert "Iron_table_lookup(Iron_Table const *" in text
    for method in ("after_call", "held"):
        assert "Iron_table_" + method + "(Iron_Table _v1" in text


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        check(str(Path(sys.argv[1]).resolve()), Path(tmp))
