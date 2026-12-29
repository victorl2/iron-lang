#!/usr/bin/env bash
# Private types a library stub names (#1430): the stub declares, without
# `pub`, every private object, enum and interface of the library that what
# it prints names, and a consumer of the stub cannot name them itself
# (E0320, as between two files of a package).
# Usage: stub_private_types.sh IRON_BIN
set -uo pipefail
export IRON_BORROW_CACHE_MIN_FUNCS=0
IRON="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
BIN="$(dirname "${IRON}")"
IRONC="${BIN}/ironc"
export PATH="${BIN}:${PATH}"
# `broken` reads a freed object, so its library builds without the checker.
# shellcheck source=tests/support/borrow_mode.sh
. "$(dirname "$0")/../support/borrow_mode.sh"
build_unchecked
WORK="$(mktemp -d -t iron-stub-private-XXXXXX)"
trap 'rm -rf "${WORK}"' EXIT
fail() { echo "FAIL: $*"; exit 1; }
mkdir -p "${WORK}/lib/src"
cd "${WORK}/lib"

cat > iron.toml <<'TOML'
[package]
name = "envl"
version = "0.1.0"
type = "lib"
TOML

# A public signature may not expose a private type, even when nothing
# instantiates the template or calls the function in this library (#1630).
reject() {
    cat > src/lib.iron <<'IRON'
object Leaf { val n: Int }
enum Shade { Dark, Light }
interface Sink { func push() }
object Slot[T] { val n: T }
IRON
    echo "$2" >> src/lib.iron
    if iron build > build.log 2>&1; then fail "exported $2"; fi
    grep -F "error[E0320]" build.log | grep -qF "private type '$1'" ||
        { cat build.log; fail "no private signature diagnostic for $2"; }
}
reject Leaf 'pub func make() -> Leaf { return Leaf(1) }'
reject Leaf 'pub func take(l: Leaf) -> Int { return l.n }'
reject Leaf 'pub func through[T](f: func([Leaf]) -> T) -> T { return f([]) }'
reject Shade 'pub object A { pub func paint(s: Shade) {} }'
reject Sink 'pub object A { pub init(s: ?*Sink) {} }'
reject Leaf 'pub object A[T] { val x: T pub func get() -> (T, Leaf) { return (self.x, Leaf(1)) } }'
reject Slot 'pub interface Store { func get() -> Slot[Int] }'
reject Sink 'pub func use[T: Sink](x: T) { x.push() }'
reject Leaf 'pub object A { pub val x: Leaf }'
reject Leaf 'pub enum Event { Got(Leaf), Idle }'
reject Leaf 'pub val item: Leaf = Leaf(1)'
reject Leaf 'pub var item: Leaf = Leaf(1)'
reject Leaf 'pub val item = Leaf(1)'
reject Leaf 'pub var items = [Leaf(1)]'
reject Leaf 'pub object PublicSlot[T] { pub val item: T }
pub val item = PublicSlot[Leaf](Leaf(1))'
reject Shade 'pub val (first, other) = (1, Shade.Dark)'
reject Leaf 'pub object A { pub init named(x: shared Leaf) {} }'
reject Leaf 'pub object A {}
pub patch object A { pub func use(l: Leaf) {} }'

cat > src/lib.iron <<'IRON'
object PrivateLeaf { val n: Int }
pub func shadow[PrivateLeaf](x: PrivateLeaf) -> PrivateLeaf { return x }

pub object Envelope {
    val link: ?*PrivateLeaf
    pub init() { self.link = null }
}

enum Mode { Fast, Slow }

interface Sink {
    func put(n: Int) -> Int
}

-- Named only by Inner, which only Holder names.
enum Depth { Shallow, Far }

object Inner {
    val m: Mode
    val d: Depth
}

object Wrapped { val k: Int }

object Cell[T] { val v: T }

object Tally { val t: Int }

object Quiet { val q: Int }

-- Two private objects that name each other.
object Ping { val other: ?*Pong }
object Pong { val other: ?*Ping }

-- Named by nothing the stub prints.
object Unseen { val u: Int }

pub object Holder {
    val inner: Inner
    val many: [Wrapped]
    val sink: ?*Sink
    val boxed: Cell[Int]
    val ping: ?*Ping
    pub init() {
        self.inner = Inner(Mode.Fast, Depth.Far)
        self.many = []
        self.sink = null
        self.boxed = Cell[Int](1)
        self.ping = null
    }
}

