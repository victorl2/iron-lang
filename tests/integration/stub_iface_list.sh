#!/usr/bin/env bash
# Interface values and lists of them across a library boundary (#1684).
# A library and its consumer are two builds that each emit the tag, the
# union and the split list of an interface both know. What they emit has to
# follow from the declarations in the stub alone, so the two agree whatever
# the code of either build does: which implementors it constructs, which
# fields it reads, how it walks a list, a `layout:` hint, `unordered`.
#
# For each build mode the library is built, then each consumer program is
# built against its stub and run; the output is compared with the expected
# one. The tag enum, the union and the split list struct of every interface
# are then compared between the library's C and the consumer's C.
# Usage: stub_iface_list.sh IRON_BIN
set -uo pipefail
IRON="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
BIN="$(dirname "${IRON}")"
IRONC="${BIN}/ironc"
# shellcheck source=tests/support/borrow_mode.sh
. "$(dirname "$0")/../support/borrow_mode.sh"
build_unchecked
export PATH="${BIN}:${PATH}"
WORK="$(mktemp -d -t iron-stub-iface-list-XXXXXX)"
trap 'rm -rf "${WORK}"' EXIT
fail() { echo "FAIL: $*"; exit 1; }
mkdir -p "${WORK}/lib/src"
cd "${WORK}/lib"

cat > iron.toml <<'TOML'
[package]
name = "wares"
version = "0.1.0"
type = "lib"
TOML

cat > src/lib.iron <<'IRON'
pub interface Shape {
    readonly func area() -> Int
}
pub object Sq impl Shape {
    pub val side: Int
    pub readonly func area() -> Int { return self.side * self.side }
}
pub object Rect impl Shape {
    pub val w: Int
    pub val h: Int
    pub readonly func area() -> Int { return self.w * self.h }
}
-- Never constructed by the library.
pub object Tri impl Shape {
    pub val b: Int
    pub val h: Int
    pub readonly func area() -> Int { return self.b * self.h / 2 }
}
-- Private, and constructed only here.
object Hidden impl Shape {
    val a: Int
    val b: Int
    val c: Int
    readonly func area() -> Int { return self.a + self.b + self.c }
}
pub func make() -> [Shape] {
    val xs: [Shape] = [Sq(3), Rect(2, 5), Hidden(1, 2, 3), Sq(4)]
    return xs
}
pub func total(xs: [Shape]) -> Int {
    var n = 0
    for s in xs { n = n + s.area() }
    return n
}
pub func grow(var xs: [Shape]) {
    xs.push(Hidden(4, 5, 6))
    xs.insert(0, Rect(3, 3))
}
pub func last_area(xs: [Shape]) -> Int { return xs[xs.len() - 1].area() }
pub func pick(n: Int) -> Shape {
    if n > 0 { return Hidden(2, 5, 1) }
    return Sq(2)
}
pub func area_of(s: Shape) -> Int { return s.area() }

-- Every literal of this interface in the library is unordered.
pub interface Coin {
    readonly func worth() -> Int
}
pub object Penny impl Coin {
    pub val n: Int
    pub readonly func worth() -> Int { return self.n }
}
pub object Dime impl Coin {
    pub val n: Int
    pub val extra: Int
    pub readonly func worth() -> Int { return self.n * 10 }
}
pub func purse() -> [Coin, unordered] {
    val xs: [Coin, unordered] = [Penny(1), Dime(2, 0), Penny(3)]
    return xs
}
pub func worth(xs: [Coin, unordered]) -> Int {
    var n = 0
    for c in xs { n = n + c.worth() }
    return n
}

