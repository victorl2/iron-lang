#!/usr/bin/env bash
# Command line and manifest rules found by tests/fuzz/cli_fuzz.py
# (#564, #565, #566).
# Usage: cli_strict_args_smoke.sh IRON_BIN [file-flags|compiler|package|manifest]
set -uo pipefail
IRON="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
IRONC="$(dirname "${IRON}")/ironc"
export PATH="$(dirname "${IRON}"):${PATH}"
FIXTURES="$(cd "$(dirname "$0")" && pwd)"
WORK="$(mktemp -d -t iron-cli-strict-XXXXXX)"
trap 'rm -rf "${WORK}"' EXIT
fail() { echo "FAIL: $*"; exit 1; }
# expect_fail <regex> cmd...: the command fails and its output matches
expect_fail() {
    local re=$1; shift
    local out
    if out="$("$@" 2>&1)"; then fail "succeeded: $*"; fi
    grep -qE -- "${re}" <<< "${out}" || { echo "${out}"; fail "no '${re}' from: $*"; }
}
cd "${WORK}"
printf 'func main() {\n    println("ok")\n}\n' > ok.iron
printf 'test "a" {\n    assert(1 == 2)\n}\ntest "-dash" {\n    assert(true)\n}\n' > t.iron
mkdir adir

setup_package() {
    mkdir -p pkg/src && cd pkg || fail "creating test package"
    printf '[package]\nname = "pkg"\nversion = "0.1.0"\n' > iron.toml
    cp ../ok.iron src/main.iron && cp ../t.iron src/t.iron
}

check_file_flags() {
    for tool in "${IRONC}" "${IRON}"; do
        "${tool}" build --simd=baseline --target-cpu=native ok.iron -o "${WORK}/simd-file" >/dev/null 2>&1 || fail "joined vector flags for ${tool}"
        [ "$("${tool}" run --simd baseline --target-cpu native ok.iron)" = ok ] || fail "separate vector flags for ${tool}"
        expect_fail 'requires a value' "${tool}" build ok.iron --simd
        expect_fail 'requires a value' "${tool}" run ok.iron --target-cpu --
    done
    # The copies of a multiversion function build for a whole program of any
    # processor, those the runtime brings (HTTP, JSON) included (#1991).
    cp "$FIXTURES/v4/regressions/simd_dispatch.iron" dispatch.iron
    [ "$("${IRONC}" run --target-cpu=native dispatch.iron)" = "$("${IRONC}" run dispatch.iron)" ] || fail "dispatch with --target-cpu=native"
    if [ "$(uname -m)" = x86_64 ]; then
        for cpu in x86-64 x86-64-v2 x86-64-v3 x86-64-v4; do
            "${IRONC}" build --target-cpu=$cpu dispatch.iron -o "${WORK}/dispatch-file" 2>&1 || fail "build --target-cpu=$cpu"
        done
    fi
}

check_compiler() {
    expect_fail "unexpected argument 'b.iron'" "${IRONC}" build ok.iron b.iron
    expect_fail "unexpected argument 'x'" "${IRONC}" check ok.iron x
    expect_fail "after --" "${IRONC}" run ok.iron x
    expect_fail "is a directory" "${IRONC}" build adir
    expect_fail "is a directory" "${IRONC}" check adir
    expect_fail "standard input" "${IRONC}" build -
    expect_fail "unknown flag '-o' for command 'fmt'" "${IRONC}" fmt -o x ok.iron
    "${IRONC}" fmt --check ok.iron >/dev/null 2>&1 || fail "ironc fmt --check ok.iron"
    "${IRONC}" fmt ok.iron --check >/dev/null 2>&1 || fail "ironc fmt ok.iron --check"
    out="$("${IRONC}" bogus 2>&1)"; grep -q "Subcommands" <<< "${out}" && fail "ironc bogus printed the whole help"
    out="$("${IRONC}" test t.iron 2>&1)"; grep -q "assertion failed: t.iron:2" <<< "${out}" || { echo "${out}"; fail "assert location"; }
    out="$("${IRONC}" test t.iron -- -dash 2>&1)"; grep -q "1 passed, 0 failed, 1 filtered out" <<< "${out}" || { echo "${out}"; fail "ironc test -- filter"; }
}

