#!/usr/bin/env python3
"""A call that is lent an element of a list pins the list unless its callee
cannot change a list of such elements (#3648).

A method called on an element of a growable list, and a function given one
for a `var` parameter, work at the element's address in the buffer of the
list. The list is pinned for the call, so what would free or move the buffer
stops the program. A callee that only writes Strings, changes lists of other
elements or reads a socket can do neither, and its call takes no pin.

  stopped  the callee changes the list in each way a program has (the list
           itself, what owns it, a handle, a function value, an interface, a
           drop block, another function): the program stops at the change with
           the message of the pin, in the unchecked and in the release build.
  quiet    callees that leave such lists alone: the program runs to its end,
           and the C of the caller has no pin. The same caller with a callee
           that appends to the list has one.

Usage: rows_pin.py IRONC REPO WORK_DIR [NAME...]
"""

import pathlib
import re
import subprocess
import sys

MESSAGE = "list changed while a pointer to one of its elements is in use"

ROW = """
object Row {{
    var n: Int
    var name: String
    init(n: Int, name: String) {{
        self.n = n
        self.name = name
    }}
    func work() {{
        {body}
        self.n += 1
    }}
}}
func worker(var r: Row) {{
    {var_body}
    r.n += 1
}}
"""

# name: (declarations, statement in the callee, set up in main, the place of the list)
STOPPED = {
    "grown": ("var rows: [Row] = []", "for i in range(100) { rows.push(Row(i, \"new\")) }", "", "rows"),
    "cleared": ("var rows: [Row] = []", "rows.clear()", "", "rows"),
    "replaced": ("var rows: [Row] = []", "rows = []", "", "rows"),
    "taken": ("var rows: [Row] = []", "val gone = rows.take()\n        println(\"{gone.len()}\")", "", "rows"),
    "popped": ("var rows: [Row] = []", "rows.pop()\n        rows.pop()", "", "rows"),
    "reversed": ("var rows: [Row] = []", "rows.reverse()", "", "rows"),
    "owner_replaced": ("object Table {\n    var rows: [Row]\n    init() { self.rows = [] }\n}\nvar table: Table = Table()", "table = Table()", "",
                       "table.rows"),
    "handle": ("object Table {\n    var rows: [Row]\n    init() { self.rows = [] }\n}\nval table: shared Table = shared Table()", "table.rows = []", "",
               "table.rows"),
    "outer_list": ("object Group {\n    var rows: [Row]\n    init() { self.rows = [] }\n}\nvar groups: [Group] = [Group()]", "groups.clear()", "",
                   "groups[0].rows"),
    "list_of_lists": ("var groups: [[Row]] = [[]]", "groups[0] = []", "", "groups[0]"),
    "function_value": ("var rows: [Row] = []\nfunc clears() { rows.clear() }\nfunc none() {}\nvar hook: func() -> Void = none", "hook()",
                       "hook = clears", "rows"),
    "interface": ("var rows: [Row] = []\ninterface Step { func step() }\n"
                  "object Clears impl Step { val n: Int\n    func step() { rows.clear() } }\n"
                  "object Waits impl Step { val n: Int\n    func step() {} }\n"
                  "var steps: [Step] = []", "for i in range(steps.len()) { steps[i].step() }", "steps.push(Waits(1))\n    steps.push(Clears(2))",
                  "rows"),
    "drop_block": ("var rows: [Row] = []\nobject Last { val n: Int\n    drop { rows.clear() } }\n"
                   "func ends() { val last = Last(1)\n    println(\"{last.n}\") }", "ends()", "", "rows"),
    "two_calls_down": ("var rows: [Row] = []\nfunc second() { rows.clear() }\nfunc first(deep: Int) {\n"
                       "    if deep > 0 { first(deep - 1) } else { second() }\n}", "first(3)", "", "rows"),
    "generic": ("var rows: [Row] = []\nfunc emptied[T](var xs: [T]) { xs.clear() }", "emptied(rows)", "", "rows"),
}

