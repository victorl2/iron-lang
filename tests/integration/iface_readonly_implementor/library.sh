#!/usr/bin/env bash
# A readonly implementor of a method its interface declares as changing the
# receiver (#2986), declared in a library: the library and the program that
# links it each write the call their dispatcher makes, and the two do not
# collide. Called through either, the list of the receiver is kept: the method
# reads a copy of it, since neither side sees whether the other takes a lock
# (#3098), or the program stops before the buffer it reads is freed. (Both
# implementors are the library's: one of the program is #1625.)
# Usage: library.sh IRON_BIN
set -uo pipefail
IRON="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
BIN="$(dirname "${IRON}")"
IRONC="${BIN}/ironc"
export PATH="${BIN}:${PATH}"
WORK="$(mktemp -d -t iron-readonly-implementor-XXXXXX)"
trap 'rm -rf "${WORK}"' EXIT
fail() { echo "FAIL: $*"; exit 1; }
mkdir -p "${WORK}/lib/src"
cd "${WORK}/lib"

cat > iron.toml <<'TOML'
[package]
name = "takers"
version = "0.1.0"
type = "lib"
TOML

cat > src/lib.iron <<'IRON'
pub interface Taker {
    func take(f: func() -> Void) -> Int
    func grow(i: Int)
}
pub object Many impl Taker {
    pub var items: [Int]
    pub init(k: Int) { self.items = [k, k + 1] }
    pub readonly func take(f: func() -> Void) -> Int {
        f()
        return self.items[0]
    }
    pub func grow(i: Int) { self.items.push(i) }
}
pub object Two impl Taker {
    pub var k: Int
    pub init(k: Int) { self.k = k }
    pub func take(f: func() -> Void) -> Int {
        f()
        return self.k
    }
    pub func grow(i: Int) { self.k += i }
}
pub func ask(var ts: [Taker], f: func() -> Void) -> Int { return ts[0].take(f) }
IRON

iron build > build.log 2>&1 || { cat build.log; fail "library build"; }
[ -f target/takers.iron-stub ] || fail "no stub written"
cd "${WORK}"

# consumer NAME CALL [FLAG]: builds and runs a program that prints CALL.
consumer() {
    cat > app.iron <<IRON
var ts: [Taker] = [Many(1), Two(2)]
func grow_all() { for i in range(64) { ts[0].grow(i) } }
func nothing() {}
func main() { println("{$2}") }
IRON
    {
        printf '%s\n' "-- @file: \"takers.iron-stub\" @line: 1 @lines: $(wc -l < lib/target/takers.iron-stub | tr -d ' ')"
        cat lib/target/takers.iron-stub
        printf '%s\n' '-- @file: "app.iron" @line: 1'
        cat app.iron
    } > package.iron
    "${IRONC}" build --packed-source package.iron -Llib/target -ltakers -o "$1" ${3:+"$3"} > build.log 2>&1 ||
        { [ -n "${refused:-}" ] && return; cat build.log; fail "$1: build"; }
    got="$("./$1" 2>&1)"
    rc=$?
}

consumer own_quiet 'ts[0].take(nothing)'
[ "${rc} ${got}" = "0 1" ] || fail "own_quiet: exit ${rc}, ${got}"
consumer library_quiet 'ask(ts, nothing)'
[ "${rc} ${got}" = "0 1" ] || fail "library_quiet: exit ${rc}, ${got}"
# The checker sees that `ask` runs `grow_all` during a call on `ts` (#3447);
# without it the method reads the receiver as it was at the call.
rc=refused; refused=1 consumer library_checked 'ask(ts, grow_all)'
[ "${rc}" = refused ] && grep -q '^error\[E0377\]' build.log || { cat build.log; fail "library_checked: not refused"; }
for call in 'own ts[0].take(grow_all)' 'library ask(ts, grow_all)'; do
    consumer "${call%% *}" "${call#* }" --borrow-check=off
    [ "${rc} ${got}" = "0 1" ] || fail "${call%% *}: exit ${rc}, ${got}"
done
echo "iface_readonly_implementor_library OK"