check_package() {
    setup_package
    expect_fail "unexpected argument 'foo'" "${IRON}" build foo
    expect_fail "after --" "${IRON}" run foo
    expect_fail "unexpected argument 'foo'" "${IRON}" check foo
    expect_fail "unknown target" "${IRON}" build --target=../escape
    [ -e ../escape ] && fail "--target=../escape made a directory"
    "${IRON}" build -o "${WORK}/custom bin" --no-optimize --debug-build --force-comptime >/dev/null 2>&1 || fail "documented flags"
    [ "$("${WORK}/custom bin")" = ok ] || fail "-o in a package"
    expect_fail 'invalid SIMD mode' "${IRON}" build --simd bad-mode
    expect_fail 'target CPU' "${IRON}" run --target-cpu bad-cpu
    expect_fail 'requires a value' "${IRON}" build --simd
    out="$("${IRON}" build --target native --target-cpu native --simd off --report-bounds-checks 2>&1)" || { echo "${out}"; fail "build --report-bounds-checks"; }
    grep -q "bounds check" <<< "${out}" || { echo "${out}"; fail "build did not forward --report-bounds-checks"; }
    out="$("${IRON}" run --target-cpu=native --simd=baseline --report-bounds-checks -- program-argument.iron 2>&1)" || { echo "${out}"; fail "run --report-bounds-checks"; }
    grep -q "bounds check" <<< "${out}" || { echo "${out}"; fail "run did not forward --report-bounds-checks"; }
    grep -qx 'ok' <<< "${out}" || { echo "${out}"; fail "joined package vector flags"; }
    (
        cp -R "$FIXTURES/package_adapter" "$WORK/link pkg" && cd "$WORK/link pkg" &&
        cc -c answer.c -o answer.o && ar rcs libanswer.a answer.o &&
        "${IRON}" build "-L$PWD" -lanswer && ./target/adapterclient &&
        "${IRON}" run "-L$PWD" -lanswer -- -lprogram
    ) || fail "link C adapter into package"
    out="$("${IRON}" test -- -dash 2>&1)"; grep -q "1 passed, 0 failed, 1 filtered out" <<< "${out}" || { echo "${out}"; fail "iron test -- filter"; }
}

check_manifest() {
    setup_package
    printf '[package]\nname = "a"b"\nversion = "0.1.0"\n' > iron.toml
    expect_fail "unexpected text after the closing quote" "${IRON}" build
    printf '[package]\nname = "abc\nversion = "0.1.0"\n' > iron.toml
    expect_fail "unterminated string" "${IRON}" check
    printf '[package]\nname = "../../evil"\nversion = "0.1.0"\n' > iron.toml
    expect_fail "invalid package name" "${IRON}" build
    printf '[package]\nname = "pkg"\nversion = "0.1.0"\ntype = "binary"\n' > iron.toml
    expect_fail "invalid package type" "${IRON}" build
    printf '[package]\nname = "q\\"x # not a comment"\nversion = "0.1.0"\n' > iron.toml
    expect_fail "invalid package name" "${IRON}" build
    mkdir -p '../qu"ote' && cd '../qu"ote' && "${IRON}" init >/dev/null 2>&1 || fail "iron init in qu\"ote"
    grep -q '^name = "qu_ote"' iron.toml || { cat iron.toml; fail "iron init name from a quoted directory"; }
    "${IRON}" build >/dev/null 2>&1 || fail "build after iron init in qu\"ote"
}

phases=(file-flags compiler package manifest)
if [ "$#" -gt 1 ]; then phases=("$2"); fi
for phase in "${phases[@]}"; do
    start=$SECONDS
    echo "Starting CLI assertions for $phase"
    case "$phase" in
        file-flags) (check_file_flags) || exit 1 ;;
        compiler) (check_compiler) || exit 1 ;;
        package) (check_package) || exit 1 ;;
        manifest) (check_manifest) || exit 1 ;;
        *) fail "unknown phase $phase" ;;
    esac
    echo "Finished $phase in $((SECONDS - start))s"
done
echo "cli_strict_args_smoke OK"
