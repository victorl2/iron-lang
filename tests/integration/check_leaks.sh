#!/usr/bin/env bash
# `ironc check --borrow-check=strict` exits with nothing left allocated
# (#1466): the structural rule's method index and effect table, the
# prelude's file registry and the lexer's file markers were held until the
# process ended, and in the language server until the thread's next check.
# Registered for Linux AddressSanitizer builds only, where LeakSanitizer
# reports what is still allocated when ironc exits; with any other ironc it
# checks nothing. A program of the list that leaks fails the test, and so
# does one whose verdict changes.
#
# Usage: check_leaks.sh <ironc> <repo>
set -uo pipefail
IRONC="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
REPO="$(cd "$2" && pwd)"
cd "$REPO"

# The program and the exit status of the check itself.
programs=(
    "tests/integration/borrow_accept/map_drop_sibling.iron 0"
    "tests/integration/borrow_accept/shared_holder_places.iron 0"
    "tests/integration/borrow_accept/map_drop_entries.iron 0"
    "tests/integration/borrow_accept/rc_local_handles.iron 0"
    "tests/integration/v4/regressions/ptr_shared_in_list_released.iron 1"
)

# A leak exits with 97, which no verdict does.
export ASAN_OPTIONS="detect_leaks=1:exitcode=97"
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
failed=0
for entry in "${programs[@]}"; do
    file="${entry% *}"
    want="${entry##* }"
    "$IRONC" check --borrow-check=strict "$file" >"$work/out" 2>"$work/err"
    got=$?
    if grep -q "LeakSanitizer" "$work/err"; then
        echo "FAIL: $file leaks"
        grep -E "^(Direct|Indirect) leak|^    #[0-9]+ .* in (iron|prelude|program_methods|start_call|add_|index_)|^SUMMARY" \
            "$work/err" | head -40
        failed=1
    elif [ "$got" != "$want" ]; then
        echo "FAIL: $file exits with $got, want $want"
        head -20 "$work/err"
        failed=1
    fi
done
[ "$failed" = 0 ] || exit 1
echo "check_leaks OK (${#programs[@]} programs)"
