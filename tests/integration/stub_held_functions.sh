#!/usr/bin/env bash
# A library hands out its functions through its globals (#3420). The stub
# states above each global that holds a function whether every function it
# may hold is fully verified, and a program that calls one is judged by it:
# not fully verified, and E0381 under strict, where one may not be. A stub of
# an older format says nothing, which counts as "may not be".
# Usage: stub_held_functions.sh IRON_BIN
set -uo pipefail
IRON="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
BIN="$(dirname "${IRON}")"
IRONC="${BIN}/ironc"
export PATH="${BIN}:${PATH}"
WORK="$(mktemp -d -t iron-stub-held-XXXXXX)"
trap 'rm -rf "${WORK}"' EXIT
fail() { echo "FAIL: $*"; exit 1; }
mkdir -p "${WORK}/lib/src"
cd "${WORK}/lib"
printf '[package]\nname = "held"\nversion = "0.1.0"\ntype = "lib"\n' > iron.toml
cat > src/lib.iron <<'IRON'
pub object Buf { pub val id: Int }
pub object Runner {
    val f: func(Int) -> Int
    pub init(f: func(Int) -> Int) { self.f = f }
}
func broken(n: Int) -> Int {
    val b = heap Buf(n)
    free b
    return b.id
}
func good(n: Int) -> Int { return n + 1 }
func sum(a: Int, b: Int) -> Int { return a + b }
func apply(f: func(Int, Int, Int) -> Int) -> Int { return f(1, 2, 3) }

pub val direct: func(Int) -> Int = broken
pub val fine: func(Int) -> Int = good
pub val written = func(n: Int) -> Int { return broken(n) }
pub val written_fine = func(n: Int) -> Int { return n }
pub val several: [func(Int) -> Int] = [good, broken]
pub val several_fine: [func(Int) -> Int] = [good, good]
pub val inside = Runner(broken)
pub val inside_fine = Runner(good)
pub val (left, right) = (good, broken)
// Given another function later.
pub var assigned: func(Int) -> Int = good
pub func turn() { assigned = broken }
// Never given another one.
pub var kept: func(Int, Int) -> Int = sum
pub val applies: func(func(Int, Int, Int) -> Int) -> Int = apply
pub val number: Int = 3
// A function that returns what a global holds.
var hidden: func(Int) -> Int = broken
pub func get() -> func(Int) -> Int { return hidden }
pub func get_fine() -> func(Int) -> Int { return fine }
// One the program may write.
func nothing() -> Int { return 0 }
pub var hook: func() -> Int = nothing
pub func run_hook() -> Int {
    val f = hook
    return f()
}
IRON
# (The checker refuses `broken`.)
"${IRON}" build --borrow-check=off > build.log 2>&1 || { cat build.log; fail "the library does not build"; }
STUB="${WORK}/lib/target/held.iron-stub"

# What stands above each global.
above() {   # $1: the start of the declaration, $2: its stamp line, or "-"
    local got
    got="$(grep -B1 -F -- "$1" "${STUB}" | head -n 1)"
    if [ "$2" = "-" ]; then
        grep -q 'iron:stamp' <<< "${got}" && { cat "${STUB}"; fail "a stamp above: $1"; }
        grep -qF -- "$1" "${STUB}" || { cat "${STUB}"; fail "not in the stub: $1"; }
        return
    fi
    [ "${got}" = "//iron:stamp $2" ] || { cat "${STUB}"; fail "above '$1': '${got}', not '$2'"; }
}
above "pub val direct:" "verified"
above "pub val fine:" "verified full"
above "pub val written:" "verified"
above "pub val written_fine:" "verified full"
above "pub val several:" "verified"
above "pub val several_fine:" "verified full"
above "pub val inside:" "verified"
above "pub val inside_fine:" "verified full"
# Two names of one initializer.
above "pub val left:" "verified"
above "pub val right:" "verified"
above "pub var assigned:" "verified"
above "pub var kept:" "verified full"
above "pub var hook:" "verified full"
above "pub val applies:" "verified full"
above "pub val number:" "-"
grep -B5 '^pub func get()' "${STUB}" | grep -qx '//iron:stamp verified' \
    || { cat "${STUB}"; fail "a function that returns what a global holds is fully verified"; }
grep -B5 '^pub func get_fine()' "${STUB}" | grep -qx '//iron:stamp verified full' \
    || { cat "${STUB}"; fail "get_fine is not fully verified"; }

