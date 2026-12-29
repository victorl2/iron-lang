#!/usr/bin/env bash
# The methods of a library's implementors that come from its interface or
# from a patch are in the library's stub (#2886). The compiler copies a
# default method into each implementor that has none of its own; the library's
# archive defines the copies, and a program that did not see them declared
# made its own: "multiple definition" at the link.
#
# Each program is built twice, against the stub and archive and as one source
# with the library, and must print the same, with the borrow checker off and
# on:
# - defaults: a readonly, a mutating, a pure and a static default, called on
#   the object, through the interface, by the library and by the program;
#   one that names `Self`; one of a private implementor; one that calls a
#   private function of the library.
# - patches: an implementor whose `impl` list and methods are in a patch, and
#   one whose patch replaces the default.
# - generic: an instance of a generic implementor, which the program makes,
#   gets its copy of the default from the program.
# A default that changes its receiver under a view is refused with both.
# Usage: stub_iface_defaults.sh IRON_BIN
set -uo pipefail
IRON="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
BIN="$(dirname "${IRON}")"
IRONC="${BIN}/ironc"
export PATH="${BIN}:${PATH}"
WORK="$(mktemp -d -t iron-stub-defaults-XXXXXX)"
trap 'rm -rf "${WORK}"' EXIT
fail() { echo "FAIL: $*"; exit 1; }

# setup NAME: a library from lib.iron (stdin), built.
setup() {
    mkdir -p "${WORK}/$1/lib/src"
    cd "${WORK}/$1" || fail "no directory for $1"
    printf '[package]\nname = "wares"\nversion = "0.1.0"\ntype = "lib"\n' > lib/iron.toml
    cat > lib/src/lib.iron
    (cd lib && iron build > build.log 2>&1) || { cat lib/build.log; fail "$1: library build"; }
    [ -f lib/target/wares.iron-stub ] || fail "$1: no stub written"
}

pack() {   # pack: package.iron from the stub and app.iron, one.iron from the sources
    {
        printf '%s\n' "-- @file: \"wares.iron-stub\" @line: 1 @lines: $(wc -l < lib/target/wares.iron-stub | tr -d ' ')"
        cat lib/target/wares.iron-stub
        printf '%s\n' '-- @file: "app.iron" @line: 1'
        cat app.iron
    } > package.iron
    cat lib/src/lib.iron app.iron > one.iron
}

# run NAME: app.iron against the stub prints app.expected, as the one source does.
run() {
    pack
    local mode
    for mode in off on; do
        "${IRONC}" build --borrow-check=${mode} --packed-source package.iron -Llib/target -lwares \
            -o app.bin > build.log 2>&1 || { cat build.log; fail "$1 (${mode}): build against the stub"; }
        ./app.bin > app.out 2>&1 || { cat app.out; fail "$1 (${mode}): exit code"; }
        diff app.expected app.out || fail "$1 (${mode}): output against the stub"
    done
    "${IRONC}" build one.iron -o one.bin > build.log 2>&1 || { cat build.log; fail "$1: one source"; }
    ./one.bin > one.out 2>&1
    diff app.expected one.out || fail "$1: output of the one source"
}

