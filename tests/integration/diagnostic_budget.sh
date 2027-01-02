#!/bin/sh
# #1421: a file with many independent errors exercises both file-marker
# lookup and the three-line excerpt. The default build takes 87M instructions
# with an index. Rescanning for every line cost over 1,000M even in Release.
# Main at 20293f53 (2026-12-24, default build) takes 150.25M, over the
# budget: a performance check run by hand (scripts/perf_manual.sh), not a
# gate, since the count moves by about 0.1% with the layout of the binary
# and the path of the checkout (#2619, docs/dev/ci-gates.md).
set -eu
command -v valgrind >/dev/null 2>&1 || exit 77
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
awk 'BEGIN {
    print "func main() {"
    for (i = 1; i <= 512; i++) print "    println(missing_" i ")"
    print "}"
}' >"$work/errors.iron"
rc=0
valgrind --tool=callgrind --callgrind-out-file="$work/cg" --log-file="$work/log" \
    "$1" check "$work/errors.iron" 2>"$work/errors" || rc=$?
# Dropping diagnostics or excerpts must not buy a passing result.
if [ "$rc" != 1 ] || [ "$(grep -c '^error\[' "$work/errors")" != 512 ] ||
   [ "$(grep -c ' |     println(missing_' "$work/errors")" != 1534 ]; then
    head -20 "$work/errors"
    exit 1
fi
refs=$(sed -n 's/.*I *refs: *\([0-9,]*\).*/\1/p' "$work/log" | tr -d ,)
failed=0
echo "512 diagnostics took $refs instructions (budget 150000000)"
[ -n "$refs" ] && [ "$refs" -le 150000000 ] || failed=1

# One error after a long stretch of blank lines, as in a pruned prelude
# (#1516). Check the line and its excerpt as well as the instruction count.
awk 'BEGIN {
    for (i = 1; i <= 65536; i++) print ""
    print "func main() {"
    print "    println(missing_name)"
    print "}"
}' >"$work/one.iron"
rc=0
valgrind --tool=callgrind --callgrind-out-file="$work/one.cg" --log-file="$work/one.log" \
    "$1" check "$work/one.iron" 2>"$work/one.errors" || rc=$?
if [ "$rc" != 1 ] || [ "$(grep -c '^error\[' "$work/one.errors")" != 1 ] ||
   ! grep -Fq '65538 |     println(missing_name)' "$work/one.errors"; then
    head -20 "$work/one.errors"
    exit 1
fi
refs=$(sed -n 's/.*I *refs: *\([0-9,]*\).*/\1/p' "$work/one.log" | tr -d ,)
echo "1 diagnostic after 65536 blank lines took $refs instructions (budget 150000000)"
[ -n "$refs" ] && [ "$refs" -le 150000000 ] || failed=1
exit "$failed"
