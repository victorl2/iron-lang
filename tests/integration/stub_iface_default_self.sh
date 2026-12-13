#!/usr/bin/env bash
# An interface default of a library, copied into a private implementor of
# its consumer, stands for the implementor with `Self` (#1594): the names
# the compiler writes for Fields[Self]() and for `Self()` / `Self.make()`
# are not uses of the consumer's private object by the stub. The library
# exports a generic function, so the analysis runs its second round, which
# sees the names the first round wrote.
# Usage: stub_iface_default_self.sh IRON_BIN
set -uo pipefail
IRON="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
BIN="$(dirname "${IRON}")"
IRONC="${BIN}/ironc"
export PATH="${BIN}:${PATH}"
WORK="$(mktemp -d -t iron-stub-default-self-XXXXXX)"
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
pub interface Zero {
    static func zero() -> Self {
        var b = Fields[Self]()
        comptime for f in fields(Self) {
            comptime match f.type {
                Int -> { b.(f) = 0 }
                else -> { }
            }
        }
        return b.build()
    }
}
pub interface Mk {
    static func twice() -> Int {
        val a = Self.make()
        val b = Self()
        return a.v() + b.v()
    }
    readonly func v() -> Int
}
pub func ident[T](x: T) -> T { return x }
IRON

iron build > build.log 2>&1 || { cat build.log; fail "library build"; }
[ -f target/wares.iron-stub ] || fail "no stub written"
cd "${WORK}"

cat > app.iron <<'IRON'
object Row impl Zero {
    val a: Int
    val b: Int
}
object Pair impl Zero {
    var a: Int
    init() { self.a = 5 }
}
object R2 impl Mk {
    var a: Int
    init() { self.a = 5 }
    init make() { self.a = 7 }
    readonly func v() -> Int { return self.a }
}
func main() {
    println("{Row.zero().a} {Pair.zero().a} {R2.twice()} {ident(1)}")
}
IRON
{
    printf '%s\n' "-- @file: \"wares.iron-stub\" @line: 1 @lines: $(wc -l < lib/target/wares.iron-stub | tr -d ' ')"
    cat lib/target/wares.iron-stub
    printf '%s\n' '-- @file: "app.iron" @line: 1'
    cat app.iron
} > package.iron
"${IRONC}" build --packed-source package.iron -Llib/target -lwares -o app > build.log 2>&1 ||
    { cat build.log; fail "a private implementor of the consumer"; }
got="$(./app 2>&1)" || { echo "${got}"; fail "running the consumer"; }
[ "${got}" = "0 0 12 1" ] || fail "the consumer prints \`${got}\`, expected \`0 0 12 1\`"
echo "stub_iface_default_self OK"
