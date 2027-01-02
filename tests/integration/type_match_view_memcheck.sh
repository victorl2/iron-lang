#!/usr/bin/env bash
# An arm of a type match whose subject is replaced by code the arm cannot
# see into (#2019), under valgrind:
#   type_match_view/*.iron            the subject is a local binding other
#       code can reach: a `var` parameter given the same variable as
#       another one, a variable a closure writes, a variable a closure
#       captured, a `var` parameter given a field, a global or an
#       element of a fixed array that a function value replaces; an
#       interface value or an optional of one, with implementors that own
#       memory and with ones that do not. A default
#       build accepts each (with --borrow-check=on each is E0377). The arm
#       reads its binding through a view of its own, which goes to the
#       parked value when the subject is replaced: built in the default
#       mode, with --release and with --debug, each prints its expected
#       output (the value
#       the arm matched, not the new one read as the old type) and runs
#       without a memory error or a leak.
#   type_match_view_private.iron      subjects nothing else can reach, or
#       that are no local binding: the generated code takes no view.
#   a library                         a function of a library replaces the
#       subject through a second `var` parameter: the interface has drop
#       glue in both builds, so the release in the library parks the value.
#   type_match_view_stale.iron        a pointer made from the binding after
#       the replacement and read after the arm: the program stops at the
#       read (a dangling pointer), it does not read the parked value after
#       it was released.
#   type_match_view_pointer/*.iron    a checked pointer made from the
#       binding (#2024). stops_*: the pointer was made while the binding
#       was the variable, and is read after the variable was replaced or
#       after the arm: the program stops at the read with the message in
#       the .stops file, after printing the .expected lines, and reads no
#       invalid memory (before, it read the new value as the old type).
#       runs_*: the pointer is good where it is read (made after the
#       replacement and read in the arm; no replacement; a subject nothing
#       else can reach, read after the arm). Each in the unchecked build and
#       with --release, --debug and --no-optimize.
# Usage: type_match_view_memcheck.sh IRONC_BIN TESTS_DIR
set -uo pipefail
IRONC="$1"
TESTS="$2"
IRON="$(dirname "${IRONC}")/iron"
# shellcheck source=tests/support/borrow_mode.sh
. "$(dirname "$0")/../support/borrow_mode.sh"
build_unchecked
fail() { echo "FAIL: $*"; exit 1; }
command -v valgrind > /dev/null 2>&1 || { echo "type_match_view_memcheck SKIPPED (no valgrind)"; exit 0; }
work="$(mktemp -d)"
trap 'rm -rf "${work}"' EXIT

