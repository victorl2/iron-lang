#!/usr/bin/env bash
# Skipping a test whose inputs are unchanged since it last passed (#1560):
# the build key of `ironc build` (src/cli/cc_cache.h, "Build key") and the
# runners' use of it (tests/support/result_cache.sh), through the real
# compiler and the real fixture runner.
#
# Part 1, the key: the same build gives the same key whatever the output is
# called and wherever it is built; a changed program, runtime source,
# runtime header, flag or toolchain gives another; a build whose key has a
# recorded pass stops before compiling and linking, and any of those
# changes makes it link again.
#
# Part 2, the runner: an unchanged tree reruns with every eligible fixture
# skipped and counted as UNCHANGED, never as PASS; a failure is never
# recorded; a changed expected output, fixture, runtime or flag runs the
# affected fixtures again; a fixture that uses a clock, a thread or the
# like always runs; IRON_TEST_NO_RESULT_CACHE=1 runs everything.
#
# Usage: result_cache_smoke.sh IRONC_BIN SOURCE_DIR
set -euo pipefail
IRONC="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
SRC_DIR="$(cd "$2" && pwd)"
SANDBOX="$(mktemp -d)"
trap '[ -n "${KEEP_SANDBOX:-}" ] || rm -rf "${SANDBOX}"' EXIT
cd "${SANDBOX}"
export IRON_CACHE_DIR="${SANDBOX}/cache"
unset IRON_NO_C_CACHE IRON_CFLAGS IRON_CC_FLAGS IRON_TEST_NO_RESULT_CACHE IRON_TEST_RESULT_DIR \
      IRON_TEST_BUILD_FLAGS IRON_RC_STATE IRON_RC_HOST IRON_BUILD_KEY_FILE IRON_BUILD_KEY_DIR \
      IRON_TEST_SHARD IRON_TEST_SAMPLE IRON_TEST_SAMPLE_PINS IRON_TEST_SKIP_IMPORTS
# A copy of the library, so its files can be edited.
mkdir lib
cp -R "${SRC_DIR}/src/." lib/
export IRON_LIB_DIR="${SANDBOX}/lib"

fail() { echo "FAIL: $*" >&2; exit 1; }

# ── Part 1: the build key ────────────────────────────────────────────────
cat > hello.iron <<'IRON'
func main() {
    val xs = [3, 1, 2]
    var total = 0
    for x in xs {
        total += x
    }
    println("hello {total}")
}
IRON
WANT="hello 6"
# Always by the same name: the generated C names the source as it was given.
HELLO="${SANDBOX}/hello.iron"
KEYS="${SANDBOX}/keys"
mkdir "${KEYS}" out

# key <label> [env...] -- [ironc build arguments...]: builds, and leaves the
# key in KEY and "linked" or "unlinked" in LINK.
key() {
    local label=$1; shift
    local envs=()
    while [ "$1" != "--" ]; do envs+=("$1"); shift; done
    shift
    rm -f out/prog "${SANDBOX}/key.txt"
    # A file changed within 20 ms of a compilation may not be what clang
    # read, and gives no key (iron_cc_unchanged_since). The copy of the
    # library and the edits can be that fresh: the next build is later.
    local try
    for try in 1 2 3 4 5; do
        if ! env ${envs[@]+"${envs[@]}"} IRON_BUILD_KEY_FILE="${SANDBOX}/key.txt" \
                IRON_BUILD_KEY_DIR="${KEYS}" "${IRONC}" build "$@" -o out/prog \
                >"${SANDBOX}/out.log" 2>"${SANDBOX}/err.log"; then
            cat "${SANDBOX}/err.log" >&2
            fail "${label}: build failed"
        fi
        [ -s "${SANDBOX}/key.txt" ] && break
    done
    [ -s "${SANDBOX}/key.txt" ] || fail "${label}: the build gave no key"
    read -r KEY LINK < "${SANDBOX}/key.txt" || true
    LINK=${LINK:-linked}
    [[ "${KEY}" =~ ^[0-9a-f]{32}$ ]] || fail "${label}: malformed key: $(cat "${SANDBOX}/key.txt")"
    if [ "${LINK}" = unlinked ]; then
        [ ! -e out/prog ] || fail "${label}: an unlinked build left a binary"
    else
        [ "$(out/prog)" = "${WANT}" ] || fail "${label}: wrong output"
    fi
    echo "${label}: ${KEY} ${LINK}"
}
differs() { [ "${KEY}" != "$2" ] || fail "$1 must change the key"; }
same() { [ "${KEY}" = "$2" ] || fail "$1 must not change the key (${KEY} != $2)"; }
linked() { [ "${LINK}" = linked ] || fail "$1 must compile and link"; }

