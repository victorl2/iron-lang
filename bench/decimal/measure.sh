#!/usr/bin/env bash
# measure.sh: instructions of one Decimal operation next to the same work
# on an Int and a Float (#1900). Run by hand; it is not a test.
#
# Builds speed.iron with --release and runs each operation under callgrind
# for 100000 and 200000 steps; the difference divided by 100000 is the
# cost of one step, loop included.
#
# Usage: measure.sh IRONC_BIN
set -euo pipefail
IRONC="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
HERE="$(cd "$(dirname "$0")" && pwd)"
WORK="$(mktemp -d -t iron-decimal-speed-XXXXXX)"
trap 'rm -rf "${WORK}"' EXIT
cd "${WORK}"
"${IRONC}" build --release "${HERE}/speed.iron" -o speed > build.log 2>&1 || { cat build.log; exit 1; }
count() {
    valgrind --tool=callgrind --callgrind-out-file=cg.out ./speed "$1" "$2" > /dev/null 2> cg.log
    grep -E "Collected" cg.log | awk '{print $4}'
}
printf "%-26s %s\n" "operation" "instructions per step"
for op in int_add int_add_checked float_add decimal_add decimal_add_mixed_scale \
          int_mul int_mul_checked float_mul decimal_mul decimal_mul_to decimal_div decimal_compare \
          int_parse float_parse decimal_parse int_to_string float_to_string decimal_to_string; do
    a="$(count "${op}" 100000)"
    b="$(count "${op}" 200000)"
    printf "%-26s %s\n" "${op}" "$(( (b - a) / 100000 ))"
done
