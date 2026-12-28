#!/usr/bin/env bash
# `ironc check --borrow-check=strict` and `ironc build` exit with nothing
# left allocated.
# What was held until the process ended, and in the language server until
# the thread's next check: the structural rule's method index and effect
# table, the prelude's file registry and the lexer's file markers (#1466).
# What was lost at each send of a pointer the loan rule asked about: the
# thread rule's table of where locals are declared (#1526, #1639). What the
# analysis held per thread, past its arena, until the thread's next one:
# the generic instance table and the interface nocopy cache (#1526).
# What the structural rule keeps per thread while it reads a body: what a
# parameter of a lambda stands for, the views a name may be, and the answers
# of the view check, which a question asked inside another one lost.
# What a build held until the process ended (#1642): the prelude's registry,
# the operand arrays of HIR nodes and of instructions a pass took out of
# their block, and the C emitter's tables of what it has written.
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
    "tests/integration/borrow_accept/review_thread_near_misses.iron 0"
    "tests/integration/borrow_accept/stdlib_summaries_near_misses.iron 0"
    "tests/integration/borrow_accept/thread_near_misses.iron 0"
    "tests/compile_fail/borrow/channel_task_local_outlives_local.iron 1"
    "tests/integration/borrow_accept/defer_reflection_branch.iron 0"
    "tests/integration/borrow_accept/interface_lent_callback.iron 0"
    "tests/integration/borrow_accept/nocopy_lent_argument.iron 0"
    "tests/integration/borrow_accept/review_structural_near_misses.iron 0"
    "tests/integration/borrow_accept/structural_call_near_misses.iron 0"
    "tests/integration/borrow_accept/structural_callee_for_shared_list.iron 0"
    "tests/integration/borrow_accept/thread_holder_near_misses.iron 0"
    "tests/integration/borrow_accept/threadsafe.iron 0"
    "tests/integration/borrow_accept/view_defer_destructured_lists.iron 0"
    "tests/integration/borrow_accept/thread_await_interface_local.iron 0"
    "tests/compile_fail/borrow/operand_view_later_element.iron 1"
    "tests/compile_fail/borrow/for_element_by_interface_view_mut_method.iron 1"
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

# The program and the exit status of the build; what is built is not run.
# The four of #1642, and one for each other thing a build kept: operands of
# instructions that inlining or keep_move took away, chains of fused
# stages, columns, channels and closures, and a program whose error is
# found by the lowering.
# The last two: values waiting for a `try`, and the check of take().
builds=(
    "tests/integration/borrow_accept/map_drop_sibling.iron 0"
    "tests/integration/borrow_accept/threadsafe.iron 0"
    "tests/integration/borrow_accept/thread_near_misses.iron 0"
    "tests/integration/borrow_accept/thread_await_interface_local.iron 0"
    "tests/integration/borrow_accept/payload_operand_near_misses.iron 0"
    "tests/integration/v3-archive/edge_single_element.iron 0"
    "tests/integration/v4/soa/containers.iron 0"
    "tests/integration/v4/regressions/channel_interface_element.iron 0"
    "tests/integration/v4/regressions/closure_capture_paths.iron 0"
    "tests/integration/try_position/slice_before_try.iron 1"
    "tests/integration/v4/try/try_positions.iron 0"
    "tests/compile_fail/take_in_defer.iron 1"
)
for entry in "${builds[@]}"; do
    file="${entry% *}"
    want="${entry##* }"
    "$IRONC" build "$file" -o "$work/bin" >"$work/out" 2>"$work/err"
    got=$?
    if grep -q "LeakSanitizer" "$work/err"; then
        echo "FAIL: build of $file leaks"
        grep -E "^(Direct|Indirect) leak|^    #[0-9]+ .* in (iron|emit|lower|prelude|build)|^SUMMARY" \
            "$work/err" | head -40
        failed=1
    elif [ "$got" != "$want" ]; then
        echo "FAIL: build of $file exits with $got, expected $want"
        head -20 "$work/err"
        failed=1
    fi
done
[ "$failed" = 0 ] || exit 1
echo "check_leaks OK (${#programs[@]} programs checked, ${#builds[@]} built)"
