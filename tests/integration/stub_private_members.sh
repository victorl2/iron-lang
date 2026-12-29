#!/usr/bin/env bash
# Private fields of a library's objects through its stub (#1615): the stub
# keeps `pub` on the fields that have it, and a field without it is private
# to the library, read, written or set by the field-wise constructor
# (E0320, as between two files of a package). The accessors of the `pub`
# fields of an object that is not generic are declared in the stub and
# defined in the library's archive; the code the stub carries (a generic
# function, the methods of a generic object) still reaches the private
# fields of its own library. Each case gives the same errors with the
# library's source as another file of the program, and the accepted
# program prints the same either way.
# Usage: stub_private_members.sh IRON_BIN
set -uo pipefail
export IRON_BORROW_CACHE_MIN_FUNCS=0
IRON="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
BIN="$(dirname "${IRON}")"
IRONC="${BIN}/ironc"
export PATH="${BIN}:${PATH}"
WORK="$(mktemp -d -t iron-stub-members-XXXXXX)"
trap 'rm -rf "${WORK}"' EXIT
fail() { echo "FAIL: $*"; exit 1; }
mkdir -p "${WORK}/lib/src"
cd "${WORK}/lib"

cat > iron.toml <<'TOML'
[package]
name = "vault"
version = "0.1.0"
type = "lib"
TOML

cat > src/lib.iron <<'IRON'
pub object Counter {
    val secret: Int
    var hidden: Int
    -- A documented public field.
    pub val open: Int
    pub var level: Int
    pub init() {
        self.secret = 7
        self.hidden = 1
        self.open = 2
        self.level = 3
    }
    pub readonly func total() -> Int { return self.secret + self.hidden + self.level }
}

-- Built field by field: every field is public.
pub object P {
    pub val hp: Int
    pub val mp: Int
}

-- Built field by field by the library only.
pub object Q {
    pub val hp: Int
    val key: Int
}
pub func q() -> Q { return Q(1, 2) }

pub object Crate[T] {
    val inner: T
    pub val tag: Int
    pub init(v: T) {
        self.inner = v
        self.tag = 1
    }
    pub readonly func get() -> T { return self.inner }
}

pub object Pair[T] {
    pub val a: T
    val b: T
}

-- Code of the library that a consumer instantiates: it reads and sets the
-- private fields of the library's objects.
pub func peek[T](c: Counter, x: T) -> Int { return c.secret + c.hidden }
pub func keyed[T](x: T) -> Int { return Q(3, 4).key + Pair[Int](5, 6).b }
IRON
STUB=target/vault.iron-stub

# ── Writing ──────────────────────────────────────────────────────────────
iron build > build.log 2>&1 || { cat build.log; fail "library build"; }
[ -f "${STUB}" ] || fail "no stub written"
once() {
    [ "$(grep -cxF -- "$1" "${STUB}")" = "1" ] || { cat "${STUB}"; fail "stub does not have the line \`$1\` once"; }
}
for decl in '    val secret: Int' '    var hidden: Int' '    pub val open: Int' '    pub var level: Int' \
            '    pub val mp: Int' '    val key: Int' '    val inner: T' '    pub val tag: Int' \
            '    pub val a: T' '    val b: T' \
            '    pub readonly func open() -> Int {' '    pub readonly func level() -> Int {' \
            '    pub func set_level(_v: Int) {' '    pub readonly func mp() -> Int {'; do
    once "${decl}"
done
[ "$(grep -cxF '    pub val hp: Int' "${STUB}")" = "2" ] || { cat "${STUB}"; fail "stub does not declare \`pub val hp\` of P and of Q"; }
grep -qE '^ *pub (val|var) (secret|hidden|key|inner|b)\b' "${STUB}" && { cat "${STUB}"; fail "a private field is declared pub"; }
grep -qE 'func (secret|hidden|key|inner|b|tag|a)\(' "${STUB}" &&
    { cat "${STUB}"; fail "an accessor of a private field, or of a field of a generic object, is declared"; }
# The documentation of a field stays above it.
grep -B1 -xF '    pub val open: Int' "${STUB}" | head -1 | grep -qxF '    // A documented public field.' ||
    { cat "${STUB}"; fail "the documentation of a pub field is not above it"; }
cp "${STUB}" ../first.stub
rm -rf target
iron build > build.log 2>&1 || { cat build.log; fail "second library build"; }
cmp -s "${STUB}" ../first.stub || fail "the stub is not deterministic"
cd "${WORK}"