-- Many fields, the first two shared, and loops that read one of them.
pub interface Body {
    readonly func ident() -> Int
    readonly func mass() -> Int
}
pub object Ball impl Body {
    pub val id: Int
    pub val m: Int
    pub val x: Int
    pub val y: Int
    pub val z: Int
    pub val r: Int
    pub readonly func ident() -> Int { return self.id }
    pub readonly func mass() -> Int { return self.m + self.r }
}
pub object Cube impl Body {
    pub val id: Int
    pub val m: Int
    pub val x: Int
    pub val y: Int
    pub val z: Int
    pub val e: Int
    pub val f: Int
    pub readonly func ident() -> Int { return self.id }
    pub readonly func mass() -> Int { return self.m + self.e + self.f }
}
pub func bodies() -> [Body] {
    val xs: [Body, layout: soa] = [Ball(1, 2, 3, 4, 5, 6), Cube(7, 8, 9, 10, 11, 12, 13), Ball(14, 15, 16, 17, 18, 19)]
    return xs
}
pub func ids(xs: [Body]) -> Int {
    var n = 0
    for b in xs { n = n + b.ident() }
    return n
}

-- An implementor that owns memory.
pub interface Named {
    readonly func label() -> String
}
pub object Tag impl Named {
    pub val name: String
    pub val n: Int
    pub readonly func label() -> String { return "{self.name}#{self.n}" }
}
pub object Num impl Named {
    pub val n: Int
    pub readonly func label() -> String { return "num{self.n}" }
}
pub func names() -> [Named] {
    val xs: [Named] = [Tag("a", 1), Num(2), Tag("b", 3)]
    return xs
}
pub func join(xs: [Named]) -> String {
    var s = ""
    for x in xs { s = s + x.label() + " " }
    return s
}

-- One implementor much larger than the other.
pub interface Load {
    readonly func sum() -> Int
}
pub object Small impl Load {
    pub val a: Int
    pub readonly func sum() -> Int { return self.a }
}
pub object Huge impl Load {
    pub val a: Int
    pub val b: Int
    pub val c: Int
    pub val d: Int
    pub val e: Int
    pub val f: Int
    pub val g: Int
    pub val h: Int
    pub val i: Int
    pub val j: Int
    pub val k: Int
    pub val l: Int
    pub readonly func sum() -> Int { return self.a + self.f + self.l }
}
pub func loads() -> [Load] {
    val xs: [Load] = [Small(1), Huge(1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12)]
    return xs
}
pub func sum_loads(xs: [Load]) -> Int {
    var n = 0
    for x in xs { n = n + x.sum() }
    return n
}
pub func heavy() -> Load { return Huge(1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12) }

-- A public object that holds a list.
pub object Scene {
    var items: [Shape]
    pub init() { self.items = [] }
    pub func add(s: Shape) { self.items.push(s.copy()) }
    pub readonly func area() -> Int {
        var n = 0
        for s in self.items { n = n + s.area() }
        return n
    }
    pub func take() -> [Shape] { return self.items.take() }
}

-- Private, and implements nothing the stub declares.
object Unrelated { val n: Int }
pub func unrelated() -> Int { return Unrelated(1).n }
IRON

# The layout of interface `$2` in the C file `$1`: its tag enum, its union
# and its split list struct, comments removed.
layout_of() {
    awk -v i="Iron_$2" '
        $0 == "typedef enum " i "_Tag {" { on = 1 }
        $0 == "typedef union {" { buf = ""; un = 1 }
        un { buf = buf $0 "\n"; if ($0 == "} " i "_data_t;") { printf "%s", buf; un = 0 } else if ($0 ~ /^}/) un = 0; next }
        $0 == "/* Split collection for " i " */" { on = 1; next }
        on { print }
        on && $0 ~ /^}/ { on = 0 }
    ' "$1" | sed 's@ */\*.*\*/@@'
}

