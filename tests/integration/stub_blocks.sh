#!/usr/bin/env bash
# The `init`, `drop` and `copy` of a library type in a consumer of its
# `.iron-stub` (#1611): the consumer calls the library's own, in the
# archive. Each program is built against the stub and run, and compared
# with the same program built with the library's source in it.
# Usage: stub_blocks.sh IRON_BIN
set -uo pipefail
IRON="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
BIN="$(dirname "${IRON}")"
IRONC="${BIN}/ironc"
export PATH="${BIN}:${PATH}"
WORK="$(mktemp -d -t iron-stub-blocks-XXXXXX)"
trap 'rm -rf "${WORK}"' EXIT
fail() { echo "FAIL: $*"; exit 1; }
mkdir -p "${WORK}/lib/src"
cd "${WORK}/lib"

cat > iron.toml <<'TOML'
[package]
name = "blocks"
version = "0.1.0"
type = "lib"
TOML

cat > src/lib.iron <<'IRON'
var live = 0

-- The object of the issue, with a named init and a copy block besides.
//iron:caps io
pub object Q {
    pub var hp: Int
    //iron:caps io
    pub init(hp: Int) {
        println("init Q {hp}")
        self.hp = hp + 100
    }
    pub init twice(hp: Int) {
        println("twice Q {hp}")
        self.hp = hp * 2
    }
    drop { println("drop Q {self.hp}") }
    copy { println("copy Q {self.hp}") }
}

pub object Leaf { pub val n: Int }

-- Its init builds what a consumer cannot zero: an object held by value,
-- a list and a string.
pub object D {
    val leaf: Leaf
    val xs: [Int]
    val name: String
    pub init() {
        self.leaf = Leaf(3)
        self.xs = [1, 2, 3]
        self.name = "d"
    }
    pub func total() -> Int {
        if self.name == "d" { return self.leaf.n + self.xs.len() + 1 }
        return 0
    }
}

-- No init: built field by field by the consumer, dropped and copied by
-- the library, whose blocks write a global of the library.
pub object R {
    pub val id: Int
    drop {
        live = live - 1
        println("drop R {self.id}")
    }
    copy {
        live = live + 1
        println("copy R {self.id}")
    }
}

-- No block of its own: what it holds has them.
pub object Holder {
    val r: R
    val q: Q
    pub init(n: Int) {
        self.r = R(n)
        self.q = Q(n)
    }
    pub readonly func id() -> Int { return self.r.id }
}

-- A private type with a drop block, held by a public one.
object Hidden {
    val k: Int
    drop { println("drop Hidden {self.k}") }
}

pub object Wrap {
    val h: Hidden
    pub init(n: Int) { self.h = Hidden(n) }
    pub readonly func k() -> Int { return self.h.k }
}

pub nocopy object Token {
    pub val id: Int
    pub init(id: Int) {
        println("init Token {id}")
        self.id = id
    }
    drop { println("drop Token {self.id}") }
}

-- An init the library keeps to itself.
pub object Priv {
    pub val a: Int
    init(a: Int) { self.a = a * 2 }
    init other(a: Int) { self.a = a * 3 }
    pub static func make(a: Int) -> Priv { return Priv(a) }
}

pub interface Shape { readonly func area() -> Int }

pub object Sq impl Shape {
    val s: Int
    pub init(s: Int) {
        println("init Sq {s}")
        self.s = s
    }
    pub readonly func area() -> Int { return self.s * self.s }
    drop { println("drop Sq {self.s}") }
    copy { println("copy Sq {self.s}") }
}

-- Blocks that use no capability: they only write a global of the library.
//iron:caps io time
pub object Quiet {
    pub val n: Int
    //iron:caps io time
    pub readonly func number() -> Int { return self.n }
    drop { live = live - 1 }
    copy { live = live + 1 }
}

//iron:caps io time
pub func one() -> Int { return 1 }

-- A template still needs its bound when the program instantiates it.
//iron:caps io time
pub func pick[T](v: T) -> T { return v }

-- A drop block that changes what a handle refers to.
pub object Cell {
    pub var xs: [String]
    pub init(s: String) { self.xs = [s, s] }
}

pub object Wiper {
    pub val n: Int
    val c: shared Cell
    pub init(n: Int, c: shared Cell) {
        self.n = n
        self.c = c
    }
    drop { self.c.xs = ["another string that is long enough for the heap"] }
}