pub enum Event {
    Got(Envelope),
    Idle,
}

func make(n: Int) -> PrivateLeaf {
    return PrivateLeaf(n)
}

func take(l: PrivateLeaf) -> Int {
    return l.n
}

pub func round_trip(n: Int) -> Int { return take(make(n)) }

-- A private type named only in the body of a public generic function.
pub func tally[T](x: T) -> Int {
    val t = Tally(4)
    val s = "{Quiet(2).q}"
    return t.t + s.len()
}

pub object Buf {
    pub val id: Int
}

pub func broken() -> Int {
    val b = heap Buf(7)
    free b
    return b.id
}

-- The compiler runs its drop for a consumer that holds one.
object Res {
    val id: Int
    drop {
        println("{broken()}")
    }
}

pub object Resource {
    val inner: Res
    pub init() { self.inner = Res(1) }
}
IRON
STUB=target/envl.iron-stub

# ── Writing ──────────────────────────────────────────────────────────────
iron build > build.log 2>&1 || { cat build.log; fail "library build"; }
[ -f "${STUB}" ] || fail "no stub written"
has_line() { grep -qxF -- "$1" "${STUB}" || { cat "${STUB}"; fail "stub has no line \`$1\`"; }; }
for decl in 'object PrivateLeaf {' 'enum Mode {' 'interface Sink {' 'enum Depth {' 'object Inner {' \
            'object Wrapped {' 'object Cell[T] {' 'object Tally {' 'object Quiet {' 'object Ping {' 'object Pong {' \
            'object Res {'; do
    has_line "${decl}"
    [ "$(grep -cxF -- "${decl}" "${STUB}")" = "1" ] || { cat "${STUB}"; fail "\`${decl}\` declared more than once"; }
done
grep -q 'Unseen' "${STUB}" && { cat "${STUB}"; fail "a private type nothing names is in the stub"; }
grep -qE '^pub (object|enum|interface) (PrivateLeaf|Mode|Sink|Depth|Inner|Wrapped|Cell|Tally|Quiet|Ping|Pong|Res)\b' "${STUB}" &&
    { cat "${STUB}"; fail "a private type is declared pub"; }
# The stamp of the blocks of a private type stands above it, as above a
# public one: a consumer can hold a value of it.
grep -v '^ *//iron:caps ' "${STUB}" | grep -B1 -xF 'object Res {' | head -1 | grep -qxF '//iron:stamp drop verified' ||
    { cat "${STUB}"; fail "no drop stamp above the private Res"; }
cp "${STUB}" ../first.stub
rm -rf target
iron build > build.log 2>&1 || { cat build.log; fail "second library build"; }
cmp -s "${STUB}" ../first.stub || fail "the stub is not deterministic"
cd "${WORK}"

# ── Reading ──────────────────────────────────────────────────────────────
pack() {   # $1: stub file, $2: app file
    {
        printf '%s\n' "-- @file: \"envl.iron-stub\" @line: 1 @lines: $(wc -l < "$1" | tr -d ' ')"
        cat "$1"
        printf '%s\n' '-- @file: "app.iron" @line: 1'
        cat "$2"
    } > package.iron
}
# The library's source as a second file of the program instead of a stub.
vendor() {   # $1: app file
    {
        printf '%s\n' "-- @file: \"lib.iron\" @line: 1 @lines: $(wc -l < lib/src/lib.iron | tr -d ' ')"
        cat lib/src/lib.iron
        printf '%s\n' '-- @file: "app.iron" @line: 1'
        cat "$1"
    } > package.iron
}
check() { "${IRONC}" check --packed-source package.iron "$@" 2>&1; }
# `uniq -c` pads its count differently on macOS: print it one way.
codes() { grep -o '^error\[E[0-9]*\]' | sort | uniq -c | awk '{ printf "%7d %s\n", $1, $2 }'; }