for mode in dev release; do
    flag=""; [ "${mode}" = release ] && flag="--release"
    cd "${WORK}/lib"
    rm -rf target .iron-build
    iron build ${flag} --emit-c > build.log 2>&1 || { cat build.log; fail "${mode}: library C"; }
    cp .iron-build/libwares.a.c "${WORK}/lib-${mode}.c" || fail "${mode}: no library C"
    iron build ${flag} > build.log 2>&1 || { cat build.log; fail "${mode}: library build"; }
    [ -f target/wares.iron-stub ] || fail "${mode}: no stub written"
    cd "${WORK}"

    # The stub declares the private implementor, with the method that
    # implements the interface although it is not `pub` (#1613).
    grep -q '^object Hidden impl Shape {$' lib/target/wares.iron-stub ||
        fail "${mode}: the stub does not declare the private implementor Hidden"
    grep -q '^    readonly func area() -> Int {$' lib/target/wares.iron-stub ||
        fail "${mode}: the stub leaves out Hidden.area"
    grep -q '^object Unrelated' lib/target/wares.iron-stub &&
        fail "${mode}: the stub declares a private object that implements nothing it declares"

    n=0
    run_case() {   # $1: name; $2: expected output; the program is on stdin
        local name="$1" want="$2"
        cat > "${name}.iron"
        {
            printf '%s\n' "-- @file: \"wares.iron-stub\" @line: 1 @lines: $(wc -l < lib/target/wares.iron-stub | tr -d ' ')"
            cat lib/target/wares.iron-stub
            printf '%s\n' '-- @file: "app.iron" @line: 1'
            cat "${name}.iron"
        } > package.iron
        "${IRONC}" build ${flag} --packed-source package.iron -Llib/target -lwares -o "${name}-stub" > build.log 2>&1 ||
            { cat build.log; fail "${mode} ${name}: building with the stub"; }
        got="$("./${name}-stub" 2>&1)" || { echo "${got}"; fail "${mode} ${name}: running with the stub"; }
        [ "${got}" = "${want}" ] || fail "${mode} ${name}: the stub build prints \`${got}\`, expected \`${want}\`"
        "${IRONC}" build ${flag} --emit-c --packed-source package.iron -Llib/target -lwares \
            -o "${name}-stub" > build.log 2>&1 || { cat build.log; fail "${mode} ${name}: consumer C"; }
        for iface in Shape Coin Body Named Load; do
            theirs="$(layout_of "lib-${mode}.c" "${iface}")"
            ours="$(layout_of ".iron-build/${name}-stub.c" "${iface}")"
            [ -n "${theirs}" ] || fail "${mode}: no layout of ${iface} found in the library's C"
            grep -q "Iron_SplitList_Iron_${iface};" <<< "${theirs}" ||
                fail "${mode}: no split list of ${iface} in the library's C"
            [ "${ours}" = "${theirs}" ] || {
                diff <(echo "${theirs}") <(echo "${ours}")
                fail "${mode} ${name}: ${iface} is laid out differently in the library and in its consumer"
            }
            n=$((n + 1))
        done
    }

    # The program of the issue: the consumer constructs one implementor.
    run_case issue "25 66 5" <<'IRON'
func main() {
    var xs = make()
    xs.push(Sq(5))
    println("{xs[4].area()} {total(xs)} {xs.len()}")
}
IRON

    # A consumer that constructs nothing and reads no field.
    run_case bare "41 4 22 24 20" <<'IRON'
func main() {
    println("{total(make())} {make().len()} {ids(bodies())} {worth(purse())} {sum_loads(loads())}")
}
IRON

    # The consumer walks and edits a list the library made, the library
    # edits it in turn, and each reads what the other wrote.
    run_case edits "25 72 6
96 8 9 15 6
9 75 7 15
4 66" <<'IRON'
func main() {
    var xs = make()
    xs.push(Sq(5))
    xs.push(Tri(4, 3))
    println("{xs[4].area()} {total(xs)} {xs.len()}")
    grow(xs)
    var n = 0
    for s in xs { n = n + s.area() }
    println("{n} {xs.len()} {xs[0].area()} {last_area(xs)} {xs[3].area()}")
    xs.remove(1)
    xs[2] = Tri(2, 2)
    xs.insert(1, Rect(1, 1))
    xs.reverse()
    val p = xs.pop()
    println("{p.area()} {total(xs)} {xs.len()} {xs[0].area()}")
    val big = xs.filter(func(s: Shape) -> Bool { return s.area() > 9 })
    println("{big.len()} {total(big)}")
}
IRON

    # A list the consumer makes, with an implementor the library never
    # constructs, filled by the library with one the consumer cannot name.
    run_case own "6 31 15 9" <<'IRON'
