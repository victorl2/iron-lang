#!/usr/bin/env bash
# An arm of a type match on the variable of a `for` loop, where code the
# arm runs replaces the element the variable is a copy of (#2192), under
# valgrind:
#   type_match_view_for/*.iron        the loop is over a list of interface
#       values, a list of optionals of one, an array of fixed size, a
#       bounded vector, a view, the variable of an outer loop, a field of
#       the receiver, of a global or of an object behind a handle, a
#       parameter taken by value, or a list of the function's own given to
#       a `var` parameter; the arm calls a function, a method or a function
#       value that assigns the element. A build without the checker accepts each (with
#       --borrow-check=on each is E0377, the loop over a view too since
#       #2204). The variable is the bytes of the element, copied without a
#       retain, so the element is held while the arm reads its binding: by
#       the arm, at the address of the element, or, for a list of
#       interface values, by the round of the loop, which keeps the value
#       it started with until it ends (#2218). Built without the checker,
#       with --release, --debug and --no-optimize, each prints its expected
#       output and runs without a memory error or a leak. Before, all but
#       plain_data.iron read freed memory.
#   type_match_view_for/replaced_before_*.iron    the round replaces its
#       own element before the match starts, and the arm replaces it again
#       (#2493): the arm reads the value the round started with. Before,
#       the arm's own hold, taken by the element's entry in the order of
#       the list, was a hold of the second value, and the binding went on
#       to read that one, another implementor, as the type the arm matched.
#       No arm of these loops over a list of interface values takes a hold
#       of its own: the program assigns an element, so the round keeps the
#       variable.
#   a library assigns the element (the library and the program are two
#       builds): an interface both know is treated by each as if the
#       other assigned and lent its elements (#2546), so the round of the
#       program keeps its variable and the library parks for it, whether
#       or not the program assigns an element itself, and also when the
#       library replaced the element before the match started (before,
#       that one ended with a segmentation fault). The matrix of such
#       programs is library_iface_elements_memcheck.sh.
#   type_match_view_for_quiet.iron    arms that release nothing, a loop
#       over a temporary and one over an unordered list: every mode accepts
#       the file and its generated code holds no view.
# Usage: type_match_view_for_memcheck.sh IRONC_BIN TESTS_DIR
set -uo pipefail
IRONC="$1"
TESTS="$2"
IRON="$(dirname "${IRONC}")/iron"
# shellcheck source=tests/support/borrow_mode.sh
. "$(dirname "$0")/../support/borrow_mode.sh"
build_unchecked
fail() { echo "FAIL: $*"; exit 1; }
command -v valgrind > /dev/null 2>&1 || { echo "type_match_view_for_memcheck SKIPPED (no valgrind)"; exit 0; }
work="$(mktemp -d)"
trap 'rm -rf "${work}"' EXIT

