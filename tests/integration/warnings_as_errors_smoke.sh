#!/usr/bin/env bash
# A Result dropped as a statement, lost with a task or under a name that is
# never read warns (W0620, #3274), and warnings stop a build
# when the setting says so (#2078):
#
#   - W0620 is reported at each statement of the fixture that drops a
#     Result, and nowhere else;
#   - `--warnings-as-errors` makes `ironc check`, `build` and `run` fail on
#     a program with a warning (of any code), after printing the warnings as
#     warnings, and writes no binary; a program without one is untouched;
#     `--no-warnings-as-errors` given later turns it off again;
#   - `warnings_as_errors = "on"` in iron.toml does the same for `iron
#     check`, `build`, `run` and `test`, a flag on the command line replaces
#     it, and another value stops the build;
#   - a warning inside the standard library does not stop a program;
#   - the standard library drops no Result, and the trading-facing examples
#     (backtester, config_loader, http_crud, networking, trading_ui, pong)
#     have no warning.
#
# Usage: warnings_as_errors_smoke.sh IRON_BIN REPO_ROOT
set -uo pipefail
IRON="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
ROOT="$(cd "$2" && pwd)"
BIN_DIR="$(dirname "${IRON}")"
IRONC="${BIN_DIR}/ironc"
export PATH="${BIN_DIR}:${PATH}"
WORK="$(mktemp -d -t iron-warnings-as-errors-XXXXXX)"
trap 'rm -rf "${WORK}"' EXIT
fail() { echo "FAIL: $*"; exit 1; }
SUMMARY='^error: [0-9]+ warnings? treated as (an error|errors) \(--warnings-as-errors'
# stops RE CMD...: the command fails and its output matches RE.
stops() {
    local re=$1; shift
    if out="$("$@" 2>&1)"; then echo "${out}"; fail "succeeded: $*"; fi
    grep -qE -- "${re}" <<< "${out}" || { echo "${out}"; fail "no '${re}' from: $*"; }
}
# passes CMD...: the command succeeds; its output is in ${out}.
passes() {
    out="$("$@" 2>&1)" || { echo "${out}"; fail "failed: $*"; }
}
cd "${WORK}"

# 1. Where W0620 is reported.
FIX="${ROOT}/tests/integration/diagnostics/result_discarded.iron"
passes "${IRONC}" check "${FIX}"
got="$(grep -A1 '^warning\[W0620\]' <<< "${out}" | sed -n 's/^ *--> .*:\([0-9]*:[0-9]*\)$/\1/p' | tr '\n' ' ')"
want="25:5 26:5 27:5 29:5 30:5 31:11 32:19 32:35 33:19 34:25 35:26 38:25 39:28 76:5 "
[ "${got}" = "${want}" ] || { echo "${out}"; fail "W0620 at '${got}', wanted '${want}'"; }
[ "$(grep -c '^warning' <<< "${out}")" = 14 ] || fail "the fixture has a warning that is not W0620"

# 2. The flag of ironc.
cat > drops.iron <<'IRON'
func risky() -> Result[Int, String] { return Result.Err("lost") }
func main() {
    risky()
    println("ran")
}
IRON
cat > narrow.iron <<'IRON'
func main() {
    val big = 300
    val small = Int8(big)
    println("{small}")
}
IRON
cat > clean.iron <<'IRON'
func risky() -> Result[Int, String] { return Result.Err("lost") }
func main() {
    val _ = risky()
    val _ = risky()
    println("ran")
}
IRON
passes "${IRONC}" check drops.iron
grep -q '^warning\[W0620\]' <<< "${out}" || fail "check without the flag: no W0620"
passes "${IRONC}" run drops.iron
grep -q '^ran$' <<< "${out}" || fail "run without the flag: the program did not run"
for cmd in check build run; do
    rm -f drops
    stops "${SUMMARY}" "${IRONC}" "${cmd}" --warnings-as-errors drops.iron
    grep -q '^warning\[W0620\]' <<< "${out}" || fail "${cmd}: the warning is not printed as a warning"
    grep -q '^error: 1 warning treated as an error' <<< "${out}" || fail "${cmd}: wrong count"
    if grep -q '^ran$' <<< "${out}"; then fail "${cmd}: the program ran"; fi
    [ ! -e drops ] || fail "${cmd}: a binary was written"