# The issue's consumer, which never names the private type. It calls no
# method of the object: that crashes for an unrelated reason (#1616).
cat > issue.iron <<'IRON'
func main() {
    val x = Envelope()
    println("made")
}
IRON
# A private value stays inside the library. A public generic
# function whose body, instantiated here, builds a private type.
cat > roundtrip.iron <<'IRON'
func main() {
    println("{round_trip(3)} {tally(1)}")
}
IRON
# Every shape that names a private type, checked only: a library object
# held by value needs its init, which a consumer does not run (#1611).
cat > shapes.iron <<'IRON'
func show(e: Event) -> Int {
    match e {
        Event.Got(w) -> { return 1 }
        Event.Idle -> { return 0 }
    }
}
func main() {
    val h = Holder()
    println("{tally(1)} {show(Event.Idle)}")
}
IRON

for app in issue roundtrip; do
    pack lib/target/envl.iron-stub "${app}.iron"
    out="$(check)" || { echo "${out}"; fail "${app}: rejected"; }
    "${IRONC}" build --packed-source package.iron -Llib/target -lenvl -o "${app}" > build.log 2>&1 ||
        { cat build.log; fail "${app}: linking the consumer to its library"; }
    got="$(./"${app}")" || fail "${app}: running"
    case "${app}" in
        issue) [ "${got}" = "made" ] || fail "issue: expected made, got ${got}" ;;
        roundtrip) [ "${got}" = "3 5" ] || fail "roundtrip: expected 3 5, got ${got}" ;;
    esac
done
pack lib/target/envl.iron-stub shapes.iron
out="$(check)" || { echo "${out}"; fail "shapes: rejected"; }
for mode in on strict; do
    out="$(check --borrow-check=${mode})" || { echo "${out}"; fail "shapes: rejected under ${mode}"; }
done

# The private names stay private to the stub. Each case gives the same
# errors with the library's source vendored as another file.
cat > construct.iron <<'IRON'
func main() {
    val l = PrivateLeaf(3)
    println("1")
}
IRON
cat > iface.iron <<'IRON'
func use(s: *Sink) -> Int { return 0 }
func main() {
    println("1")
}
IRON
cat > variant.iron <<'IRON'
func main() {
    val m = Mode.Fast
    println("1")
}
IRON
cat > own.iron <<'IRON'
object PrivateLeaf { val s: String }
func main() {
    val x = Envelope()
    println("made")
}
IRON
# Known gap, pinned: a private object or enum named in a type annotation
# from another file is accepted, between files of a package as through a
# stub (#1595, the owner's question).
cat > annotated.iron <<'IRON'
func main() {
    val l: ?*PrivateLeaf = null
    println("1")
}
IRON
expect() {   # $1: app, $2: expected `codes` output (empty: accepted)
    for how in pack vendor; do
        if [ "${how}" = pack ]; then pack lib/target/envl.iron-stub "$1.iron"; else vendor "$1.iron"; fi
        out="$(check)"
        if [ "$2" = "      1 error[E0320]" ] && [ "${how}" = pack ]; then
            grep -qF "use the library's public" <<< "${out}" || { echo "${out}"; fail "wrong help for $1"; }
        fi
        got="$(codes <<< "${out}")"
        [ "${got}" = "$2" ] || { echo "${out}"; fail "$1 (${how}): want \`$2\`, got \`${got}\`"; }
    done
}
expect construct "      1 error[E0320]"
expect iface "      1 error[E0320]"
# A private enum of a library is not constructible by a consumer (#1593).
expect variant "      1 error[E0320]"
# On main this program was accepted with the library's field typed by the
# consumer's own object: a wrong layout.
expect own "      1 error[E0201]"
expect annotated ""
pack lib/target/envl.iron-stub own.iron
out="$(check)"; grep -qF '`envl.iron-stub` already declares' <<< "${out}" || { echo "${out}"; fail "own: E0201 does not name the stub"; }

# Strict mode: the stamp above the private type is read.
cat > strict_res.iron <<'IRON'
func main() {
    val r = Resource()
    println("1")
}
IRON
pack lib/target/envl.iron-stub strict_res.iron
out="$(check --borrow-check=strict)" && { echo "${out}"; fail "strict: a private type whose drop reaches unverified code is accepted"; }
grep -qF 'error[E0381]: the compiler runs `Resource.drop` of a library type for a value used here, and it can reach code that is not verified' <<< "${out}" ||
    { echo "${out}"; fail "strict: no E0381 for Res.drop"; }
out="$(check --borrow-check=on)" || { echo "${out}"; fail "on: rejected"; }

echo "stub_private_types OK"
