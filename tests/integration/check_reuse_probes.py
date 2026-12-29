"""Pairs of programs for the tests of src/analyzer/check_reuse.h (#3515).

In each pair one edit makes a function report something although the edit does
not touch it: the part of its key that covers what it reads there is the only
reason why it is looked at again. `first` is a program that adds to the table,
`then` the same after the edit, checked with the flags `after`.

`again`: no program is known where leaving the part out changes a report. The
function of that name still has to be looked at after the edit, since what it
reads may have changed.

check_reuse_parts.py takes the parts of the key away one at a time and wants a
probe to notice; check_reuse_edits.py mixes the probes into its random
programs. A number takes the place of `@`, so that several fit in one program.
"""
import re
from collections import namedtuple

# `base` is `first` without `main`; the edit changes `old` to `new` in it, or
# adds `new` when `old` is "".
Probe = namedtuple("Probe", "name first then before after again base old new")

ON = ["--borrow-check=on"]
PACKED = ON + ["--packed-source"]

# (A function that leads to a task has the whole program in its key. These
# programs keep away from tasks, or no other part would be missed.)
NAMES = '''\
func name@(i: Int) -> String { return "name number {i} long enough for the heap" }
var gs@ = [name@(1), name@(2)]
'''

VIEW = '''\
func under@() {
    val v = gs@.view()
    %s
    println(v[0].upper())
}
'''

LOUD = '''\
object Loud@ {
    val n: Int
    init(n: Int) { self.n = n }
    drop { gs@ = [name@(7)] }
}
'''

PART = '''\
interface Part@ { func weight() -> Int { return 1 } }
object Quiet@ impl Part@ { val n: Int }
var part@: Part@ = Quiet@(1)
'''

MAIN = "func main() { %s }\n"


def numbered(text, n):
    """`text` with `n` for every `@` that is not of a file marker."""
    return re.sub(r"@(?!(?:file|line|lines): )", str(n), text)


def probe(name, base, extra="", before=ON, after=ON, calls="under@()", swap=None, again=""):
    """The edit adds `extra`, or changes `swap` = (old, new)."""
    first = base + MAIN % calls
    then = first.replace(swap[0], swap[1]) if swap else first + extra
    assert first != then or before != after, name
    old, new = swap or ("", extra)
    return Probe(name, first, then, before, after, again, base, old, new)


def stub_probe(name):
    """A library that comes as a stub, and a file that uses it."""
    def program(changes):
        stub = ("-- iron-stub-borrow: 12\n\n" + changes + "pub var gs@: [String]\n\n"
                "func __iron_changes_types_lib(_0: [String]) {\n}\n")
        return ('// @file: "lib.iron-stub" @line: 1 @lines: %d\n' % stub.count("\n") + stub +
                '// @file: "main.iron" @line: 1\n'
                "func zero@() -> Int { return 0 }\nvar call@: func() -> Int = zero@\n" +
                VIEW % "call@ = zero@" + MAIN % "under@()")
    return Probe(name, program(""),
                 program("//iron:changes global(gs@){[String]}\n"
                         "func __iron_changes_blocks_lib() {\n}\n\n"), PACKED, PACKED, "", "", "", "")


PROBES = [
    # The value that is replaced may be of the new type, whose field runs a
    # `drop` block that was in the program before. Nothing of this is named by
    # `under`, by what it calls or by the interface.
    probe("an object implements an interface", NAMES + LOUD + PART +
          VIEW % "part@ = Quiet@(2)",
          "object Holder@ impl Part@ { val held: Loud@ }\n"),
    probe("a patch implements an interface", NAMES + LOUD + PART +
          "object Holder@ { val held: Loud@ }\n" + VIEW % "part@ = Quiet@(2)",
          "patch object Holder@ impl Part@ { }\n"),
    # A function value may have captured a value of any type.
    probe("a type with a drop block appears", NAMES +
          "func zero@() -> Int { return 0 }\nvar call@: func() -> Int = zero@\n" +
          VIEW % "call@ = zero@", LOUD),
    # The same block in a library that comes as a stub: it stands under a
    # function no program can name.
    stub_probe("a library changes what its hidden blocks do"),
    # Nothing names the type of a number.
    probe("a type of the library gets a method", NAMES + VIEW % "val n = 1",
          "patch object Int { readonly func added@() -> Int { return 1 } }\n", again="under@"),
    probe("a name of the library is taken", NAMES + VIEW % "val y = 1.0",
          "object StringBuilder { val n: Int }\n", again="under@"),
    probe("an import", NAMES + VIEW % "val n = 1", "import nowhere\n", again="under@"),
    probe("a list gets a method", NAMES + VIEW % "val n = 1",
          "func [T].added@() -> Int { return 1 }\n", again="under@"),
    probe("a method of the same name appears",
          NAMES + "object A@ { val n: Int\n func same@() -> Int { return 1 } }\n" +
          VIEW % "val k = A@(1).same@()", "object B@ { val n: Int }\n"
          "patch object B@ { func same@() -> Int { return 2 } }\n", again="under@"),
    # The function itself, and what it calls.
    probe("the function changes", NAMES + "func under@() {\n    gs@ = [name@(3)]\n"
          "    val v = gs@.view()\n    println(v[0].upper())\n}\n",
          swap=("    gs@ = [name@(3)]\n    val v = gs@.view()\n",
                "    val v = gs@.view()\n    gs@ = [name@(3)]\n")),
    probe("a function that is called changes", NAMES + "func change@() { val n = 1 }\n" +
          VIEW % "change@()", swap=("{ val n = 1 }", "{ gs@ = [name@(3)] }")),
    probe("a method that is called changes", NAMES +
          "object Box@ { val n: Int\n func change() -> Int { val n = 1\n return n } }\n" +
          VIEW % "val k = Box@(1).change()", swap=("{ val n = 1\n", "{ gs@ = [name@(3)]\n val n = 1\n")),
    # A directive is about the declaration below it.
    probe("a function gets a directive", "func other@() -> Int { return 1 }\n\n"
          "func walks@(n: Int) -> Int {\n    if n <= 0 { return 0 }\n    return walks@(n - 1)\n}\n",
          calls="println(\"{walks@(3)}\")", swap=("func walks@(", "//iron:inline\nfunc walks@(")),
    # One warning, always there: the second check has to say it again.
    probe("a warning is said each time", "func warns@() -> Int {\n    var n = 1\n    return n\n}\n",
          "func other@() {}\n", calls="println(\"{warns@()}\")"),
    probe("one method of two warns",
          "object Two@ {\n    val n: Int\n    func a() -> Int { return 1 }\n"
          "    func b() -> Int {\n        var n = 1\n        return n\n    }\n}\n",
          "func other@() {}\n", calls="println(\"{Two@(1).a() + Two@(1).b()}\")"),
    probe("an instance of two goes",
          "func twice@[T](x: T) -> T {\n    var y = x\n    return y\n}\n"
          "func one@() { println(\"{twice@(1)}\")\n println(twice@(\"a\")) }\n", calls="one@()",
          swap=("println(\"{twice@(1)}\")\n", "")),
    # A function that starts a task may be told of any write of a global.
    probe("a function that is not called writes a global",
          "var hits@: Int = 0\nfunc read@() -> Int { return hits@ }\n"
          "func under@() {\n    val t = spawn(\"t\") { return read@() }\n"
          "    val r = await t\n    println(\"{r}\")\n}\n",
          "func writes@() { hits@ = 5 }\n", again="under@"),
]
