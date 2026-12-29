#!/usr/bin/env bash
# result_convention.sh: Result in the prelude, and the operations that
# return one (#1868).
#
#   accept/methods     is_ok, is_err, value_or and expect on every kind of
#                      value, and on a Result[Void, E]
#   accept/ownership   the value and the error are each dropped once, for
#                      lists, strings, tables, nocopy resources, optionals
#                      and Void, on both variants
#   accept/parse       String.to_int / to_float: a number, or which of
#                      empty, invalid (and where) and out of range
#   accept/handles     the FileHandle in the Result of FileHandle.open is
#                      closed exactly once: when its holder is dropped
#                      (binding, temporary, list, tuple, optional), not
#                      again after close(), and never for a descriptor
#                      number that another file has been given since
#   accept/io_errors   every IO operation and FileHandle.open: which
#                      IOError, with the path (Linux: it also needs
#                      /dev/full and /proc)
#   accept/discard     `val _ = call()` drops a Result on purpose: any
#                      number of them in one scope, no W0620, each value
#                      freed once (#2078)
#   accept/expect_moves  expect() on the call's own Result moves the value
#                      out (#2245): a value with a destructor, a list, a
#                      table, an interface value and a FileHandle, in main,
#                      in a task body and in a callback, each dropped once
#   reject/*           what is not accepted, by error code (first line of
#                      each file: `-- expect: E0NNN`)
#
# Each accepted program is checked with the borrow checker on and strict
# (no diagnostic allowed), built in debug and with --release, run, and its
# output compared with the .expected file; the debug build also runs under
# valgrind when it is installed (no error, no leak). expect() on an Err
# must stop the program with its message.
#
# Usage: result_convention.sh IRONC_BIN REPO_ROOT
set -euo pipefail

IRONC="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
ROOT="$(cd "$2" && pwd)"
SRC="${ROOT}/tests/integration/result"
WORK="$(mktemp -d -t iron-result-XXXXXX)"
trap 'rm -rf "${WORK}"' EXIT
cd "${WORK}"

fail=0
note() { echo "FAIL: $*"; fail=1; }

linux=0
if [ "$(uname -s)" = "Linux" ] && [ -e /dev/full ] && [ -r /proc/self/status ]; then linux=1; fi
have_valgrind=0
if command -v valgrind > /dev/null 2>&1; then have_valgrind=1; fi

# The diagnostics of an accepted program: none, except W0620 at the
# statements that drop a Result on purpose to show that the unused value is
# freed there (#2078), as many as the program has such statements.
only_dropped() {
    local all w
    all="$(grep -cE '^(warning|error)' "$1" || true)"
    w="$(grep -cE '^warning\[W0620\]' "$1" || true)"
    [ "${all}" = "${dropped}" ] && [ "${w}" = "${dropped}" ]
}

for name in methods ownership parse handles io_errors discard expect_moves; do
    file="${SRC}/accept/${name}.iron"
    dropped=0
    if [ "${name}" = "ownership" ]; then dropped=4; fi
    if [ "${name}" = "handles" ]; then dropped=1; fi
    if [ "${name}" = "io_errors" ] && [ "${linux}" = "0" ]; then continue; fi
    for mode in on strict; do
        if ! "${IRONC}" check "--borrow-check=${mode}" "${file}" > check.log 2>&1 || ! only_dropped check.log; then
            note "${name}: --borrow-check=${mode} reports"; head -20 check.log
        fi
    done
    for build in debug release; do
        flag=""; if [ "${build}" = "release" ]; then flag="--release"; fi
        if ! "${IRONC}" build ${flag} "${file}" -o "${WORK}/${name}_${build}" > build.log 2>&1; then
            note "${name}: ${build} build"; head -20 build.log; continue
        fi
        if ! only_dropped build.log; then
            grep -E "^(warning|error)" build.log; note "${name}: ${build} build has a diagnostic"
        fi
        rm -rf run && mkdir run
        if [ "${name}" = "io_errors" ]; then
            (cd run && printf 'first\n\nlast without newline' | "../${name}_${build}" linux) > out.txt 2>&1 || note "${name}: ${build} exits non-zero"
        else
            (cd run && "../${name}_${build}") > out.txt 2>&1 || note "${name}: ${build} exits non-zero"
        fi
        if ! diff -u "${SRC}/accept/${name}.expected" out.txt > diff.txt; then
            note "${name}: ${build} output differs"; head -40 diff.txt
        fi
    done
    if [ "${have_valgrind}" = "1" ] && [ -x "${WORK}/${name}_debug" ]; then
        rm -rf run && mkdir run
        if [ "${name}" = "io_errors" ]; then
            (cd run && printf 'first\n' | valgrind --quiet --error-exitcode=97 --leak-check=full \
                "../${name}_debug" linux) > vg.txt 2>&1 || { note "${name}: valgrind"; tail -30 vg.txt; }
        else
            (cd run && valgrind --quiet --error-exitcode=97 --leak-check=full "../${name}_debug") > vg.txt 2>&1 \
                || { note "${name}: valgrind"; tail -30 vg.txt; }
        fi
    fi
