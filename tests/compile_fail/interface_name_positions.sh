#!/bin/bash
# An unknown name in an impl list or a generic bound (#1536): each line of
# interface_name_positions.iron marked `// E0202:<col>` must get exactly one
# E0202 at that line and column, and nothing else may be reported. The
# substring check of run_tests.sh cannot pin a position.
# Usage: interface_name_positions.sh IRONC
IRONC=$1
cd "$(dirname "$0")" || exit 2
f=interface_name_positions.iron
got=$("$IRONC" check "$f" 2>&1 | grep -A1 -E '^(error|warning)' \
      | grep -oE '^(error|warning)\[E[0-9]+\]|iron:[0-9]+:[0-9]+' | paste -sd' ' - \
      | sed -E 's/(error|warning)\[(E[0-9]+)\] iron:([0-9]+):([0-9]+)/\2@\3:\4/g')
want=$(grep -noE '// E0202:[0-9]+' "$f" | sed -E 's|^([0-9]+)://[[:space:]]*E0202:([0-9]+)|E0202@\1:\2|' | paste -sd' ' -)
# Nothing compared is no comparison (#2243: a pipeline that fails gives
# an empty text on both sides).
[ -n "$want" ] || { echo "FAIL $f: no marked line was read"; exit 1; }
if [ "$got" != "$want" ]; then
    echo "FAIL $f: got [$got], want [$want]"
    exit 1
fi
echo "interface name positions: ok [$got]"
