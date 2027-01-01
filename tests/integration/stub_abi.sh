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

-- A field reader, a method missing from the stub and a method only
-- the consumer declares can each have a free function's name (#1624).
pub func res_id(r: Res) -> Int { return r.id + 10 }
pub func ures_id(r: Res) -> Int { return res_id(r) + 20 }
pub func local_read() -> Int { return 40 }
object HiddenName {
    val n: Int
    readonly func read() -> Int { return self.n }
}
pub func hiddenname_read() -> Int { return HiddenName(50).read() + 1 }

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

-- Large enough that an interface value keeps it in a cell of its own.
pub object Wide impl Counter {
    var w0: Int
    var w1: Int
    var w2: Int
    var w3: Int
    var w4: Int
    var w5: Int
    var w6: Int
    var w7: Int
    var w8: Int
    var w9: Int
    var w10: Int
    var w11: Int
    var w12: Int
    var w13: Int
    var w14: Int
    var w15: Int
    pub init(n: Int) {
        self.w0 = n
        self.w1 = n
        self.w2 = n
        self.w3 = n
        self.w4 = n
        self.w5 = n
        self.w6 = n
        self.w7 = n
        self.w8 = n
        self.w9 = n
        self.w10 = n
        self.w11 = n
        self.w12 = n
        self.w13 = n
        self.w14 = n
        self.w15 = n
    }
    pub func next() -> Int {
        self.w15 = self.w15 + 1
        return self.w15
    }
    pub readonly func peek() -> Int { return self.w15 }
}

pub interface Labelled { readonly func label() -> String }
pub object Tag impl Counter, Labelled {
    var name: String
    pub init(name: String) { self.name = name }
    pub func next() -> Int { return 1 }
    pub readonly func peek() -> Int { return 9 }
    pub readonly func label() -> String { return "<{self.name}>" }
}

-- The program makes the instances: each has the methods, and none is an
-- implementor the library was built with.
pub object Wrap[T] impl Counter {
    pub val t: T
    pub val a: Int
    pub val b: Int
    pub func next() -> Int { return self.a }
    pub readonly func peek() -> Int { return self.a + self.b }
}
pub func peek_any[C: Counter](c: C) -> Int { return c.peek() }

