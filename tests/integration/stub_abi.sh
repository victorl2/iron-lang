#!/usr/bin/env bash
# Calls into a library through its stub (#1616): a consumer of a
# `.iron-stub` declares and calls each function of the library with the
# signature the library's build gave it. The consumer's C prototypes are
# compared with the library's, and each program is run and compared with
# the same program built with the library's source in it.
# Usage: stub_abi.sh IRON_BIN
set -uo pipefail
IRON="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
BIN="$(dirname "${IRON}")"
IRONC="${BIN}/ironc"
export PATH="${BIN}:${PATH}"
WORK="$(mktemp -d -t iron-stub-abi-XXXXXX)"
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

# The inits only assign their parameters and the drop prints nothing: what
# a consumer does with a library's init and drop is stub_blocks.sh (#1611).
cat > src/lib.iron <<'IRON'
var dropped = 0

pub object P {
    pub var hp: Int
    pub var name: String
    pub init(hp: Int, name: String) {
        self.hp = hp
        self.name = name
    }
}

-- The object of the issue: a private field and a method that is not
-- `readonly`, which takes its receiver by pointer.
pub object Envelope {
    val link: Int
    pub init() { self.link = 0 }
    pub func linked() -> Bool { return self.link != 0 }
}

pub object Bag {
    var total: Int
    var seen: Int
    pub init(total: Int, seen: Int) {
        self.total = total
        self.seen = seen
    }
    pub func add(n: Int) { self.total = self.total + n }
    pub readonly func count() -> Int { return self.total }
    pub func take(p: P) -> Int {
        self.seen = self.seen + 1
        return p.hp + self.seen
    }
    pub func fill(var xs: [Int]) { xs.push(self.seen) }
    pub func owner() -> P { return P(self.seen, "bag") }
    pub static func limit() -> Int { return 64 }
}

-- A type with a drop block is lent to the function that takes it.
pub object Res {
    pub val id: Int
    drop { dropped = dropped + 1 }
    pub readonly func ident() -> Int { return self.id }
    pub func twice() -> Int { return self.id * 2 }
}

-- Names the compiler gives a meaning in the standard library: a type
-- whose methods are native there, and prefixes of native functions.
pub object Text {
    val n: Int
    pub init(n: Int) { self.n = n }
    pub func size() -> Int { return self.n }
    pub readonly func peek() -> Int { return self.n + 1 }
    pub static func zero() -> Int { return 0 }
}

pub func int_twice(n: Int) -> Int { return n * 2 }
pub func math_one() -> Int { return 1 }

pub object Grid {
    var cells: [Int; 4]
    pub init(cells: [Int; 4]) { self.cells = cells }
    pub readonly func row() -> [Int; 4] { return self.cells }
    pub func bump() { self.cells[0] = self.cells[0] + 10 }
}

pub interface Counter {
    func next() -> Int
    readonly func peek() -> Int
}

pub object Up impl Counter {
    var n: Int
    pub init(n: Int) { self.n = n }
    pub func next() -> Int {
        self.n = self.n + 1
        return self.n
    }
    pub readonly func peek() -> Int { return self.n }
}

pub func by_value(p: P) -> Int { return p.hp }
pub func by_var(var p: P) { p.hp = p.hp + 1 }
pub func by_str(s: String) -> Int {
    if s == "a" { return 1 }
    return 0
}
pub func make(n: Int) -> P { return P(n, "made") }
pub func maybe(p: P?) -> Int {
    if p != null { return 1 }
    return 0
}
pub func apply(f: func(Int) -> Int) -> Int { return f(2) }
pub func id_of(r: Res) -> Int { return r.id }
pub func res_opt(r: Res?) -> Int {
    if r != null { return 1 }
    return 0
}
pub func sum4(xs: [Int; 4]) -> Int { return xs[0] + xs[1] + xs[2] + xs[3] }

-- Only indexes its list: inside one program such a parameter is passed
-- as a pointer and a length.
pub func sum(xs: [Int]) -> Int {
    var s = 0
    for i in range(xs.len()) { s = s + xs[i] }
    return s
}
pub func first(var xs: [Int]) -> Int {
    xs[0] = xs[0] + 1
    return xs[0]
}
pub func nop() {}
IRON

