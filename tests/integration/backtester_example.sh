#!/usr/bin/env bash
# backtester_example.sh: examples/backtester/backtester.iron builds without
# a diagnostic, and a run over 20,000 generated bars gives the committed
# results byte for byte (#1784):
#
#   - the generated bars, the trades and the summary are the files under
#     tests/integration/backtester/ (the same on every run and machine);
#   - bars read as text and as binary records give the same three files;
#   - a debug build and a --release build give the same three files;
#   - a missing file, a binary file cut in the middle of a record, a
#     malformed line, a time that goes backwards and (on Linux) a full
#     disk each end the program with status 1 and a message naming the
#     file, and a wrong command line with status 2.
#
# Usage: backtester_example.sh IRONC_BIN SOURCE_DIR
set -euo pipefail

IRONC="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
SRC="$(cd "$2" && pwd)"
WANT="${SRC}/tests/integration/backtester"

WORK="$(mktemp -d -t iron-backtester-XXXXXX)"
trap 'rm -rf "${WORK}"' EXIT
cd "${WORK}"

fail() { echo "FAIL: $*"; exit 1; }

"${IRONC}" build "${SRC}/examples/backtester/backtester.iron" -o bt_debug >build_debug.log 2>&1 \
    || { cat build_debug.log; fail "debug build"; }
if grep -E "^(warning|error)" build_debug.log; then
    fail "the example builds with a diagnostic"
fi
"${IRONC}" build --release "${SRC}/examples/backtester/backtester.iron" -o bt_release >build_release.log 2>&1 \
    || { cat build_release.log; fail "release build"; }

./bt_debug gen bars.csv 20000 7 >/dev/null
./bt_release gen bars_release.csv 20000 7 >/dev/null
cmp bars.csv bars_release.csv || fail "debug and release generate different bars"
head -n 200 bars.csv | diff -u "${WANT}/bars_head.expected" - || fail "the generated bars changed"

./bt_debug pack bars.csv bars.bin >/dev/null
[ "$(wc -c < bars.bin | tr -d ' ')" = "960000" ] || fail "bars.bin is not 20000 records of 48 bytes"

./bt_debug   run bars.csv out_debug_csv   >/dev/null
./bt_debug   run bars.bin out_debug_bin   >/dev/null
./bt_release run bars.csv out_release_csv >/dev/null
./bt_release run bars.bin out_release_bin >/dev/null
./bt_release run bars.csv out_again       >/dev/null
for other in out_debug_bin out_release_csv out_release_bin out_again; do
    for f in trades.csv equity.csv summary.txt; do
        cmp "out_debug_csv/${f}" "${other}/${f}" || fail "${other}/${f} differs from the debug run over text"
    done
done
diff -u "${WANT}/summary.expected" out_debug_csv/summary.txt || fail "summary.txt changed"
diff -u "${WANT}/trades.expected" out_debug_csv/trades.csv || fail "trades.csv changed"
[ "$(wc -l < out_debug_csv/equity.csv | tr -d ' ')" = "20001" ] || fail "equity.csv is not one line per bar"

# Other averages are other results, and still the same from text and binary.
./bt_release run bars.csv out_5_50 5 50 >/dev/null
./bt_debug   run bars.bin out_5_50_bin 5 50 >/dev/null
cmp out_5_50/summary.txt out_5_50_bin/summary.txt || fail "5/50 differs between text and binary"
cmp -s out_5_50/summary.txt out_debug_csv/summary.txt && fail "5/50 gave the 20/100 summary"

# Failures are messages and an exit status, never a crash or a silent 0.
expect_failure() {
    local status="$1" pattern="$2"; shift 2
    local got=0
    "$@" >stdout.txt 2>stderr.txt || got=$?
    [ "${got}" = "${status}" ] || { cat stderr.txt; fail "'$*' ended with ${got}, expected ${status}"; }
    grep -q -- "${pattern}" stderr.txt || { cat stderr.txt; fail "'$*' did not say '${pattern}'"; }
}
expect_failure 1 "cannot read missing.csv: file not found" ./bt_debug run missing.csv out_x
head -c 1000 bars.bin > cut.bin
expect_failure 1 "cut.bin: 1000 bytes is not a whole number of 48-byte records" ./bt_debug run cut.bin out_x
printf 'ts,open,high,low,close,volume\n1,2.5,3,2,2.5,10\n2,2.5,3\n' > short.csv
expect_failure 1 "short.csv:3: 3 fields where 6 are expected" ./bt_debug run short.csv out_x
printf 'ts,open,high,low,close,volume\n1,2.5,3,2,2.5,10\n2,2.5,3,2.x,2.5,10\n' > letter.csv
expect_failure 1 "letter.csv:3: field 4 is not a number" ./bt_debug run letter.csv out_x
printf 'ts,open,high,low,close,volume\n5,2.5,3,2,2.5,10\n5,2.5,3,2,2.5,10\n' > back.csv
expect_failure 1 "back.csv:3: the time does not increase" ./bt_debug run back.csv out_x
printf 'ts,open,high,low,close,volume\n5,2.5,2.4,2,2.5,10\n' > range.csv
expect_failure 1 "range.csv:2: high and low do not bracket open and close" ./bt_debug run range.csv out_x
expect_failure 1 "cannot read ${WORK}: path is a directory" ./bt_debug run "${WORK}" out_x
expect_failure 1 "the averages need 1 <= FAST < SLOW" ./bt_debug run bars.csv out_x 50 5
expect_failure 2 "usage: backtester gen" ./bt_debug
expect_failure 2 "usage: backtester gen" ./bt_debug frobnicate a b
[ -e out_x ] && fail "a failed run left an output directory"
if [ "$(uname -s)" = "Linux" ] && [ -e /dev/full ]; then
    expect_failure 1 "cannot write /dev/full: file write failed after 0 bytes" ./bt_debug gen /dev/full 50000
fi

# An empty line and CRLF line ends are accepted; a file with only a header has no bars.
printf 'ts,open,high,low,close,volume\r\n1,2.5,3,2,2.5,10\r\n\r\n2,2.5,3,2,2.75,10\r\n' > crlf.csv
./bt_debug run crlf.csv out_crlf >/dev/null
grep -q "^bars 2$" out_crlf/summary.txt || fail "CRLF bars"
printf 'ts,open,high,low,close,volume\n' > header.csv
./bt_debug run header.csv out_header >/dev/null
grep -q "^bars 0$" out_header/summary.txt || fail "a header alone"
grep -q "^final_equity 1000000.0000$" out_header/summary.txt || fail "equity without bars"

echo "backtester_example OK"