cd "${WORK}"
cat > dep.iron <<'IRON'
pub func stale(a: Int, b: Int, c: Int) -> Int {
    val p = heap Slot(a)
    free p
    return p.n
}
pub func stale_zero() -> Int { return stale(1, 2, 3) }
object Slot { val n: Int }
IRON
# A program checked against the stub $1, with a file that does not check itself.
pack() {
    {
        echo "-- @file: \"held.iron-stub\" @line: 1 @lines: $(wc -l < "$1" | tr -d ' ')"
        cat "$1"
        echo "-- @file: \"dep/dep.iron\" @line: 1 @lines: $(wc -l < dep.iron | tr -d ' ')"
        cat dep.iron
        echo '-- @file: "app.iron" @line: 1'
        cat
    } > package.iron
}
check() { "${IRONC}" check --packed-source package.iron --borrow-check-path=dep/=off "$@" 2>&1; }
refused() {   # $1: stub, $2: a part of the message; the program is on stdin
    local out
    pack "$1"
    out="$(check --borrow-check=on --report-borrow=json)" || { echo "${out}"; fail "rejected under on ($2)"; }
    grep '"name": "main"' <<< "${out}" | grep '"fully_verified": false' > /dev/null \
        || { grep '"name": "main"' <<< "${out}"; fail "main is fully verified ($2)"; }
    out="$(check --borrow-check=strict)" && { tail -n 5 package.iron; fail "accepted under strict ($2)"; }
    [ "$(grep -c '^error\[' <<< "${out}")" = 1 ] || { echo "${out}"; fail "not one error ($2)"; }
    grep -qF "error[E0381]: $2" <<< "${out}" || { echo "${out}"; fail "no such message: $2"; }
}
accepted() {   # $1: stub; the program is on stdin
    local out
    pack "$1"
    out="$(check --borrow-check=strict)" || { echo "${out}"; tail -n 5 package.iron; fail "rejected under strict"; }
}
calls() { echo "the function value called here may be one the library's global \`$1\` holds, which can reach code that is not verified"; }

refused "${STUB}" "$(calls direct)" <<< 'func main() { println("{direct(1)}") }'
refused "${STUB}" "$(calls written)" <<< 'func main() { println("{written(1)}") }'
refused "${STUB}" "$(calls several)" <<< 'func main() { println("{several[0](1)}") }'
refused "${STUB}" "$(calls right)" <<< 'func main() { println("{right(1)}") }'
refused "${STUB}" "$(calls direct)" <<'IRON'
func main() {
    val f = direct
    println("{f(1)}")
}
IRON
# Given to a function of the program, which runs it.
refused "${STUB}" "$(calls direct)" <<'IRON'
func run(f: func(Int) -> Int) -> Int { return f(1) }
func main() { println("{run(direct)}") }
IRON
refused "${STUB}" "$(calls assigned)" <<'IRON'
func main() {
    val f = assigned
    println("{f(1)}")
}
IRON
refused "${STUB}" "the function given to \`map\` here may be one the library's global \`direct\` holds, which can reach code that is not verified" \
    <<< 'func main() { println("{len([1].map(direct))}") }'
refused "${STUB}" '`get` is a library function that can reach code that is not verified' <<'IRON'
func main() {
    val f = get()
    println("{f(1)}")
}
IRON
# The library runs what a function it hands out is given.
refused "${STUB}" 'the function given to `applies` here may be `stale`, which is not verified' <<< 'func main() { println("{applies(stale)}") }'

# The program puts its own function there, and the library runs it.
given='the function given to `hook` here may be `stale_zero`, which can reach `stale`, and that is not verified'
refused "${STUB}" "${given}" <<'IRON'
func main() {
    hook = stale_zero
    println("{run_hook()}")
}
IRON
refused "${STUB}" "${given}" <<'IRON'
func put(var f: func() -> Int) { f = stale_zero }
func main() {
    put(hook)
    println("{run_hook()}")
}
IRON
accepted "${STUB}" <<'IRON'
func seven() -> Int { return 7 }
func main() {
    hook = seven
    println("{run_hook()}")
}
IRON

accepted "${STUB}" <<'IRON'
func three(a: Int, b: Int, c: Int) -> Int { return a + b + c }
func main() {
    println("{fine(1)} {written_fine(1)} {several_fine[0](1)} {len([1].map(fine))} {number}")
    val f = get_fine()
    val k = kept
    println("{f(1)} {k(1, 2)} {applies(three)}")
}
IRON
# A program that calls no function value has nothing to do with them.
accepted "${STUB}" <<< 'func main() { println("{number}") }'

# A stub written before format 15.
sed -e 's/^-- iron-stub-borrow: [0-9]*$/-- iron-stub-borrow: 14/' "${STUB}" |
    awk '{ if (held != "" && $0 !~ /^pub va[lr] /) print held; held = ""
           if ($0 ~ /^\/\/iron:stamp /) held = $0; else print }' > old.stub
grep -q '^-- iron-stub-borrow: 14$' old.stub || fail "format 14: the version line was not rewritten"
grep -B1 '^pub va[lr] ' old.stub | grep -q 'iron:stamp' && fail "format 14: a stamp is left above a global"
grep -q '^//iron:stamp verified full$' old.stub || fail "format 14: the stamps of the functions are gone"
refused old.stub 'the function value called here may be one the library'"'"'s global `fine` holds, whose stub does not say whether it is verified' \
    <<< 'func main() { println("{fine(1)}") }'
accepted old.stub <<< 'func main() { println("{number}") }'

# The stamp above a global outside a stub.
printf '//iron:stamp verified full\nval g: Int = 1\nfunc main() { println("{g}") }\n' > own.iron
out="$("${IRONC}" check own.iron 2>&1)" && fail "a stamp above a global of a program is accepted"
grep -q 'E0382' <<< "${out}" || { echo "${out}"; fail "a stamp above a global of a program: not E0382"; }

echo "stub_held_functions OK"