viewed=0
for f in "${TESTS}"/integration/type_match_view_for/*.iron; do
    name="$(basename "${f}" .iron)"
    out="$("${IRONC}" check "${f}" 2>&1)" || { echo "${out}"; fail "rejected without the checker: ${f}"; }
    for mode in "--borrow-check=on" "--borrow-check=strict"; do
        out="$("${IRONC}" check "${f}" ${mode} 2>&1)" && fail "accepted (${mode}): ${f}"
        grep -q 'error\[E0377\]' <<< "${out}" || { echo "${out}"; fail "no E0377 (${mode}): ${f}"; }
    done
    for flavor in "" "--release" "--debug" "--no-optimize"; do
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
    grep -qE 'iron_(match_hold|round_hold|match_hold_round)\(' "${work}/.iron-build/${name}.c" ||
        fail "neither an arm, a round nor the loop holds the element of the subject: ${f}"
    # The arm of a loop over a list of interface values reads the variable
    # the round keeps: a hold of its own by the element's entry in the
    # order of the list is a hold of whatever the entry has by then (#2493).
    grep -qE 'iron_match_hold_view\(.*_order\[' "${work}/.iron-build/${name}.c" &&
        fail "an arm holds an element of a list of interface values by its entry: ${f}"
    viewed=$((viewed + 1))
done
[ "${viewed}" -ge 20 ] || fail "only ${viewed} fixtures found"

quiet="${TESTS}/integration/type_match_view_for_quiet.iron"
for mode in "--borrow-check=off" "--borrow-check=on" "--borrow-check=strict"; do
    out="$("${IRONC}" check "${quiet}" ${mode} 2>&1)" || { echo "${out}"; fail "rejected (${mode:-default}): ${quiet}"; }
done
(cd "${work}" && cp "${quiet}" quiet.iron && "${IRONC}" build --emit-c quiet.iron > quiet.log 2>&1) ||
    { cat "${work}/quiet.log"; fail "does not build: ${quiet}"; }
grep -qE 'iron_match_hold(_view)?\(' "${work}/.iron-build/quiet.c" &&
    fail "an arm that releases nothing holds a view: ${quiet}"
for flavor in "" "--release" "--debug" "--no-optimize"; do
    (cd "${work}" && "${IRONC}" build ${flavor} quiet.iron -o quiet.bin > quiet.log 2>&1) ||
        { cat "${work}/quiet.log"; fail "does not build (${flavor:-default}): ${quiet}"; }
    valgrind -q --error-exitcode=77 --leak-check=full --errors-for-leak-kinds=definite \
        "${work}/quiet.bin" > "${work}/quiet.out" 2> "${work}/quiet.vg"
    rc=$?
    [ "${rc}" -eq 0 ] && [ ! -s "${work}/quiet.vg" ] ||
        { cat "${work}/quiet.vg"; fail "memory error or failure at run time (${flavor:-default}, exit ${rc}): ${quiet}"; }
    printf '13\n6521\n6638\nnote 2\n7 11\n12\nnote 2\n1 9\nnote 2\n2 10\n' | cmp -s - "${work}/quiet.out" ||
        { cat "${work}/quiet.out"; fail "unexpected output (${flavor:-default}): ${quiet}"; }
done

# A library replaces the element under the arm of the program.
[ -x "${UNCHECKED_IRON}" ] || fail "no iron next to ${UNCHECKED_IRONC}"
mkdir -p "${work}/lib/src"
cat > "${work}/lib/iron.toml" <<'TOML'
[package]
name = "wares"
version = "0.1.0"
type = "lib"
TOML
cat > "${work}/lib/src/lib.iron" <<'LIB'
pub func name(i: Int) -> String { return "name number {i} long enough for the heap" }
pub interface Order {
    readonly func label() -> String
}
pub object Limit impl Order {
    pub val tag: String
    pub val pts: [Int]
    pub readonly func label() -> String { return self.tag }
}
pub object Market impl Order {
    pub val tag: String
    pub readonly func label() -> String { return self.tag }
}
pub func cancel(var xs: [Order], i: Int) { xs[i] = Market(name(700 + i)) }
pub func walk(var xs: [Order]) -> Int {
    var n = 0
    var i = 0
    for x in xs {
        match x {
            Limit(l) -> {
                cancel(xs, i)
                n += l.pts.len()
            }
            else -> { n += 1 }
        }
        i += 1
    }
    return n
}
LIB
(cd "${work}/lib" && PATH="$(dirname "${UNCHECKED_IRONC}"):${PATH}" "${IRON}" build > build.log 2>&1) ||
    { cat "${work}/lib/build.log"; fail "the library does not build"; }
stub="${work}/lib/target/wares.iron-stub"
[ -f "${stub}" ] || fail "the library wrote no stub"
# The program assigns no element: its round keeps the variable all the same.
cat > "${work}/reads.iron" <<'APP'
func main() {
    var os: [Order] = [Limit(name(1), [1, 2, 3]), Market(name(2)), Limit(name(3), [4, 5, 6])]
    var i = 0
    for x in os {
        match x {
            Limit(l) -> {
                cancel(os, i)
                println("{l.tag} {l.pts.sum()}")
            }
            else -> { println("other {x.label()}") }
        }
        i += 1
    }
    for x in os { println(x.label()) }
}
APP
# The program assigns one too, and the library replaces the element of the
# third round before the match starts: the arm is left to the round.
cat > "${work}/assigns.iron" <<'APP'
func mine(var xs: [Order], i: Int) { xs[i] = Market(name(900 + i)) }
func main() {
    var os: [Order] = [Limit(name(1), [1, 2, 3]), Market(name(2)), Limit(name(3), [4, 5, 6])]
    var i = 0
    for x in os {
        if i == 2 { cancel(os, i) }
        match x {
            Limit(l) -> {
                cancel(os, i)
                println("{l.tag} {l.pts.sum()}")
                mine(os, i)
                println("{l.tag} {l.pts.sum()}")
            }
            else -> { println("other {x.label()}") }
        }
        println("x {x.label()}")
        i += 1
    }
    for x in os { println(x.label()) }
}
APP
n1="name number 1 long enough for the heap"
n2="name number 2 long enough for the heap"
n3="name number 3 long enough for the heap"
printf '%s\n' "${n1} 6" "other ${n2}" "${n3} 15" \
    "name number 700 long enough for the heap" "${n2}" "name number 702 long enough for the heap" > "${work}/reads.expected"
printf '%s\n' "${n1} 6" "${n1} 6" "x ${n1}" "other ${n2}" "x ${n2}" "${n3} 15" "${n3} 15" "x ${n3}" \
    "name number 900 long enough for the heap" "${n2}" "name number 902 long enough for the heap" > "${work}/assigns.expected"
for app in reads assigns; do
    {
        printf '%s\n' "-- @file: \"wares.iron-stub\" @line: 1 @lines: $(wc -l < "${stub}" | tr -d ' ')"
        cat "${stub}"
        printf '%s\n' "-- @file: \"${app}.iron\" @line: 1"
        cat "${work}/${app}.iron"
    } > "${work}/${app}_package.iron"
    (cd "${work}" && "${IRONC}" build --packed-source "${app}_package.iron" -Llib/target -lwares -o "${app}.bin" > "${app}.log" 2>&1) ||
        { cat "${work}/${app}.log"; fail "the program does not build against the library: ${app}"; }
    valgrind -q --error-exitcode=77 --leak-check=full --errors-for-leak-kinds=definite \
        "${work}/${app}.bin" > "${work}/${app}.out" 2> "${work}/${app}.vg"
    rc=$?
    [ "${rc}" -eq 0 ] && [ ! -s "${work}/${app}.vg" ] ||
        { cat "${work}/${app}.vg"; fail "memory error or failure at run time (exit ${rc}): a library replaces the element (${app})"; }
    cmp -s "${work}/${app}.out" "${work}/${app}.expected" ||
        { diff "${work}/${app}.out" "${work}/${app}.expected"; fail "unexpected output: a library replaces the element (${app})"; }
    (cd "${work}" && "${IRONC}" build --emit-c --packed-source "${app}_package.iron" > "${app}.log" 2>&1) ||
        { cat "${work}/${app}.log"; fail "does not build: ${app}"; }
done
for app in reads assigns; do
    grep -qE 'iron_round_hold\(' "${work}/.iron-build/${app}_package.c" ||
        fail "the round of a program does not hold the element a library can replace (${app})"
    grep -qE 'iron_match_hold_view\(.*_order\[' "${work}/.iron-build/${app}_package.c" &&
        fail "an arm holds an element of a list of interface values by its entry where the round keeps the variable (${app})"
done

echo "type_match_view_for_memcheck OK (${viewed} loops whose arm's element is replaced run clean in four builds, the arms that release nothing hold no view, a library's assignment is held against by the round)"