done
# A task that nothing awaits and a name that is never read count too (#3274).
cat > unread.iron <<'IRON'
func risky() -> Result[Int, String] { return Result.Err("lost") }
func main() {
    spawn("lost") { return risky() }
    val unread = risky()
    val _ = spawn("on purpose") { return risky() }
}
IRON
stops "${SUMMARY}" "${IRONC}" check --warnings-as-errors unread.iron
grep -q '^error: 2 warnings treated as errors' <<< "${out}" || { echo "${out}"; fail "unread.iron: wrong count"; }
# Every warning, not only W0620.
stops "${SUMMARY}" "${IRONC}" check --warnings-as-errors narrow.iron
grep -q '^warning\[W0601\]' <<< "${out}" || fail "narrow.iron: no W0601"
stops "${SUMMARY}" "${IRONC}" build --warnings-as-errors narrow.iron
# The last flag wins.
passes "${IRONC}" check --warnings-as-errors --no-warnings-as-errors drops.iron
stops "${SUMMARY}" "${IRONC}" check --no-warnings-as-errors --warnings-as-errors drops.iron
# A program without a warning is untouched, and an error stays an error.
passes "${IRONC}" check --warnings-as-errors clean.iron
[ -z "${out}" ] || { echo "${out}"; fail "clean.iron reports"; }
passes "${IRONC}" run --warnings-as-errors clean.iron
grep -q '^ran$' <<< "${out}" || fail "clean.iron did not run"
printf 'func main() {\n    val x: Int = "text"\n}\n' > wrong.iron
if out="$("${IRONC}" check --warnings-as-errors wrong.iron 2>&1)"; then fail "wrong.iron accepted"; fi
if grep -qE "${SUMMARY}" <<< "${out}"; then fail "wrong.iron: an error is counted as a warning"; fi
# --format=json: the diagnostic stays a warning, and the run says it failed.
if json="$("${IRONC}" check --format=json --warnings-as-errors drops.iron 2>/dev/null)"; then
    fail "check --format=json --warnings-as-errors succeeded"
fi
grep -q '"success": false, "errors": 0, "warnings": 1' <<< "${json}" || fail "json: the warning is not counted as a warning"

# 3. The manifest key, through iron.
mkdir -p pkg/src pkg/tests && cd pkg
manifest() { printf '[package]\nname = "pkg"\nversion = "0.1.0"\n%s\n' "$1" > iron.toml; }
cp ../drops.iron src/main.iron
manifest ''
passes "${IRON}" check
passes "${IRON}" build
manifest 'warnings_as_errors = "off"'
passes "${IRON}" build
stops "${SUMMARY}" "${IRON}" build --warnings-as-errors
stops "${SUMMARY}" "${IRON}" check --warnings-as-errors
manifest 'warnings_as_errors = "on"'
rm -rf target
for cmd in check build run; do
    stops "${SUMMARY}" "${IRON}" "${cmd}"
    if grep -q '^ran$' <<< "${out}"; then fail "iron ${cmd}: the program ran"; fi
done
[ ! -e target/pkg ] || fail "iron build wrote a binary"
passes "${IRON}" check --no-warnings-as-errors
passes "${IRON}" run --no-warnings-as-errors
grep -q '^ran$' <<< "${out}" || fail "iron run --no-warnings-as-errors did not run"
for bad in '"yes"' 'true' '""' '"On"'; do
    manifest "warnings_as_errors = ${bad}"
    stops 'warnings_as_errors must be "off" or "on"' "${IRON}" build
done
# Tests of the package follow it too.
manifest 'warnings_as_errors = "on"'
cp ../clean.iron src/main.iron
passes "${IRON}" build
printf 'func risky2() -> Result[Int, String] { return Result.Ok(1) }\ntest "drops" {\n    risky2()\n}\n' > tests/test_drops.iron
stops "${SUMMARY}" "${IRON}" test
passes "${IRON}" test --no-warnings-as-errors
cd ..

# 4. A warning inside the standard library is printed and stops nothing.
mkdir -p lib && cp -R "${ROOT}/src/stdlib" lib/stdlib
printf '\nfunc __warns_2078() {\n    IO.write_file("a", "b")\n}\n' >> lib/stdlib/io.iron
printf 'import io\nfunc main() {\n    println("{IO.file_exists("/")}")\n}\n' > uses_io.iron
out="$(IRON_LIB_DIR="${WORK}/lib" "${IRONC}" check --report-borrow --warnings-as-errors uses_io.iron 2>&1)" \
    || { echo "${out}" | tail -5; fail "a warning in the standard library stopped the program"; }
grep -q '^warning\[W0620\]' <<< "${out}" || fail "the warning in the standard library is not reported"

# 5. The standard library drops no Result: the whole of every module is
# analyzed (--report-borrow), not only what the program reaches.
{
    for f in "${ROOT}"/src/stdlib/*.iron; do
        m="$(basename "${f}" .iron)"
        case "${m}" in ml_*|image_*|concurrency|float_text|result|tls|time_zones|sqlite_sql|regex_*) continue ;; esac
        echo "import ${m}"
    done
    echo 'func main() { }'
} > all.iron
out="$("${IRONC}" check --report-borrow all.iron 2>&1)" || { grep -A4 '^error' <<< "${out}" | head -20; fail "all.iron"; }
if grep -A3 '^warning\[W0620\]' <<< "${out}"; then fail "the standard library drops a Result"; fi

# 6. The trading-facing examples build under the setting. The two raylib
# ones convert to Int32 for every call: constants as they are, values that
# change through a function that checks the range (#2120).
for f in backtester/backtester config_loader/config_loader http_crud/server http_crud/client \
         http_crud/client_verify networking/file_operations networking/http_keep_alive \
         networking/https_client networking/https_server networking/rest_server \
         networking/websocket_client networking/websocket_echo_secure_server \
         networking/websocket_echo_server trading_ui/trading_ui pong/pong; do
    passes "${IRONC}" check --warnings-as-errors "${ROOT}/examples/${f}.iron"
    [ -z "${out}" ] || { echo "${out}"; fail "examples/${f}.iron reports"; }
done

echo "warnings_as_errors_smoke OK"