setup defaults <<'IRON'
pub func name(i: Int) -> String { return "name number {i} long enough for the heap" }
func hidden(x: Int) -> Int { return x + 40 }
pub interface Order {
    readonly func label() -> String
    readonly func twice() -> String { return self.label() + "|" + self.label() }
    func rename(s: String)
    func again(s: String) -> [String] {
        self.rename(s + "!")
        return [self.label(), s]
    }
    pure func fee(k: Int) -> Int { return k * 2 }
    static func lots() -> Int { return hidden(2) }
}
pub interface Mk {
    static func both() -> Int {
        val a = Self.make()
        val b = Self()
        return a.v() + b.v()
    }
    readonly func v() -> Int
}
pub object Limit impl Order {
    pub var tag: String
    pub init(tag: String) { self.tag = tag }
    pub readonly func label() -> String { return "L:" + self.tag }
    pub func rename(s: String) { self.tag = s }
}
pub object Market impl Order {
    pub var tag: String
    pub init(tag: String) { self.tag = tag }
    pub readonly func label() -> String { return "M:" + self.tag }
    pub func rename(s: String) { self.tag = s }
    pub readonly func twice() -> String { return "own " + self.tag }
}
object Hidden impl Order, Mk {
    var tag: String
    val n: Int
    init() {
        self.tag = "hidden"
        self.n = 6
    }
    init make() {
        self.tag = "made here"
        self.n = 9
    }
    readonly func label() -> String { return "H:" + self.tag }
    func rename(s: String) { self.tag = s }
    readonly func v() -> Int { return self.n }
}
pub object Pair impl Mk {
    pub var a: Int
    pub init() { self.a = 5 }
    pub init make() { self.a = 7 }
    pub readonly func v() -> Int { return self.a }
}
pub func secret() -> Order { return Hidden() }
pub func show(o: Order) -> String { return o.twice() }
pub func inside() -> String { return "{Limit("in").twice()} {Pair.both()} {Hidden.both()}" }
IRON
cat > app.iron <<'IRON'
func main() {
    val o = Limit(name(1))
    println(o.twice())
    println("{o.fee(4)} {Limit.lots()} {Market.lots()} {Pair.both()}")
    var m = Market(name(2))
    val got = m.again(name(3))
    println("{got[0]} {got[1]}")
    println(m.twice())
    println(show(o))
    println(show(m))
    println(inside())
    var s = secret()
    println("{s.twice()} {s.again("x")[0]} {s.fee(1)}")
    val all: [Order] = [Limit("a"), Market("b")]
    for x in all { println(x.twice()) }
}
IRON
cat > app.expected <<'TXT'
L:name number 1 long enough for the heap|L:name number 1 long enough for the heap
8 42 42 12
M:name number 3 long enough for the heap! name number 3 long enough for the heap
own name number 3 long enough for the heap!
L:name number 1 long enough for the heap|L:name number 1 long enough for the heap
own name number 3 long enough for the heap!
L:in|L:in 12 15
H:hidden|H:hidden H:x! 2
L:a|L:a
own b
TXT
run defaults

# A default the archive holds keeps its contract: it changes what a view reads.
cat > app.iron <<'IRON'
func main() {
    var m = Limit(name(2))
    val v = m.tag.bytes()
    val got = m.again(name(3))
    println("{v.len()} {got.len()}")
}
IRON
pack
"${IRONC}" check --borrow-check=on --packed-source package.iron > stub.log 2>&1
"${IRONC}" check --borrow-check=on one.iron > one.log 2>&1
[ "$(grep -o '^error\[E[0-9]*\]' stub.log | sort -u)" = "$(grep -o '^error\[E[0-9]*\]' one.log | sort -u)" ] ||
    { cat stub.log one.log; fail "a changed receiver: the stub and the source differ"; }

setup patches <<'IRON'
pub interface Order {
    readonly func label() -> String
    readonly func twice() -> String { return self.label() + "|" + self.label() }
}
pub object Limit {
    pub val tag: String
}
patch object Limit impl Order {
    readonly func label() -> String { return "P:" + self.tag }
}
pub object Market impl Order {
    pub val tag: String
    pub readonly func label() -> String { return "M:" + self.tag }
}
patch object Market {
    readonly func twice() -> String { return "patched " + self.tag }
}
pub func show(o: Order) -> String { return o.twice() }
IRON
cat > app.iron <<'IRON'
func main() {
    val l = Limit("one")
    val m = Market("two")
    println("{l.label()} {l.twice()} {show(l)}")
    println("{m.label()} {m.twice()} {show(m)}")
}
IRON
cat > app.expected <<'TXT'
P:one P:one|P:one P:one|P:one
M:two patched two patched two
TXT
run patches

setup generic <<'IRON'
pub interface Order {
    readonly func label() -> String
    readonly func twice() -> String { return self.label() + "|" + self.label() }
}
pub object Limit impl Order {
    pub val tag: String
    pub readonly func label() -> String { return "L:" + self.tag }
}
pub object Wrap[T] impl Order {
    pub val x: T
    pub readonly func label() -> String { return "W" }
}
pub func show(o: Order) -> String { return o.twice() }
IRON
cat > app.iron <<'IRON'
func main() {
    println("{Wrap[Int](1).twice()} {Wrap[String]("s").twice()} {Limit("a").twice()} {show(Limit("b"))}")
}
IRON
printf 'W|W W|W L:a|L:a L:b|L:b\n' > app.expected
run generic
echo "stub_iface_defaults OK"