key first -- "${HELLO}"
base=${KEY}; linked "the first build"
key again -- "${HELLO}"
same "an identical build" "${base}"; linked "a build with no recorded pass"

# Where the binary goes and where the build runs are not in the key.
rm -f "${SANDBOX}/key.txt"
(mkdir elsewhere && cd elsewhere &&
    IRON_BUILD_KEY_FILE="${SANDBOX}/key.txt" IRON_BUILD_KEY_DIR="${KEYS}" \
    "${IRONC}" build "${SANDBOX}/hello.iron" -o other_name >/dev/null 2>&1) || fail "build elsewhere"
read -r KEY _ < "${SANDBOX}/key.txt" || true
same "another output name and directory" "${base}"

# A recorded pass stops the build before compiling and linking.
: > "${KEYS}/${base}.pass"
key recorded -- "${HELLO}"
same "a recorded pass" "${base}"
[ "${LINK}" = unlinked ] || fail "a build with a recorded pass must not link"
# `iron run` and `iron test` need the binary whatever is recorded.
run_out=$(IRON_BUILD_KEY_FILE="${SANDBOX}/key.txt" IRON_BUILD_KEY_DIR="${KEYS}" "${IRONC}" run "${HELLO}" 2>/dev/null)
[ "${run_out}" = "hello 6" ] || fail "run with a recorded pass: ${run_out}"

# Each thing a binary is made from changes the key, and the build links.
# (--release alone does not: the C compiler gets the same flags, #3446.)
key target-cpu -- --target-cpu=native "${HELLO}"
differs "--target-cpu" "${base}"; linked "--target-cpu"
key cflags IRON_CFLAGS=-DIRON_RESULT_CACHE_SMOKE=1 -- "${HELLO}"
differs "IRON_CFLAGS" "${base}"; linked "IRON_CFLAGS"

# A file a flag names is in the key by content.
echo "fun:no_function_has_this_name" > ignore.txt
key flag-file IRON_CFLAGS="-fsanitize-ignorelist=${SANDBOX}/ignore.txt" -- "${HELLO}"
flag_file=${KEY}
differs "a flag naming a file" "${base}"
echo "fun:nor_this_one" >> ignore.txt
key flag-file-changed IRON_CFLAGS="-fsanitize-ignorelist=${SANDBOX}/ignore.txt" -- "${HELLO}"
differs "a changed file named by a flag" "${flag_file}"; linked "a changed file named by a flag"

echo "/* changed */" >> lib/runtime/iron_fmt.c
key runtime-source -- "${HELLO}"
differs "a changed runtime source" "${base}"; linked "a changed runtime source"
after_source=${KEY}
echo "/* changed */" >> lib/runtime/iron_runtime.h
key runtime-header -- "${HELLO}"
differs "a changed runtime header" "${base}"; differs "a changed runtime header" "${after_source}"
linked "a changed runtime header"
after_header=${KEY}
: > "${KEYS}/${after_header}.pass"
key runtime-recorded -- "${HELLO}"
same "the library as it now is" "${after_header}"
[ "${LINK}" = unlinked ] || fail "the pass recorded for the changed library must be found"