done

for file in "${SRC}"/reject/*.iron; do
    name="$(basename "${file}" .iron)"
    want="$(head -1 "${file}" | sed -n 's/^-- expect: \(E[0-9]*\)$/\1/p')"
    if [ -z "${want}" ]; then note "reject/${name}: no '-- expect: E0NNN' first line"; continue; fi
    for mode in "--borrow-check=off" "--borrow-check=strict"; do
        if "${IRONC}" check ${mode} "${file}" > check.log 2>&1; then
            note "reject/${name}: accepted ${mode}"; continue
        fi
        got="$(grep -o '^error\[E[0-9]*\]' check.log | sort -u | tr -d '\n')"
        if [ "${got}" != "error[${want}]" ]; then
            note "reject/${name}: wanted ${want} alone, got ${got} ${mode}"; head -12 check.log
        fi
    done
done

# expect() on an Err stops the program: the message, a non-zero status,
# and nothing after it runs.
cat > stop.iron <<'IRON'
func number(text: String) -> Int {
    return text.to_int().expect("the quantity is a number")
}

func save(ok: Bool) -> Result[Void, String] {
    if ok { return Result.Ok() }
    return Result.Err("disk")
}

func main(args: [String]) {
    println("{number("12")}")
    save(true).expect("saved")
    if args.len() > 0 {
        save(false).expect("the order log is saved")
    }
    println("{number("12 lots")}")
    println("not reached")
}
IRON
# The same where expect() moves the value out of the call's own Result
# (#2245): the value of an Ok is used, and an Err stops the program
# before anything is dropped twice or read.
cat > stop_moved.iron <<'IRON'
nocopy object Lease {
    var id: Int
    init(id: Int) { self.id = id }
    drop { println("released {self.id}") }
}

func lease(id: Int) -> Result[Lease, String] {
    if id > 0 { return Result.Ok(Lease(id)) }
    return Result.Err("no lease")
}

func rows(ok: Bool) -> Result[[String], String] {
    if ok { return Result.Ok(["a" + "b"]) }
    return Result.Err("no rows")
}

func main(args: [String]) {
    val l = lease(7).expect("the first lease")
    println("{l.id} {rows(true).expect("rows").len()}")
    if args.len() > 0 {
        val none = rows(false).expect("the rows are read")
        println("not reached {none.len()}")
    }
    val missing = lease(0).expect("the second lease is granted")
    println("not reached {missing.id}")
}
IRON
if "${IRONC}" build stop_moved.iron -o "${WORK}/stop_moved" > build.log 2>&1; then
    rc=0; bash -c "./stop_moved > stop.out 2>&1" 2> /dev/null || rc=$?
    if [ "${rc}" = "0" ] || ! grep -q "the second lease is granted" stop.out || grep -q "not reached" stop.out \
        || [ "$(head -1 stop.out)" != "7 1" ]; then
        note "moving expect on Err: status ${rc}"; cat stop.out
    fi
    rc=0; bash -c "./stop_moved list > stop.out 2>&1" 2> /dev/null || rc=$?
    if [ "${rc}" = "0" ] || ! grep -q "the rows are read" stop.out || grep -q "not reached" stop.out; then
        note "moving expect on a list Result that is Err: status ${rc}"; cat stop.out
    fi
else
    note "stop_moved.iron does not build"; head -20 build.log
fi
if "${IRONC}" build stop.iron -o "${WORK}/stop" > build.log 2>&1; then
    rc=0; bash -c "./stop > stop.out 2>&1" 2> /dev/null || rc=$?
    if [ "${rc}" = "0" ] || ! grep -q "the quantity is a number" stop.out || grep -q "not reached" stop.out \
        || [ "$(head -1 stop.out)" != "12" ]; then
        note "expect on Err: status ${rc}"; cat stop.out
    fi
    rc=0; bash -c "./stop void > stop.out 2>&1" 2> /dev/null || rc=$?
    if [ "${rc}" = "0" ] || ! grep -q "the order log is saved" stop.out || grep -q "not reached" stop.out; then
        note "expect on a Result[Void, E] that is Err: status ${rc}"; cat stop.out
    fi
else
    note "stop.iron does not build"; head -20 build.log
fi

if [ "${fail}" != "0" ]; then exit 1; fi
echo "result_convention OK"