for mode in dev release; do
    flag=""; [ "${mode}" = release ] && flag="--release"
    cd "${WORK}/lib"
    rm -rf target .iron-build
    iron build ${flag} --emit-c > build.log 2>&1 || { cat build.log; fail "${mode}: library C"; }
    cp .iron-build/libwares.a.c "${WORK}/lib-${mode}.c" || fail "${mode}: no library C"
    iron build ${flag} > build.log 2>&1 || { cat build.log; fail "${mode}: library build"; }
    [ -f target/wares.iron-stub ] || fail "${mode}: no stub written"
    cd "${WORK}"

    n=0
    run_case() {   # $1: name; the program is on stdin
        local name="$1"
        cat > "${name}.iron"
        {
            printf '%s\n' "-- @file: \"wares.iron-stub\" @line: 1 @lines: $(wc -l < lib/target/wares.iron-stub | tr -d ' ')"
            cat lib/target/wares.iron-stub
            printf '%s\n' '-- @file: "app.iron" @line: 1'
            cat "${name}.iron"
        } > package.iron
        cat lib/src/lib.iron "${name}.iron" > vendored.iron
        "${IRONC}" build ${flag} vendored.iron -o "${name}-src" > build.log 2>&1 ||
            { cat build.log; fail "${mode} ${name}: building with the source"; }
        want="$("./${name}-src")" || fail "${mode} ${name}: running with the source"
        "${IRONC}" build ${flag} --packed-source package.iron -Llib/target -lwares -o "${name}-stub" > build.log 2>&1 ||
            { cat build.log; fail "${mode} ${name}: building with the stub"; }
        got="$("./${name}-stub" 2>&1)" || { echo "${got}"; fail "${mode} ${name}: running with the stub"; }
        [ "${got}" = "${want}" ] || fail "${mode} ${name}: the stub build prints \`${got}\`, the source build \`${want}\`"
        # Each library function the consumer declares has the library's own prototype.
        (cd "${WORK}" && "${IRONC}" build ${flag} --emit-c --packed-source package.iron -Llib/target -lwares \
            -o "${name}-stub" > build.log 2>&1) || { cat build.log; fail "${mode} ${name}: consumer C"; }
        while IFS= read -r proto; do
            fn="$(sed -n 's/^[^(]* \**\(Iron_[A-Za-z0-9_]*\)(.*$/\1/p' <<< "${proto}")"
            [ -n "${fn}" ] || continue
            theirs="$(grep -E "^[A-Za-z].*[ *]${fn}\(.*\);$" ".iron-build/${name}-stub.c" | grep -v '^static ' | head -1)"
            [ -n "${theirs}" ] || continue
            [ "${theirs}" = "${proto}" ] ||
                fail "${mode} ${name}: the library declares \`${proto}\`, its consumer \`${theirs}\`"
            n=$((n + 1))
        done < <(grep -E '^[A-Za-z].*[ *]Iron_[A-Za-z0-9_]*\(.*\);$' "lib-${mode}.c" | grep -Ev '^(static|typedef) ')
    }

    # The program of the issue.
    run_case issue <<'IRON'
func main() {
    var x = Envelope()
    println("{x.linked()}")
}
IRON
    [ "${want}" = "false" ] || fail "${mode} issue: expected false, got ${want}"

    run_case methods <<'IRON'
func main() {
    var b = Bag(100, 5)
    val p = P(3, "n")
    var xs: [Int] = [1]
    b.add(7)
    b.add(8)
    b.fill(xs)
    val t1 = b.take(p)
    val t2 = b.take(p)
    val o = b.owner()
    println("{b.count()} {t1} {t2} {xs.len()} {xs[1]} {o.hp} {o.name} {Bag.limit()}")
}
IRON

    run_case functions <<'IRON'
func main() {
    val p = P(3, "n")
    var q = P(4, "m")
    by_var(q)
    by_var(q)
    val o: P? = p
    var xs: [Int] = [1, 2, 3]
    val f = first(xs)
    println("{by_value(p)} {q.hp} {by_str("a")} {make(7).hp} {maybe(o)} {apply(func(n: Int) -> Int { return n * 21 })}")
    println("{sum(xs)} {sum([4, 5, 6])} {f} {xs[0]}")
    nop()
}
IRON

    run_case lent <<'IRON'
func main() {
    val r = Res(4)
    var s = Res(5)
    val o: Res? = Res(8)
    println("{r.ident()} {s.twice()} {id_of(r)} {id_of(s)} {res_opt(o)}")
}
IRON

    run_case names <<'IRON'
func main() {
    var t = Text(6)
    println("{t.size()} {t.peek()} {Text.zero()} {int_twice(4)} {math_one()}")
}
IRON

    run_case arrays <<'IRON'
func main() {
    var g = Grid([1, 2, 3, 4])
    g.bump()
    val row = g.row()
    println("{row[0]} {row[3]} {sum4(row)}")
}
IRON

    # The consumer's own dispatch of an interface to the library's methods.
    run_case dispatch <<'IRON'
func main() {
    var u = Up(10)
    val a = u.next()
    var c: Counter = u
    val b = c.next()
    val d = c.next()
    println("{a} {b} {d} {c.peek()} {u.peek()}")
}
IRON

    [ "${n}" -ge 25 ] || fail "${mode}: only ${n} prototypes compared"
    echo "${mode}: ${n} prototypes agree"
done

echo "stub_abi OK"