# The toolchain: the same compiler under another path is another compiler.
real_tc=$("${IRONC}" toolchain path)
mkdir tc
for entry in "${real_tc}"/*; do ln -s "${entry}" "tc/$(basename "${entry}")"; done
key toolchain IRON_TOOLCHAIN="${SANDBOX}/tc" -- "${HELLO}"
differs "another toolchain" "${after_header}"; linked "another toolchain"

# The generated C: the same source text, lowered differently.
key no-optimize -- --no-optimize "${HELLO}"
differs "--no-optimize" "${after_header}"; linked "--no-optimize"
cp hello.iron hello.saved
sed 's/hello {total}/hullo {total}/' hello.saved > hello.iron
WANT="hullo 6"
key program-changed -- "${HELLO}"
differs "a changed program" "${after_header}"; linked "a changed program"
cp hello.saved hello.iron
WANT="hello 6"
key program-restored -- "${HELLO}"
same "the restored program" "${after_header}"
[ "${LINK}" = unlinked ] || fail "the restored program has a recorded pass"

# Without the object cache nothing says what the compilations read: no key.
rm -f "${SANDBOX}/key.txt" out/prog
IRON_NO_C_CACHE=1 IRON_BUILD_KEY_FILE="${SANDBOX}/key.txt" IRON_BUILD_KEY_DIR="${KEYS}" \
    "${IRONC}" build "${HELLO}" -o out/prog >/dev/null 2>&1 || fail "build without the object cache"
[ ! -e "${SANDBOX}/key.txt" ] || fail "a build without the object cache must give no key"
[ "$(out/prog)" = "hello 6" ] || fail "a build without the object cache must link"
# A key file left by an earlier build never survives a build with no key.
echo "${after_header} unlinked" > "${SANDBOX}/key.txt"
IRON_NO_C_CACHE=1 IRON_BUILD_KEY_FILE="${SANDBOX}/key.txt" IRON_BUILD_KEY_DIR="${KEYS}" \
    "${IRONC}" build "${HELLO}" -o out/prog >/dev/null 2>&1 || fail "build without the object cache"
[ ! -e "${SANDBOX}/key.txt" ] || fail "a stale key file survived a build without the object cache"
echo "${after_header} unlinked" > "${SANDBOX}/key.txt"
IRON_BUILD_KEY_FILE="${SANDBOX}/key.txt" IRON_BUILD_KEY_DIR="${KEYS}" \
    "${IRONC}" build --debug "${HELLO}" -o out/prog >/dev/null 2>&1 || fail "debug build with a key file"
[ ! -e "${SANDBOX}/key.txt" ] || fail "a stale key file survived a build that has no key"

# ── Part 2: the fixture runner ───────────────────────────────────────────
T="${SANDBOX}/tree/tests"
mkdir -p "${T}/support" "${T}/algorithms"
cp "${SRC_DIR}/tests/run_tests.sh" "${SRC_DIR}/tests/current_phase.txt" "${T}/"
cp "${SRC_DIR}/tests/support/result_cache.sh" "${SRC_DIR}/tests/support/borrow_mode.sh" "${T}/support/"
mkdir -p "${T}/integration"
cp -R "${SRC_DIR}/tests/integration/borrow_corpora" "${T}/integration/"
for n in one two three; do
    printf 'func main() {\n    println("%s")\n}\n' "${n}" > "${T}/algorithms/${n}.iron"
    echo "${n}" > "${T}/algorithms/${n}.expected"
done
# Not eligible: its result may depend on more than its binary.
printf 'func now() -> Int {\n    return 4\n}\nfunc main() {\n    println("{now()}")\n}\n' > "${T}/algorithms/clock.iron"
echo 4 > "${T}/algorithms/clock.expected"

# suite <label> <want-exit> [env...]: runs the four fixtures and leaves the
# counts in PASS, FAILED, UNCHANGED.
suite() {
    local label=$1 want=$2 rc=0; shift 2
    env "$@" IRON_TEST_JOBS=2 "${T}/run_tests.sh" algorithms "${IRONC}" \
        > "${SANDBOX}/suite.log" 2>&1 || rc=$?
    [ "${rc}" = "${want}" ] || { cat "${SANDBOX}/suite.log" >&2; fail "${label}: exit ${rc}, want ${want}"; }
    local line
    line=$(grep -E '^PASS=[0-9]+ FAIL=[0-9]+ XFAIL=[0-9]+ TOTAL=4$' "${SANDBOX}/suite.log") ||
        { cat "${SANDBOX}/suite.log" >&2; fail "${label}: no summary of four fixtures"; }
    PASS=$(sed -E 's/^PASS=([0-9]+) .*/\1/' <<< "${line}")
    FAILED=$(sed -E 's/.* FAIL=([0-9]+) .*/\1/' <<< "${line}")
    UNCHANGED=$(sed -nE 's/^UNCHANGED=([0-9]+) .*/\1/p' "${SANDBOX}/suite.log")
    UNCHANGED=${UNCHANGED:-0}
    echo "${label}: PASS=${PASS} FAIL=${FAILED} UNCHANGED=${UNCHANGED}"
    [ "$((PASS + FAILED + UNCHANGED))" = 4 ] || fail "${label}: a fixture is counted twice or not at all"
}
want() { [ "${PASS} ${FAILED} ${UNCHANGED}" = "$2" ] || { cat "${SANDBOX}/suite.log" >&2; fail "$1: got PASS=${PASS} FAIL=${FAILED} UNCHANGED=${UNCHANGED}, want $2"; }; }