-- Its drop block is given by a patch.
pub object Late {
    pub val n: Int
}

patch object Late {
    drop { println("drop Late {self.n}") }
}

-- A patch of the library's own type contributes members to its stub.
pub object B { pub val n: Int }
pub patch object B {
    pub init(n: Int) { self.n = n + 10 }
    pub init twice(n: Int) { self.n = n * 2 }
    pub func double() -> Int { return self.n * 2 }
    pub static func seven() -> Int { return 7 }
    readonly func secret() -> Int { return self.n + 1 }
    pub readonly func add[T](x: T) -> Int { return self.secret() }
}

pub object Parcel[T] { pub val v: T }
pub patch object Parcel {
    pub readonly func answer() -> Int { return 42 }
}

pub object Guarded { pub val n: Int }
patch object Guarded {
    init(n: Int) { self.n = n + 2 }
}

pub func make_q(n: Int) -> Q { return Q(n) }
pub func take_q(q: Q) -> Int { return q.hp }
pub func live_count() -> Int { return live }
IRON

# One consumer; the program is on stdin. Sets `want` and `got`.
pack() {   # $1: name
    {
        printf '%s\n' "-- @file: \"blocks.iron-stub\" @line: 1 @lines: $(wc -l < lib/target/blocks.iron-stub | tr -d ' ')"
        cat lib/target/blocks.iron-stub
        printf '%s\n' '-- @file: "app.iron" @line: 1'
        cat "$1.iron"
    } > package.iron
}

for mode in dev release; do
    flag=""; [ "${mode}" = release ] && flag="--release"
    cd "${WORK}/lib"
    rm -rf target .iron-build
    iron build ${flag} > build.log 2>&1 || { cat build.log; fail "${mode}: library build"; }
    STUB="${WORK}/lib/target/blocks.iron-stub"
    [ -f "${STUB}" ] || fail "${mode}: no stub written"
    cd "${WORK}"

    # Only the template keeps its written bound. The archive states the
    # inferred capabilities once for a function, init, method or block (#1636).
    [ "$(grep -c '^ *//iron:caps io time$' "${STUB}")" = 1 ] &&
        grep -B1 '^pub func pick\[' "${STUB}" | grep -q '^//iron:caps io time$' ||
        { cat "${STUB}"; fail "${mode}: wrong capability bounds"; }
    # What the stub declares. A named init is written as the source writes
    # it; a private init has no `pub`; the blocks are declared, once each.
    grep -q '^    pub init twice(hp: Int) {$' "${STUB}" || fail "${mode}: the stub lacks \`pub init twice(hp: Int)\`"
    grep -q '^    init(a: Int) {$' "${STUB}" || fail "${mode}: the stub lacks the private init of Priv"
    grep -q '^    init other(a: Int) {$' "${STUB}" || fail "${mode}: the stub lacks the private named init of Priv"
    [ "$(grep -c '^    drop {$' "${STUB}")" = 8 ] || fail "${mode}: the stub declares $(grep -c '^    drop {$' "${STUB}") drop blocks, not 8"
    [ "$(grep -c '^    copy {$' "${STUB}")" = 4 ] || fail "${mode}: the stub declares $(grep -c '^    copy {$' "${STUB}") copy blocks, not 4"
    awk '/^object Hidden/{f=1} f&&/^    drop \{$/{ok=1} /^}/{f=0} END{exit !ok}' "${STUB}" ||
        fail "${mode}: the private type Hidden has no drop block in the stub"

    run_case() {   # $1: name; the program is on stdin
        local name="$1"
        cat > "${name}.iron"
        pack "${name}"
        cat lib/src/lib.iron "${name}.iron" > vendored.iron
        "${IRONC}" build ${flag} vendored.iron -o "${name}-src" > build.log 2>&1 ||
            { cat build.log; fail "${mode} ${name}: building with the source"; }
        want="$("./${name}-src")" || fail "${mode} ${name}: running with the source"
        "${IRONC}" build ${flag} --packed-source package.iron -Llib/target -lblocks -o "${name}-stub" > build.log 2>&1 ||
            { cat build.log; fail "${mode} ${name}: building with the stub"; }
        got="$("./${name}-stub" 2>&1)" || { echo "${got}"; fail "${mode} ${name}: running with the stub"; }
        [ "${got}" = "${want}" ] || {
            diff <(echo "${want}") <(echo "${got}")
            fail "${mode} ${name}: the stub build (>) and the source build (<) print different things"
        }
    }

    run_case patch <<'IRON'