-- An object given where the library takes an interface (#1656).
pub func show(c: Counter) -> Int { return c.peek() + 1 }
pub func show_mid(a: Int, c: Counter, b: Counter) -> Int { return a + c.peek() * 10 + b.peek() }
pub func show_opt(c: Counter?) -> Int {
    if c != null { return c.peek() }
    return -1
}
pub func show_all(cs: [Counter]) -> Int {
    var s = 0
    for c in cs { s = s + c.peek() }
    return s
}
pub func label_of(l: Labelled) -> String { return l.label() }
pub func say(c: Counter) { println("say {c.peek()}") }
pub object Meter {
    var total: Int
    pub init(c: Counter) { self.total = c.peek() }
    pub func add(c: Counter) { self.total = self.total + c.peek() }
    pub readonly func with(c: Counter) -> Int { return self.total + c.peek() }
    pub static func of(c: Counter) -> Int { return c.peek() }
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

-- Instances made in a body and in a signature (#1694, #3073).
pub object Packet[T] {
    pub val inner: T
    pub val k: Int
}
pub func made() -> Int {
    val w = Packet[Int](5, 7)
    return w.k
}
pub object Crate[T] {
    pub var xs: [T]
    pub init(x: T) { self.xs = [x] }
    pub readonly func get() -> T { return self.xs[0] }
    pub func empty() {}
}
pub func head(c: Crate[String]) -> String { return c.xs[0] }
pub func same[T](x: T) -> T { return x }
pub func local() -> Int { return same(3) }
pub func ignored[T](x: T) {}

-- The archive must still have the same interface tags as the consumer.
pub object Fixed[T] impl Counter {
    pub val x: T
    pub func next() -> Int { return 11 }
    pub readonly func peek() -> Int { return 9 }
}
pub func as_counter() -> Counter { return Fixed[Int](4) }
pub val existing = Packet[String]("kept", 13)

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
            # (How the library's own body is compiled, which a stub does not
            # say and a call does not depend on: iron_runtime.h.)
            proto="${proto#IRON_NO_TRE }"; proto="${proto#IRON_NO_TRE_WASM }"
            theirs="${theirs#IRON_NO_TRE }"; theirs="${theirs#IRON_NO_TRE_WASM }"
            [ "${theirs}" = "${proto}" ] ||
                fail "${mode} ${name}: the library declares \`${proto}\`, its consumer \`${theirs}\`"
            n=$((n + 1))
        done < <(grep -E '^[A-Za-z].*[ *]Iron_[A-Za-z0-9_]*\(.*\);$' "lib-${mode}.c" | grep -Ev '^(static|typedef) ')
    }

    if grep -E '^pub (object (Packet__Int|Crate__String)|func same__Int)' lib/target/wares.iron-stub; then
        fail "${mode}: the stub repeats a template instance"
    fi
    grep -q '^pub object Fixed__Int impl Counter' lib/target/wares.iron-stub ||
        fail "${mode}: missing archive implementor"
    run_case unused <<'IRON'
func main() { println("hi") }
IRON
    run_case instances <<'IRON'
func main() {
    val w = Packet[Int](1, 2)
    var c = Crate[String]("yes")
    c.empty()
    ignored(42)
    val other = Packet[String]("new", 12)
    val copy_of_existing: Packet[String] = existing
    val f = Fixed[Int](5)
    val v = as_counter()
    println("{w.k} {made()} {head(c)} {c.get()} {same(4)} {local()} {copy_of_existing.inner} {other.k} {f.peek()} {v.peek()}")
}
IRON
    [ "${got}" = '2 7 yes yes 4 3 kept 12 9 9' ] || fail "${mode} instances: ${got}"

    # The program of the issue.
    run_case issue <<'IRON'
func main() {
    var x = Envelope()
    println("{x.linked()}")
}
IRON
    [ "${want}" = "false" ] || fail "${mode} issue: expected false, got ${want}"

    # The first case above does not call the colliding functions. Now
    # call them directly, through a function value and inside the library.
    run_case collisions <<'IRON'
object Local {
    val n: Int
    readonly func read() -> Int { return self.n }
}
func main() {
    val r = Res(2)
    val read: func(Res) -> Int = res_id
    println("{r.id()} {res_id(r)} {read(r)} {ures_id(r)}")
    println("{local_read()} {Local(7).read()} {hiddenname_read()}")
}
IRON
    [ "${want}" = "2 12 12 32
40 7 51" ] || fail "${mode} collisions: got ${want}"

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

    # An object of the library given to a parameter that is an interface.
    run_case interface <<'IRON'
func pass(u: Up, var w: Wide) -> Int { return show(u) + show(w) }
func main() {
    val u = Up(4)
    var w = Wide(7)
    val h = heap Up(6)
    val o: Up? = Up(8)
    println("{show(Up(4))} {show(u)} {show(w)} {show(h)} {pass(u, w)} {u.peek()} {w.peek()}")
    println("{show_mid(1, u, Wide(2))} {show_opt(u)} {show_opt(w)} {show_all([Up(1), Wide(2)])}")
    if o != null { println("{show(o)}") }
    println("{show(Tag("t"))} {label_of(Tag("t"))}")
    say(u)
    say(Wide(3))
    var m = Meter(u)
    m.add(w)
    m.add(Tag("m"))
    println("{m.with(Up(100))} {Meter.of(w)}")
}
IRON
    [ "${want}" = "5 5 8 7 13 4 7
43 4 7 3
9
10 <t>
say 4
say 3
120 7" ] || fail "${mode} interface: got ${want}"

    # An instance the consumer makes of a generic object of the library does
    # not change how a value of the library's interface is stored (#1625).
    run_case instance <<'IRON'
func main() {
    val w = Wrap[String]("text", 20, 3)
    val u: Counter = Up(6)
    println("{w.peek()} {peek_any(w)} {peek_any(Wrap[Int](1, 2, 3))} {w.t}")
    println("{show(Up(4))} {show(u)} {u.peek()} {show_all([Up(1), Wide(2)])}")
}
IRON
    [ "${want}" = "23 23 5 text
5 7 6 3" ] || fail "${mode} instance: got ${want}"

    [ "${n}" -ge 25 ] || fail "${mode}: only ${n} prototypes compared"
    echo "${mode}: ${n} prototypes agree"
done

# A type of the consumer cannot implement an interface of the library (#1625,
# the first program of #1656): the archive was built without the type. An
# error in every mode, on an object, on a patch of the consumer's own type and
# on one of a type of the library; with the source it is a program like any
# other.
refused() {   # $1: name, $2: how the error starts, $3: its help; the program is on stdin
    cat > "$1.iron"
    {
        printf '%s\n' "-- @file: \"wares.iron-stub\" @line: 1 @lines: $(wc -l < lib/target/wares.iron-stub | tr -d ' ')"
        cat lib/target/wares.iron-stub
        printf '%s\n' '-- @file: "app.iron" @line: 1'
        cat "$1.iron"
    } > package.iron
    cat lib/src/lib.iron "$1.iron" > vendored.iron
    "${IRONC}" check vendored.iron > check.log 2>&1 || { cat check.log; fail "$1: rejected with the source"; }
    for borrow in --borrow-check=off --borrow-check=on --borrow-check=strict; do
        "${IRONC}" check ${borrow} --packed-source package.iron > check.log 2>&1 && fail "$1 ${borrow}: accepted"
        grep -qF "error$2" check.log || { cat check.log; fail "$1 ${borrow}: another error"; }
        grep -qF "$3" check.log || { cat check.log; fail "$1 ${borrow}: another help"; }
        [ "$(grep -c '^error' check.log)" = 1 ] || { cat check.log; fail "$1 ${borrow}: more than one error"; }
    done
}
NOT_MINE="[E0339]: 'Mine' cannot implement 'Labelled', an interface of a library"
refused mine "${NOT_MINE}" 'implement it in the library' <<'IRON'
object Mine impl Labelled {
    val n: Int
    readonly func label() -> String { return "mine {self.n}" }
}
func main() { println(label_of(Mine(1))) }
IRON
refused mine_patch "${NOT_MINE}" 'implement it in the library' <<'IRON'
object Mine { val n: Int }
patch object Mine impl Labelled {
    readonly func label() -> String { return "mine {self.n}" }
}
func main() { println(label_of(Mine(1))) }
IRON
refused their_patch "${NOT_MINE/Mine/Text}" 'implement it in the library' <<'IRON'
patch object Text impl Labelled {
    readonly func label() -> String { return "text" }
}
func main() { println(label_of(Text(1))) }
IRON
# Nor is an instance the consumer makes a value of the library's interface.
MADE_HERE="'Wrap[String]' is made by this program: the library that declares 'Counter' was built without it"
refused instance_given "[E0217]: argument 1 type mismatch: expected 'Counter', got 'Wrap[String]'" "${MADE_HERE}" <<'IRON'
func main() { println("{show(Wrap[String]("a", 1, 2))}") }
IRON
refused instance_bound "[E0202]: type mismatch: expected 'Counter', got 'Wrap[String]'" "${MADE_HERE}" <<'IRON'
func main() {
    val c: Counter = Wrap[String]("a", 1, 2)
    println("{c.peek()}")
}
IRON

# A library is compiled with the prelude, as every consumer is (#2540): a
# type of its name is refused here, even an unused template (#1718).
cd "${WORK}/lib"
for decl in \
    'pub object Box[T] { val v: T
        pub init(v: T) { self.v = v }
    }' \
    'pub object FileHandle { val n: Int }' \
    'object LineReader { val n: Int }
     pub object Envelope { val reader: LineReader }' \
    'pub enum Map { First }' \
    'pub interface Set { func count() -> Int }' \
    'pub object Hashable { val n: Int }' \
    'pub object Result[T] { val v: T }'
do
    printf '%s\n' "${decl}" 'pub func one() -> Int { return 1 }' > src/lib.iron
    if iron build > build.log 2>&1; then fail "library accepted ${decl}"; fi
    grep -q 'error\[E0201\]' build.log && grep -qE 'by the standard library|standard library already declares|duplicate interface' build.log ||
        { cat build.log; fail "wrong error for ${decl}"; }
done
# IO is only declared with an import. The bare program gets no such name.
printf '%s\n' 'pub object IO { val n: Int }' > src/lib.iron
iron build > build.log 2>&1 || { cat build.log; fail "unimported IO"; }

echo "stub_abi OK"
