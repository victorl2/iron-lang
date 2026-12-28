#!/usr/bin/env bash
# An interface default of a library stands for the implementor with `Self`
# (#1594): the names the compiler writes for Fields[Self]() and for `Self()`
# / `Self.make()` are not uses of a private object by the interface's file.
# The library exports a generic function, so the analysis of the consumer
# runs its second round, which sees the names the first round wrote.
# - private implementors of the library, which the stub declares, pass the
#   check in the consumer. They are not built: a default copied into an
#   implementor is defined by the archive and by the program (#2886).
# - implementors of the consumer are refused at their `impl` (E0339, #1625),
#   with no report about a private name. The same objects in a program of
#   several files are run by reflection_visibility.py.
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
pub func all() -> String { return "{Row.zero().a} {Pair.zero().a} {R2.twice()}" }
pub func ident[T](x: T) -> T { return x }
IRON

iron build > build.log 2>&1 || { cat build.log; fail "library build"; }
[ -f target/wares.iron-stub ] || fail "no stub written"
cd "${WORK}"

pack() {   # pack: package.iron from the stub and app.iron
    printf '%s\n' "-- @file: \"wares.iron-stub\" @line: 1 @lines: $(wc -l < lib/target/wares.iron-stub | tr -d ' ')"
    cat lib/target/wares.iron-stub
    printf '%s\n' '-- @file: "app.iron" @line: 1'
    cat app.iron
}

cat > app.iron <<'IRON'
func main() { println("{all()} {ident(1)}") }
IRON
pack > package.iron
"${IRONC}" check --packed-source package.iron > check.log 2>&1 ||
    { cat check.log; fail "private implementors of the library"; }

cat > app.iron <<'IRON'
object MyRow impl Zero {
    val a: Int
    val b: Int
}
object MyPair impl Zero {
    var a: Int
    init() { self.a = 5 }
}
object MyR2 impl Mk {
    var a: Int
    init() { self.a = 5 }
    init make() { self.a = 7 }
    readonly func v() -> Int { return self.a }
}
func main() {
    println("{MyRow.zero().a} {MyPair.zero().a} {MyR2.twice()} {ident(1)}")
}
IRON
pack > package.iron
"${IRONC}" check --packed-source package.iron > check.log 2>&1 &&
    fail "implementors of the consumer are accepted"
got="$(grep -oE '^error\[E[0-9]+\]: .[A-Za-z0-9]+' check.log | tr -d "'" | tr '\n' ';')"
want="error[E0339]: MyRow;error[E0339]: MyPair;error[E0339]: MyR2;"
[ "${got}" = "${want}" ] || { cat check.log; fail "reported \`${got}\`, expected \`${want}\`"; }
echo "stub_iface_default_self OK"