func main() {
    var b = B.twice(2)
    val a = B(3)
    val p = Parcel[Int](1)
    println("{b.n} {b.double()} {a.n} {B.seven()} {b.add(1)} {p.answer()}")
}
IRON
    [ "${got}" = "4 8 13 7 5 42" ] || fail "${mode}: patch gave ${got}"

    # The program of the issue.
    run_case issue <<'IRON'
func main() {
    val q = Q(1)
    println("{q.hp}")
}
IRON
    [ "${want}" = "$(printf 'init Q 1\n101\ndrop Q 101')" ] || fail "${mode} issue: the source build prints ${want}"
    # The consumer calls the archive's functions and defines none of them.
    (cd "${WORK}" && "${IRONC}" build ${flag} --emit-c --packed-source package.iron -Llib/target -lblocks \
        -o issue-stub > build.log 2>&1) || { cat build.log; fail "${mode} issue: consumer C"; }
    C=".iron-build/issue-stub.c"
    grep -q '^Iron_Q Iron_q_init(Iron_Q \*_v1, int64_t _v2);$' "${C}" || fail "${mode} issue: no prototype of Iron_q_init"
    grep -q '^void Iron_q_drop(Iron_Q \*_v1);$' "${C}" || fail "${mode} issue: no prototype of Iron_q_drop"
    grep -q 'Iron_q_init(&' "${C}" || fail "${mode} issue: Iron_q_init is not called"
    grep -Eq '^[A-Za-z].* Iron_q_(init|drop|copy)\(.*\) \{$' "${C}" && fail "${mode} issue: the consumer defines a block of Q"

    # The second program of the issue: a segmentation fault before.
    run_case built <<'IRON'
func main() {
    var b = D()
    println("{b.total()}")
}
IRON
    [ "${want}" = "7" ] || fail "${mode} built: the source build prints ${want}"

    # Every place a value is made, copied and dropped.
    run_case places <<'IRON'
object Mine {
    val q: Q
    val r: R
    val n: Int
}
enum E { A(Q), B }

var kept: Q = Q(30)

func build(n: Int) -> Q { return Q(n) }

func main() {
    val t = Q.twice(4)
    val e = Q.init(5)
    println("{t.hp} {e.hp}")
    val r = R(1)
    val r2 = r
    var rs: [R] = []
    rs.push(R(2))
    rs.push(r)
    rs.clear()
    println("cleared {live_count()}")
    val h = Holder(5)
    println("{h.id()}")
    val w = Wrap(6)
    println("{w.k()}")
    val o: Q? = Q(9)
    val hp = heap Q(10)
    free hp
    val sh = shared Q(11)
    val m = Mine(Q(12), R(13), 1)
    val m2 = m
    val tup = (Q(14), 2)
    val en = E.A(Q(15))
    val mq = make_q(16)
    println("{take_q(mq)} {take_q(Q(17))}")
    var v = Q(18)
    v = Q(19)
    val c = v.copy()
    val tk = Token(20)
    val b = build(21)
    var qs: [Q] = [Q(22), Q(23)]
    val first = qs[0]
    if true {
        val inner = Q(24)
        println("inner {inner.hp}")
    }
    val late = Late(32)
    kept = Q(31)
    println("end {live_count()} {m2.n} {c.hp} {b.hp} {first.hp} {tk.id} {kept.hp} {late.n}")
}
IRON
    [ "$(grep -c '^drop ' <<< "${want}")" -ge 25 ] || fail "${mode} places: only $(grep -c '^drop ' <<< "${want}") drops ran"

    # A library type in an interface value of the consumer.
    run_case iface <<'IRON'
func main() {
    var s: Shape = Sq(3)
    println("{s.area()}")
    var ss: [Shape] = []
    ss.push(Sq(4))
    val s2 = s.copy()
    println("end {s2.area()}")
}
IRON

    # A task of the consumer that makes and drops library values.
    run_case task <<'IRON'