func main() {
    var xs: [Shape] = [Tri(4, 3)]
    grow(xs)
    xs.push(Sq(1))
    println("{xs[1].area()} {total(xs)} {xs[2].area()} {xs[0].area()}")
}
IRON

    # A loop over a list the library made, while a function it calls gives
    # a later element an implementor the library never constructs. The
    # list has an array for it from its first element on, on both sides,
    # so the loop's own value of the list has it too (#2236: the next
    # round read a null array).
    run_case later "37 37 6" <<'IRON'
var held: [Shape] = make()
func swap() { held[1] = Tri(4, 3) }
func main() {
    var n = 0
    for s in held {
        swap()
        n = n + s.area()
    }
    println("{n} {total(held)} {held[1].area()}")
}
IRON

    # Single interface values, both ways.
    run_case values "8 4 8 6 19" <<'IRON'
func main() {
    val h = pick(1)
    val q = pick(0)
    val t: Shape = Tri(6, 2)
    val hv = heavy()
    println("{h.area()} {q.area()} {area_of(h)} {area_of(t)} {hv.sum()}")
}
IRON

    # Every literal of the interface is `unordered` in the library; the
    # consumer has an ordered one of its own.
    run_case unordered "64 64 4 7" <<'IRON'
func main() {
    var cs = purse()
    cs.push(Dime(4, 0))
    var w = 0
    for c in cs { w = w + c.worth() }
    val ys: [Coin] = [Penny(7)]
    println("{worth(cs)} {w} {cs.len()} {ys[0].worth()}")
}
IRON

    # Shared leading fields, a `layout: soa` hint in the library and loops
    # that read one field: the consumer reads the others.
    run_case fields "42 147 33 20 9 1" <<'IRON'
func main() {
    var bs = bodies()
    bs.push(Cube(20, 21, 22, 23, 24, 25, 26))
    var m = 0
    for b in bs { m = m + b.mass() }
    val c = Cube(1, 2, 3, 4, 5, 6, 7)
    val ws: [Body, layout: soa] = [Ball(1, 1, 1, 1, 1, 1)]
    println("{ids(bs)} {m} {bs[1].mass()} {bs[3].ident()} {c.x + c.e} {ids(ws)}")
}
IRON

    # Implementors that own memory: copied, removed and dropped on both sides.
    run_case owned "num2 b#3 c#4 |a#1 num2 b#3 c#4 |num2" <<'IRON'
func main() {
    var ns = names()
    ns.push(Tag("c", 4))
    val dup = ns.copy()
    ns.remove(0)
    println("{join(ns)}|{join(dup)}|{ns[0].label()}")
}
IRON

    # One implementor much larger than the other.
    run_case large "35 19 6 9" <<'IRON'
func main() {
    var ls = loads()
    ls.push(Huge(2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2))
    ls.push(Small(9))
    println("{sum_loads(ls)} {ls[1].sum()} {ls[2].sum()} {ls[3].sum()}")
}
IRON

    # A list held by a library object.
    run_case held "10 0 2 10" <<'IRON'
func main() {
    var sc = Scene()
    val s1: Shape = Sq(2)
    val s2: Shape = Rect(2, 3)
    sc.add(s1)
    sc.add(s2)
    val before = sc.area()
    val got = sc.take()
    println("{before} {sc.area()} {got.len()} {total(got)}")
}
IRON

    [ "${n}" -ge 55 ] || fail "${mode}: only ${n} layouts compared"
    echo "${mode}: ${n} layouts agree"
done

echo "stub_iface_list OK"
