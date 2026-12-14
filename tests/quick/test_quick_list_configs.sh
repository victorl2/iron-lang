#!/bin/sh
# The quick list in configurations that register fewer tests (#1789).
#
# tests/quick/tests.txt names tests that exist only in the default
# configuration: the cost tests are left out of the sanitizer builds and the
# LSP tests need the language server. Those configurations must configure
# and say which names they passed over; only the configuration quick.sh asks
# for (IRON_QUICK_STRICT=ON) treats a missing name as an error.
#
# Usage: test_quick_list_configs.sh <cmake> <source-dir>
set -u
cmake_bin=$1
src=$2
work=$(mktemp -d "${TMPDIR:-/tmp}/iron-quick-configs.XXXXXX") || exit 1
trap 'rm -rf "$work"' EXIT
fail=0

configure() { # name, then cmake options
    name=$1; shift
    "$cmake_bin" -S "$src" -B "$work/$name" -G Ninja "$@" > "$work/$name.log" 2>&1
    rc=$?
    # CMake wraps a message at a width that depends on the length of the
    # paths in it, so what a configure said is read from one line.
    tr -s ' \n' '  ' < "$work/$name.log" > "$work/$name.flat"
    return $rc
}

# 1. The sanitizer configuration of ci.yml configures and names what it left out.
if configure asan -DCMAKE_BUILD_TYPE=Debug -DIRON_ENABLE_SANITIZERS=ON; then
    grep -q "passed over: .*test_diagnostic_budget" "$work/asan.flat" || {
        echo "FAIL: the sanitizer configuration does not name the tests it passed over"; fail=1; }
else
    echo "FAIL: the sanitizer configuration does not configure"; tail -20 "$work/asan.log"; fail=1
fi

# 2. So does a build without the language server.
if configure nolsp -DIRON_BUILD_LSP=OFF; then
    grep -q "passed over: .*lsp_" "$work/nolsp.flat" || {
        echo "FAIL: the configuration without the language server does not name the tests it passed over"; fail=1; }
else
    echo "FAIL: the configuration without the language server does not configure"; tail -20 "$work/nolsp.log"; fail=1
fi

# 3. Where the subset is defined, a name that is not registered is still an error.
if configure strict -DCMAKE_BUILD_TYPE=Debug -DIRON_ENABLE_SANITIZERS=ON -DIRON_QUICK_STRICT=ON; then
    echo "FAIL: IRON_QUICK_STRICT=ON accepted a list that names unregistered tests"; fail=1
else
    grep -q "names tests that are not registered: .*test_diagnostic_budget" "$work/strict.flat" || {
        echo "FAIL: IRON_QUICK_STRICT=ON failed for another reason"; tail -20 "$work/strict.log"; fail=1; }
fi

[ "$fail" -eq 0 ] && echo "quick_list_configs OK"
exit "$fail"