func main() {
    val t = spawn("t") {
        val q = Q(1)
        return q.hp
    }
    println("{await t}")
}
IRON

    # A private init is the library's own, as from another file of a
    # package (E0320); the library's function that calls it is not.
    check_case() {   # $1: name, $2: expected code or "ok"; the program is on stdin
        cat > "$1.iron"
        pack "$1"
        "${IRONC}" check --packed-source package.iron > check.log 2>&1
        local rc=$?
        if [ "$2" = ok ]; then
            [ "${rc}" = 0 ] || { cat check.log; fail "${mode} $1: rejected"; }
        else
            [ "${rc}" != 0 ] || fail "${mode} $1: accepted"
            grep -q "^error\[$2\]" check.log || { cat check.log; fail "${mode} $1: not $2"; }
            [ "$(grep -c '^error' check.log)" = 1 ] || { cat check.log; fail "${mode} $1: more than one error"; }
        fi
    }
    check_case private_patch_init E0320 <<'IRON'
func main() { val g = Guarded(1) }
IRON
    check_case private_patch_method E0320 <<'IRON'
func main() { val b = B(1) println("{b.secret()}") }
IRON
    check_case private_init E0320 <<'IRON'
func main() {
    val p = Priv(3)
    println("{p.a}")
}
IRON
    grep -q "init of 'Priv' is private to blocks.iron-stub" check.log || { cat check.log; fail "${mode} private_init: wording"; }
    check_case private_named E0320 <<'IRON'
func main() {
    val p = Priv.other(3)
    println("{p.a}")
}
IRON
    check_case private_spelled E0320 <<'IRON'
func main() {
    val p = Priv.init(3)
    println("{p.a}")
}
IRON
    run_case private_made <<'IRON'
func main() {
    val p = Priv.make(3)
    println("{p.a}")
}
IRON
    [ "${want}" = "6" ] || fail "${mode} private_made: the source build prints ${want}"

    # A `nocopy` library type with a drop block is still not copied.
    check_case nocopy E0286 <<'IRON'
func main() {
    val t = Token(1)
    val u = t
    println("{u.id}")
}
IRON

    # What the checks of the consumer know of a library block. The borrow
    # check has no body to read and no summary: the block may change
    # anything. Here the drop of the later operand replaces the list the
    # first one was read from (E0377 with the library's source too).
    check_case borrow_drop E0377 <<'IRON'
func name(i: Int) -> String { return "name number {i} long enough for the heap" }
func width(k: String, n: Int) -> Int { return k.upper().len() + n }

//iron:borrow
func main() {
    val c = shared Cell(name(1))
    println("{width(c.xs[0], Wiper(1, c).n)}")
}
IRON
    cat lib/src/lib.iron borrow_drop.iron > vendored.iron
    "${IRONC}" check vendored.iron > check.log 2>&1 && fail "${mode} borrow_drop: accepted with the source"
    grep -q '^error\[E0377\]' check.log || { cat check.log; fail "${mode} borrow_drop: not E0377 with the source"; }

    # The capabilities of the blocks are the ones the stub states above
    # the object: none for Quiet, `io` for Q.
    check_case caps_none ok <<'IRON'
//iron:caps none
func quiet(n: Int) -> Int {
    val q = Quiet(n)
    val r = q
    return pick(r.number()) + one()
}
func main() {
    println("{quiet(1)}")
}
IRON
    check_case caps_io E0384 <<'IRON'
//iron:caps none
func loud(n: Int) -> Int {
    val r = R(n)
    return r.id
}
func main() {
    println("{loud(1)}")
}
IRON

    # The blocks are not functions of the consumer's borrow report: the
    # stamps above the object speak for them. (The view of the entry point
    # names those it reaches, #3338.)
    pack issue
    "${IRONC}" check --borrow-check=on --report-borrow=json --packed-source package.iron > report.log 2>&1 ||
        { cat report.log; fail "${mode}: borrow report"; }
    grep -q '"name": "Q.init"' report.log || { cat report.log; fail "${mode}: Q.init is not in the borrow report"; }
    grep -E '^    \{"group".*"file": "blocks.iron-stub"' report.log | grep -Eq '"name": "[A-Za-z]+\.(drop|copy)"' && { cat report.log; fail "${mode}: a library block is in the borrow report"; }
    grep -q '"foreign": 0' report.log || { cat report.log; fail "${mode}: a foreign function in the library group"; }

    echo "${mode}: OK"
done

echo "stub_blocks OK"