# ── Reading ──────────────────────────────────────────────────────────────
pack() {   # $1: app file
    {
        printf '%s\n' "-- @file: \"vault.iron-stub\" @line: 1 @lines: $(wc -l < lib/target/vault.iron-stub | tr -d ' ')"
        cat lib/target/vault.iron-stub
        printf '%s\n' '-- @file: "app.iron" @line: 1'
        cat "$1"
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
# The errors of a check, with the declaring file named one way.
errors() { grep '^error' | sed -e 's/vault\.iron-stub/LIB/g' -e 's/lib\.iron/LIB/g'; }

# Everything public, and the library's own code on its private fields.
cat > open.iron <<'IRON'
func main() {
    var c = Counter()
    c.level = 9
    println("{c.open} {c.level} {c.open()} {c.level()} {c.total()}")
    c.set_level(4)
    c.level += 1
    val p = P(1, 2)
    val x = q()
    val b = Crate[Int](3)
    val s = Crate[String]("s")
    println("{c.level} {p.hp} {p.mp()} {x.hp} {x.hp()} {b.tag} {b.get()} {s.get()} {s.tag()}")
    println("{peek(c, 1)} {keyed(1)}")
}
IRON
vendor open.iron
"${IRONC}" build --packed-source package.iron -o open_src > build.log 2>&1 ||
    { cat build.log; fail "open: building with the library's source"; }
want="$(./open_src)" || fail "open: running with the library's source"
[ "${want}" = "2 9 2 9 17
5 1 2 1 1 1 3 s 1
8 10" ] || fail "open: unexpected output ${want}"
pack open.iron
for mode in "--borrow-check=off" --borrow-check=on --borrow-check=strict; do
    out="$(check ${mode})" || { echo "${out}"; fail "open: rejected ${mode}"; }
done
for mode in "" --release; do
    "${IRONC}" build ${mode} --packed-source package.iron -Llib/target -lvault -o open > build.log 2>&1 ||
        { cat build.log; fail "open: linking the consumer to its library ${mode}"; }
    got="$(./open)" || fail "open: running ${mode}"
    [ "${got}" = "${want}" ] || fail "open ${mode}: expected ${want}, got ${got}"
done
# An optimized library defines the accessors the stub declares as well.
(cd lib && rm -rf target && iron build --release > build.log 2>&1) || { cat lib/build.log; fail "release library build"; }
cmp -s lib/target/vault.iron-stub first.stub || fail "the stub of a release build differs"
pack open.iron
"${IRONC}" build --release --packed-source package.iron -Llib/target -lvault -o open_rel > build.log 2>&1 ||
    { cat build.log; fail "open: linking the consumer to the release library"; }
[ "$(./open_rel)" = "${want}" ] || fail "open: differs against the release library"
# A `pub` field of a library's object is read and set in place: the
# accessor is in the archive, where a call of it is not inlined.
"${IRONC}" build --emit-c --packed-source package.iron > build.log 2>&1 || { cat build.log; fail "open: emitting C"; }
# Each accessor is named twice: its declaration and the one call written.
for acc in Iron_counter_open Iron_counter_level Iron_counter_set_level; do
    [ "$(grep -cF "${acc}(" .iron-build/package.c)" = "2" ] ||
        { grep -nF "${acc}(" .iron-build/package.c; fail "open: a field access calls ${acc}"; }
done

# The private fields stay private to the stub.
expect() {   # $1: name, $2: body of main, $3...: the errors, in order
    local name="$1"; shift
    printf 'func main() {\n%s\n}\n' "$1" > "${name}.iron"; shift
    local want; want="$(printf '%s\n' "$@")"
    for how in pack vendor; do
        "${how}" "${name}.iron"
        out="$(check)"
        got="$(errors <<< "${out}")"
        [ "${got}" = "${want}" ] || { echo "${out}"; fail "${name} (${how}): want \`${want}\`, got \`${got}\`"; }
    done
}
PRIVATE="is private to LIB and not visible from app.iron"
# The issue's consumer.
expect read '    val c = Counter()
    println("{c.secret}")' "error[E0320]: field 'secret' of 'Counter' ${PRIVATE}"
expect read_var '    val c = Counter()
    val n = c.hidden' "error[E0320]: field 'hidden' of 'Counter' ${PRIVATE}"
expect write '    var c = Counter()
    c.hidden = 4' "error[E0320]: field 'hidden' of 'Counter' ${PRIVATE}"
expect compound '    var c = Counter()
    c.hidden += 4' "error[E0320]: field 'hidden' of 'Counter' ${PRIVATE}"
expect closure '    val c = Counter()
    val f = func() -> Int { return c.secret }' "error[E0320]: field 'secret' of 'Counter' ${PRIVATE}"
expect pointer '    val c = heap Counter()
    val n = c.secret
    free c' "error[E0320]: field 'secret' of 'Counter' ${PRIVATE}"
expect returned '    val n = q().key' "error[E0320]: field 'key' of 'Q' ${PRIVATE}"
expect constructor '    val x = Q(1, 2)' \
    "error[E0320]: field 'key' of 'Q' (set by its field-wise constructor) ${PRIVATE}"
expect of_generic '    val b = Crate[Int](3)
    val n = b.inner' "error[E0320]: field 'inner' of 'Crate[Int]' ${PRIVATE}"
expect generic_constructor '    val p = Pair[String]("a", "b")' \
    "error[E0320]: field 'b' of 'Pair[String]' (set by its field-wise constructor) ${PRIVATE}"
# A `pub val` field is read, not set: the stub says which fields are `pub`.
expect pub_val_write '    var c = Counter()
    c.open = 9' "error[E0203]: cannot assign to pub val field 'open' — use pub var for mutable properties"

# A generic function of the consumer is the consumer's code, whatever type
# it is instantiated with.
cat > own_generic.iron <<'IRON'
func first[T](x: T) -> Int {
    val c = Counter()
    return c.secret
}
func main() {
    println("{first(1)}")
}
IRON
for how in pack vendor; do
    "${how}" own_generic.iron
    out="$(check)"
    [ "$(errors <<< "${out}")" = "error[E0320]: field 'secret' of 'Counter' ${PRIVATE}" ] ||
        { echo "${out}"; fail "own_generic (${how})"; }
done

# Reflection reads every field of a type, as it does between two files.
cat > reflect.iron <<'IRON'
func main() {
    val x = q()
    var n = 0
    comptime for f in fields(Q) {
        n += x.(f)
    }
    println("{n}")
}
IRON
for how in pack vendor; do
    "${how}" reflect.iron
    out="$(check)" || { echo "${out}"; fail "reflect (${how}): rejected"; }
done

echo "stub_private_members OK"