QUIET = """
import net

object Other {
    var k: Int
    init(k: Int) { self.k = k }
}
object Row {
    var n: Int
    var name: String
    val socket: TcpSocket
    init(n: Int, name: String, socket: TcpSocket) {
        self.n = n
        self.name = name
        self.socket = socket
    }
    func rename(to: String) {
        self.name = self.name + to
        self.n += 1
    }
    func counts(var others: [Other], var numbers: [Int]) {
        others.push(Other(self.n))
        others = []
        numbers.push(self.n)
        self.n += 1
    }
    func reads() -> Bool {
        match TcpSocket.read(self.socket, 16, 0) {
            Result.Ok(text) -> {
                if text == null { return false }
                self.name = text
                return true
            }
            Result.Err(e) -> {
                match e {
                    NetError.TimedOut(_, _, _) -> return true
                    else -> return false
                }
            }
        }
        return false
    }
    func sends(text: String) -> Bool {
        return TcpSocket.write(self.socket, text, 0).is_ok()
    }
    func grows(var rows: [Int], n: Int) {
        more(n)
        rows.push(n)
    }
}
object Table {
    var rows: [Row]
    init() { self.rows = [] }
    func rename(at: Int) { self.rows[at].rename("b") }
}
var all: [Row] = []
func more(n: Int) { if n > 1000 { all = [] } }
func renamed(var r: Row, to: String) { r.name = r.name + to }
func grown(var r: Row, n: Int) {
    more(n)
    r.n += 1
}
func quiet_method(var table: Table) { table.rows[0].rename("a") }
func quiet_argument(var table: Table) { renamed(table.rows[0], "c") }
func quiet_lists(var table: Table, var others: [Other], var numbers: [Int]) { table.rows[1].counts(others, numbers) }
func quiet_read(var table: Table) -> Bool { return table.rows[1].reads() }
func quiet_write(var table: Table) -> Bool { return table.rows[1].sends("x") }
func pinned_method(var table: Table, var numbers: [Int]) { table.rows[0].grows(numbers, 1) }
func pinned_argument(var table: Table) { grown(table.rows[0], 1) }

func main() {
    var table = Table()
    for i in range(3) { table.rows.push(Row(i, "r{i}", TcpSocket(-1, 0))) }
    var others: [Other] = []
    var numbers: [Int] = []
    quiet_method(table)
    table.rename(0)
    quiet_argument(table)
    quiet_lists(table, others, numbers)
    println("{quiet_read(table)} {quiet_write(table)}")
    pinned_method(table, numbers)
    pinned_argument(table)
    for r in table.rows { println("{r.n} {r.name}") }
    println("{others.len()} {numbers.len()}")
}
"""
QUIET_OUT = "false false\n3 r0abc\n2 r1\n2 r2\n0 2\n"


def fail(text):
    print(f"FAIL: {text}")
    sys.exit(1)


def build(ironc, work, name, source, *flags):
    (work / f"{name}.iron").write_text(source)
    got = subprocess.run([ironc, "build", *flags, f"{name}.iron", "-o", f"{name}.bin"], cwd=work, text=True,
                         stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    return got.returncode, got.stdout


def stopped_program(way, form):
    declarations, body, setup, place = STOPPED[way]
    row = ROW.format(body=body if form == "method" else "self.n += 0",
                     var_body=body.replace("\n        ", "\n    ") if form == "argument" else "r.n += 0")
    call = f"{place}[0].work()" if form == "method" else f"worker({place}[0])"
    return (f"{row}\n{declarations}\nfunc main() {{\n    {setup}\n    for i in range(3) {{ {place}.push(Row(i, \"r\")) }}\n"
            f"    println(\"before\")\n    {call}\n    println(\"after\")\n}}\n")


def main():
    ironc, repo, work = pathlib.Path(sys.argv[1]).resolve(), pathlib.Path(sys.argv[2]), pathlib.Path(sys.argv[3])
    names = sys.argv[4:]
    work.mkdir(parents=True, exist_ok=True)
    ran = 0
    for way in STOPPED:
        if names and way not in names:
            continue
        for form in ("method", "argument"):
            for flags in (["--borrow-check=off"], ["--borrow-check=off", "--release"]):
                name = f"{way}_{form}"
                code, text = build(ironc, work, name, stopped_program(way, form), *flags)
                if code:
                    fail(f"{name} {flags} does not build:\n{text}")
                got = subprocess.run([work.resolve() / f"{name}.bin"], cwd=work, text=True, capture_output=True)
                if got.returncode not in (134, -6, 0xC0000409) or MESSAGE not in got.stderr or "after" in got.stdout:
                    fail(f"{name} {flags} was not stopped by the pin: exit {got.returncode}\n{got.stdout}{got.stderr}")
                ran += 1
    if not names or "quiet" in names:
        for flags in ([], ["--release"]):
            code, text = build(ironc, work, "quiet", QUIET, *flags)
            if code:
                fail(f"quiet {flags} does not build:\n{text}")
            got = subprocess.run([work.resolve() / "quiet.bin"], cwd=work, text=True, capture_output=True)
            if got.returncode or got.stdout != QUIET_OUT:
                fail(f"quiet {flags}: exit {got.returncode}\n{got.stdout}{got.stderr}")
            ran += 1
        code, text = build(ironc, work, "quiet", QUIET, "--emit-c")
        emitted = (work / ".iron-build" / "quiet.bin.c").read_text() if not code else fail(f"--emit-c: {text}")
        bodies = dict(re.findall(r"^[^\n;]*\bIron_(\w+)\([^;{]*\) \{\n(.*?)^\}", emitted, re.S | re.M))
        for function, body in bodies.items():
            held = re.search(r"\biron_list_(row_)?pin\(", body) is not None
            if function.startswith("quiet_") and held:
                fail(f"{function} pins the list its callee cannot change:\n{body}")
            if function.startswith("pinned_") and not held:
                fail(f"{function} does not pin the list its callee may change:\n{body}")
            ran += function.startswith(("quiet_", "pinned_"))
        if sum(f.startswith("quiet_") for f in bodies) != 5 or sum(f.startswith("pinned_") for f in bodies) != 2:
            fail(f"the C has not the 5 quiet_ and 2 pinned_ functions: {sorted(bodies)}")
    # shared_change.c takes the natives of net to run no code of the program.
    if "Iron_Closure" in (repo / "src/stdlib/iron_net.c").read_text():
        fail("src/stdlib/iron_net.c handles a function value: take its natives off the list in shared_change.c "
             "(net_native_of_values)")
    print(f"rows_pin OK ({ran} checks)")


if __name__ == "__main__":
    main()