suite first 0;                  want "the first run" "4 0 0"
suite rerun 0;                  want "an unchanged tree" "1 0 3"
grep -q '^\[RUN \] one \.\.\. \[SAME\]' "${SANDBOX}/suite.log" || fail "a skipped fixture must say so"
grep -q '^\[RUN \] clock \.\.\. \[PASS\]' "${SANDBOX}/suite.log" || fail "the clock fixture must run every time"
suite full 0 IRON_TEST_NO_RESULT_CACHE=1; want "IRON_TEST_NO_RESULT_CACHE=1" "4 0 0"
suite rerun-after-full 0;       want "the records after a full run" "1 0 3"

# The expected output: the fixture runs, fails, and is not recorded.
echo wrong > "${T}/algorithms/two.expected"
suite expected-changed 1;       want "a changed expected output" "1 1 2"
suite expected-still-wrong 1;   want "a failure (never recorded)" "1 1 2"
echo two > "${T}/algorithms/two.expected"
suite expected-restored 0;      want "the restored expected output" "1 0 3"

# The program, and so its generated C.
printf 'func main() {\n    println("th" + "ree")\n}\n' > "${T}/algorithms/three.iron"
suite program-changed 0;        want "a changed fixture" "2 0 2"
suite program-changed-rerun 0;  want "the changed fixture, recorded" "1 0 3"

# The flags.
suite flags 0 IRON_TEST_BUILD_FLAGS=--target-cpu=native;        want "other build flags" "4 0 0"
suite flags-rerun 0 IRON_TEST_BUILD_FLAGS=--target-cpu=native;  want "the same flags again" "1 0 3"
suite default-flags 0;          want "the default flags again" "1 0 3"

# The runtime: every binary changes, with the fixtures and the runner the same.
echo "/* changed again */" >> lib/runtime/iron_fmt.c
suite runtime-changed 0;        want "a changed runtime source" "4 0 0"
suite runtime-rerun 0;          want "the changed runtime, recorded" "1 0 3"

# The toolchain.
suite toolchain 0 IRON_TOOLCHAIN="${SANDBOX}/tc"; want "another toolchain" "4 0 0"

# A broken record directory costs nothing but the reuse.
suite unwritable 0 IRON_TEST_RESULT_DIR="${SANDBOX}/hello.iron/nope"; want "an unusable record directory" "4 0 0"

# ── Part 3: which programs may be skipped at all ─────────────────────────
# shellcheck source=tests/support/result_cache.sh
. "${SRC_DIR}/tests/support/result_cache.sh"
may_skip() { printf '%s\n' "$2" > probe.iron; iron_rc_deterministic probe.iron || fail "$1 must be eligible"; }
must_run() { printf '%s\n' "$2" > probe.iron; ! iron_rc_deterministic probe.iron || fail "$1 must run every time"; }
may_skip "a pure program"            'import math
func main() { println("{Math.sqrt(4.0)}") }'
must_run "a random number"           'import math
func main() { println("{Math.random_int(0, 1)}") }'
must_run "a seed"                    'func main() { Math.seed(42) }'
must_run "the clock"                 'import time
func main() { }'
must_run "the clock by name"         'func main() { val t = Time.now() }'
must_run "a task"                    'func main() { val t = spawn("w") { return 1 } }'
must_run "an import after code"      'func main() { }  import io'
must_run "crypto (system OpenSSL)"   'import crypto
func main() { }'
must_run "foreign code"              'extern func getpid() -> Int
func main() { }'
must_run "the environment"           'func main() { val e = Os.env("HOME") }'
must_run "a word in a comment"       '-- reads no file
func main() { }'

# A record that cannot be written costs nothing, in bash and in sh.
echo "0123456789abcdef0123456789abcdef" > probe.key
mkdir readonly && chmod 555 readonly
iron_rc_record "${SANDBOX}/readonly" probe.key
sh -c '. "$1"; iron_rc_record "$2" "$3"; iron_rc_record /nonexistent "$3"; echo alive' sh \
    "${SRC_DIR}/tests/support/result_cache.sh" "${SANDBOX}/readonly" probe.key | grep -q alive ||
    fail "a record that cannot be written ended the shell"
chmod 755 readonly
! iron_rc_dir "" >/dev/null 2>&1 || fail "an empty inputs digest must give no directory"
a=$(iron_rc_inputs probe text:x); b=$(VALGRIND_OPTS=--track-origins=yes iron_rc_inputs probe text:x)
[ "${a}" != "${b}" ] || fail "VALGRIND_OPTS must be part of a test's inputs"
a=$(iron_rc_digest probe text:x); b=$(IRON_CFLAGS=-O0 iron_rc_digest probe text:x)
[ "${a}" = "${b}" ] || fail "a kept program's digest must not depend on the test's environment"

echo "result_cache_smoke OK"