viewed=0
for f in "${TESTS}"/integration/type_match_view/*.iron; do
    name="$(basename "${f}" .iron)"
    out="$("${IRONC}" check "${f}" 2>&1)" || { echo "${out}"; fail "rejected without the checker: ${f}"; }
    for mode in "--borrow-check=on" "--borrow-check=strict"; do
        out="$("${IRONC}" check "${f}" ${mode} 2>&1)" && fail "accepted (${mode}): ${f}"
        grep -q 'error\[E0377\]' <<< "${out}" || { echo "${out}"; fail "no E0377 (${mode}): ${f}"; }
    done
    for flavor in "" "--release" "--debug"; do
        (cd "${work}" && "${IRONC}" build ${flavor} "${f}" -o "${name}.bin" > "${name}.log" 2>&1) ||
            { cat "${work}/${name}.log"; fail "does not build (${flavor:-default}): ${f}"; }
        valgrind -q --error-exitcode=77 --leak-check=full --errors-for-leak-kinds=definite \
            "${work}/${name}.bin" > "${work}/${name}.out" 2> "${work}/${name}.vg"
        rc=$?
        [ "${rc}" -eq 0 ] && [ ! -s "${work}/${name}.vg" ] ||
            { cat "${work}/${name}.vg"; fail "memory error or failure at run time (${flavor:-default}, exit ${rc}): ${f}"; }
        cmp -s "${work}/${name}.out" "${f%.iron}.expected" ||
            { diff "${work}/${name}.out" "${f%.iron}.expected"; fail "unexpected output (${flavor:-default}): ${f}"; }
    done
    (cd "${work}" && cp "${f}" "${name}.iron" && "${IRONC}" build --emit-c "${name}.iron" > "${name}.log" 2>&1) ||
        { cat "${work}/${name}.log"; fail "does not build: ${f}"; }
    grep -q 'iron_match_hold_view(' "${work}/.iron-build/${name}.c" ||
        fail "no arm takes a view of its subject: ${f}"
    viewed=$((viewed + 1))
done
[ "${viewed}" -ge 12 ] || fail "only ${viewed} fixtures found"

private="${TESTS}/integration/type_match_view_private.iron"
for mode in "--borrow-check=off" "--borrow-check=on" "--borrow-check=strict"; do
    out="$("${IRONC}" check "${private}" ${mode} 2>&1)" || { echo "${out}"; fail "rejected (${mode:-default}): ${private}"; }
done
(cd "${work}" && cp "${private}" private.iron && "${IRONC}" build --emit-c private.iron > private.log 2>&1) ||
    { cat "${work}/private.log"; fail "does not build: ${private}"; }
grep -q 'iron_match_hold_view(' "${work}/.iron-build/private.c" &&
    fail "an arm takes a view of a subject nothing else can reach: ${private}"
grep -q 'iron_match_park_as(' "${work}/.iron-build/private.c" ||
    fail "the release of an interface value does not look for a hold: ${private}"
(cd "${work}" && "${IRONC}" build private.iron -o private.bin > private.log 2>&1) ||
    { cat "${work}/private.log"; fail "does not build: ${private}"; }
valgrind -q --error-exitcode=77 --leak-check=full --errors-for-leak-kinds=definite \
    "${work}/private.bin" > "${work}/private.out" 2> "${work}/private.vg"
rc=$?
[ "${rc}" -eq 0 ] && [ ! -s "${work}/private.vg" ] ||
    { cat "${work}/private.vg"; fail "memory error or failure at run time (exit ${rc}): ${private}"; }
printf '6 3\n2 4096\n8\n10\n2\n' | cmp -s - "${work}/private.out" ||
    { cat "${work}/private.out"; fail "unexpected output: ${private}"; }

stale="${TESTS}/integration/type_match_view_stale.iron"
(cd "${work}" && "${IRONC}" build "${stale}" -o stale.bin > stale.log 2>&1) ||
    { cat "${work}/stale.log"; fail "does not build: ${stale}"; }
valgrind -q --error-exitcode=77 "${work}/stale.bin" > "${work}/stale.out" 2> "${work}/stale.vg"
rc=$?
[ "${rc}" -eq 134 ] || { cat "${work}/stale.vg"; fail "not stopped at the read after the arm (exit ${rc}): ${stale}"; }
grep -q 'dangling stack pointer' "${work}/stale.vg" ||
    { cat "${work}/stale.vg"; fail "no dangling pointer message: ${stale}"; }
grep -qE 'Invalid (read|write)' "${work}/stale.vg" &&
    { cat "${work}/stale.vg"; fail "invalid access at run time: ${stale}"; }
printf '6\n' | cmp -s - "${work}/stale.out" ||
    { cat "${work}/stale.out"; fail "unexpected output: ${stale}"; }

pointers=0
for f in "${TESTS}"/integration/type_match_view_pointer/*.iron; do
    name="$(basename "${f}" .iron)"
    out="$("${IRONC}" check "${f}" 2>&1)" || { echo "${out}"; fail "rejected without the checker: ${f}"; }
    for flavor in "" "--release" "--debug" "--no-optimize"; do
        (cd "${work}" && "${IRONC}" build ${flavor} "${f}" -o "${name}.bin" > "${name}.log" 2>&1) ||
            { cat "${work}/${name}.log"; fail "does not build (${flavor:-default}): ${f}"; }
        if [ -f "${f%.iron}.stops" ]; then
            (valgrind -q --error-exitcode=77 "${work}/${name}.bin" > "${work}/${name}.out" 2> "${work}/${name}.vg"
             echo $? > "${work}/${name}.rc") 2> /dev/null
            rc="$(cat "${work}/${name}.rc")"
            [ "${rc}" -eq 134 ] ||
                { cat "${work}/${name}.out" "${work}/${name}.vg"; fail "not stopped at the read through the pointer (${flavor:-default}, exit ${rc}): ${f}"; }
            grep -qF "$(cat "${f%.iron}.stops")" "${work}/${name}.vg" ||
                { cat "${work}/${name}.vg"; fail "not the message of ${name}.stops (${flavor:-default}): ${f}"; }
            grep -qE 'Invalid (read|write)|uninitialised' "${work}/${name}.vg" &&
                { cat "${work}/${name}.vg"; fail "invalid access at run time (${flavor:-default}): ${f}"; }
        else
            valgrind -q --error-exitcode=77 --leak-check=full --errors-for-leak-kinds=definite \
                "${work}/${name}.bin" > "${work}/${name}.out" 2> "${work}/${name}.vg"
            rc=$?
            [ "${rc}" -eq 0 ] && [ ! -s "${work}/${name}.vg" ] ||
                { cat "${work}/${name}.vg"; fail "memory error or failure at run time (${flavor:-default}, exit ${rc}): ${f}"; }
        fi
        cmp -s "${work}/${name}.out" "${f%.iron}.expected" ||
            { diff "${work}/${name}.out" "${f%.iron}.expected"; fail "unexpected output (${flavor:-default}): ${f}"; }
    done
    pointers=$((pointers + 1))
done
[ "${pointers}" -ge 15 ] || fail "only ${pointers} pointer fixtures found"

# A library replaces the value: the library and the program are two builds,
# and the release in the library's code parks the value for the arm in the
# program's (before, the arm read 777 888).
if [ -x "${UNCHECKED_IRON}" ]; then
    mkdir -p "${work}/lib/src"
    cat > "${work}/lib/iron.toml" <<'TOML'
[package]
name = "wares"
version = "0.1.0"
type = "lib"
TOML
    cat > "${work}/lib/src/lib.iron" <<'LIB'
pub interface Order {
    readonly func qty() -> Int
}
pub object Limit impl Order {
    pub val q: Int
    pub val price: Int
    pub readonly func qty() -> Int { return self.q }
}
pub object Market impl Order {
    pub val a: Int
    pub val b: Int
    pub readonly func qty() -> Int { return self.a }
}
pub func cancel(var o: Order) { o = Market(777, 888) }
LIB
    cat > "${work}/app.iron" <<'APP'
func go(var a: Order, var b: Order) {
    match a {
        Limit(l) -> {
            cancel(b)
            println("{l.q} {l.price} {a.qty()}")
        }
        Market(m) -> println("market {m.a}")
    }
}
func main() {
    var o: Order = Limit(5, 100)
    go(o, o)
}
APP
    (cd "${work}/lib" && PATH="$(dirname "${UNCHECKED_IRONC}"):${PATH}" "${IRON}" build > build.log 2>&1) ||
        { cat "${work}/lib/build.log"; fail "the library does not build"; }
    stub="${work}/lib/target/wares.iron-stub"
    [ -f "${stub}" ] || fail "the library wrote no stub"
    {
        printf '%s\n' "-- @file: \"wares.iron-stub\" @line: 1 @lines: $(wc -l < "${stub}" | tr -d ' ')"
        cat "${stub}"
        printf '%s\n' '-- @file: "app.iron" @line: 1'
        cat "${work}/app.iron"
    } > "${work}/package.iron"
    (cd "${work}" && "${IRONC}" build --packed-source package.iron -Llib/target -lwares -o app.bin > app.log 2>&1) ||
        { cat "${work}/app.log"; fail "the program does not build against the library"; }
    valgrind -q --error-exitcode=77 --leak-check=full --errors-for-leak-kinds=definite \
        "${work}/app.bin" > "${work}/app.out" 2> "${work}/app.vg"
    rc=$?
    [ "${rc}" -eq 0 ] && [ ! -s "${work}/app.vg" ] ||
        { cat "${work}/app.vg"; fail "memory error or failure at run time (exit ${rc}): a library replaces the subject"; }
    printf '5 100 777\n' | cmp -s - "${work}/app.out" ||
        { cat "${work}/app.out"; fail "unexpected output: a library replaces the subject"; }
else
    fail "no iron next to ${UNCHECKED_IRONC}"
fi

echo "type_match_view_memcheck OK (${viewed} viewed subjects of a build without the checker run clean in three builds, the private subjects take no view, a pointer kept past the arm stops the program, ${pointers} programs with a pointer made from the binding stop or run as written in four builds, a library's release parks the value)"
