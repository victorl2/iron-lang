#!/usr/bin/env bash
# backtester_example.sh: examples/backtester/backtester.iron builds without
# a diagnostic, and a run over 20,000 generated bars gives the committed
# results byte for byte (#1784):
#
#   - the generated bars, the trades and the summary are the files under
#     tests/integration/backtester/ (the same on every run and machine);
#   - bars read as text and as binary records give the same three files;
#   - a debug build and a --release build give the same three files;
#   - prices and money are Decimal values (#1900): every spelling
#     Decimal.parse reads is a price, a fifth decimal is refused, and an
#     amount that does not fit ends the run with a message;
#   - a missing file, a file without read permission, a directory, a
#     binary file cut in the middle of a record, a malformed line, a field
#     that is not a number (empty, a wrong character with its position,
#     out of range), a time that goes backwards and (on Linux) a full disk
#     each end the program with status 1 and a message naming the file and
#     what is wrong, and a wrong command line with status 2.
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

"${IRONC}" build --warnings-as-errors "${SRC}/examples/backtester/backtester.iron" -o bt_debug >build_debug.log 2>&1 \
    || { cat build_debug.log; fail "debug build"; }
if grep -E "^(warning|error)" build_debug.log; then
    fail "the example builds with a diagnostic"
fi
"${IRONC}" build --release --warnings-as-errors "${SRC}/examples/backtester/backtester.iron" -o bt_release >build_release.log 2>&1 \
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
    grep -qF -- "${pattern}" stderr.txt || { cat stderr.txt; fail "'$*' did not say '${pattern}'"; }
}
expect_failure 1 "cannot read missing.csv: file not found" ./bt_debug run missing.csv out_x
head -c 1000 bars.bin > cut.bin
expect_failure 1 "cut.bin: 1000 bytes is not a whole number of 48-byte records" ./bt_debug run cut.bin out_x
printf 'ts,open,high,low,close,volume\n1,2.5,3,2,2.5,10\n2,2.5,3\n' > short.csv
expect_failure 1 "short.csv:3: 3 fields where 6 are expected" ./bt_debug run short.csv out_x
printf 'ts,open,high,low,close,volume\n1,2.5,3,2,2.5,10\n2,2.5,3,2.x,2.5,10\n' > letter.csv
expect_failure 1 "letter.csv:3: field 4 is not a number: character 3 of '2.x'" ./bt_debug run letter.csv out_x
# What is wrong with a number: nothing there, a character with its place, too large.
printf 'ts,open,high,low,close,volume\n1,2.5,3,2,2.5,10\n2,,3,2,2.5,10\n' > empty.csv
expect_failure 1 "empty.csv:3: field 2 is empty" ./bt_debug run empty.csv out_x
printf 'ts,open,high,low,close,volume\n1,2.5,3,2,2.5,\n' > last.csv
expect_failure 1 "last.csv:2: field 6 is empty" ./bt_debug run last.csv out_x
printf 'ts,open,high,low,close,volume\n-1,2.5,3,2,2.5,10\n' > sign.csv
expect_failure 1 "sign.csv:2: field 1 is not a number: character 1 of '-1'" ./bt_debug run sign.csv out_x
printf 'ts,open,high,low,close,volume\n1,2.5,3,2,2.5,1e3\n' > exponent.csv
expect_failure 1 "exponent.csv:2: field 6 is not a number: character 2 of '1e3'" ./bt_debug run exponent.csv out_x
printf 'ts,open,high,low,close,volume\n1,2.5,3,2,2.50001,10\n' > decimals.csv
# A price is a Decimal with four places: a fifth decimal is refused, not rounded.
expect_failure 1 "decimals.csv:2: field 5 is out of range: '2.50001'" ./bt_debug run decimals.csv out_x
printf 'ts,open,high,low,close,volume\n1,2.5,3,2,2.5e,10\n' > stops.csv
expect_failure 1 "stops.csv:2: field 5 is not a number: character 5 of '2.5e'" ./bt_debug run stops.csv out_x
printf 'ts,open,high,low,close,volume\n1,2.5,3,2,2.5 5,10\n' > space.csv
expect_failure 1 "space.csv:2: field 5 is not a number: character 5 of '2.5 5'" ./bt_debug run space.csv out_x
printf 'ts,open,high,low,close,volume\n1,2.5,3,-2,2.5,10\n' > negative.csv
expect_failure 1 "negative.csv:2: a price is not positive" ./bt_debug run negative.csv out_x
# Every spelling Decimal.parse reads is a price, and is written with four places.
printf 'ts,open,high,low,close,volume\n1,2.5,3.,.5,25e-1,10\n2,2.50,+3,0.5000,0.25E1,10\n' > forms.csv
./bt_debug run forms.csv out_forms >/dev/null || fail "a price written as 3., .5 or 25e-1 is refused"
printf 'ts,equity\n1,1000000.0000\n2,1000000.0000\n' | cmp - out_forms/equity.csv || fail "the equity of forms.csv"
./bt_debug pack forms.csv forms.bin >/dev/null
./bt_debug run forms.bin out_forms_bin >/dev/null
cmp out_forms/summary.txt out_forms_bin/summary.txt || fail "forms.csv differs between text and binary"
printf 'ts,open,high,low,close,volume\n1,2.5,3,2,2.5,10\n1234567890123456789,2.5,3,2,2.5,10\n' > large.csv
expect_failure 1 "large.csv:3: field 1 is out of range: '1234567890123456789'" ./bt_debug run large.csv out_x
printf 'ts,open,high,low,close,volume\n1,2.5,900000000000001,2,2.5,10\n' > price.csv
expect_failure 1 "price.csv:2: field 3 is out of range: '900000000000001'" ./bt_debug run price.csv out_x
printf 'ts,open,high,low,close,volume\n1,2.5,900000000000000.9999,2,2.5,10\n' > most.csv
./bt_debug run most.csv out_most >/dev/null || fail "the largest price is refused"
./bt_debug pack most.csv most.bin >/dev/null || fail "the largest price is not packed"
./bt_debug run most.bin out_most_bin >/dev/null
cmp out_most/equity.csv out_most_bin/equity.csv || fail "the largest price differs between text and binary"
# An order whose value has more digits than a Decimal holds ends the run
# with a message, from both builds; the amount is never wrapped.
printf 'ts,open,high,low,close,volume\n1,1,1,1,1,10\n2,2,2,2,2,10\n3,900000000000000,900000000000000,900000000000000,900000000000000,10\n' > huge.csv
expect_failure 1 "backtester: an amount of money is too large to hold exactly" ./bt_debug run huge.csv out_x 1 2
expect_failure 1 "backtester: an amount of money is too large to hold exactly" ./bt_release run huge.csv out_x 1 2
printf 'ts,open,high,low,close,volume\n5,2.5,3,2,2.5,10\n5,2.5,3,2,2.5,10\n' > back.csv
expect_failure 1 "back.csv:3: the time does not increase" ./bt_debug run back.csv out_x
printf 'ts,open,high,low,close,volume\n5,2.5,2.4,2,2.5,10\n' > range.csv
expect_failure 1 "range.csv:2: high and low do not bracket open and close" ./bt_debug run range.csv out_x
expect_failure 1 "cannot read ${WORK}: path is a directory" ./bt_debug run "${WORK}" out_x
expect_failure 1 "cannot read missing_dir/bars.csv: file not found" ./bt_debug run missing_dir/bars.csv out_x
expect_failure 1 "cannot read bars.csv/bars.csv: a part of the path is not a directory" ./bt_debug run bars.csv/bars.csv out_x
expect_failure 1 "cannot read missing.csv: file not found" ./bt_debug pack missing.csv packed.bin
[ -e packed.bin ] && fail "a failed pack left an output file"
# A file the user may not read (the superuser reads it anyway).
cp short.csv locked.csv
chmod 000 locked.csv
if [ "$(id -u)" != "0" ]; then
    expect_failure 1 "cannot read locked.csv: permission denied" ./bt_debug run locked.csv out_x
    expect_failure 1 "cannot write locked.csv: permission denied" ./bt_debug gen locked.csv 10
fi
expect_failure 1 "cannot write missing_dir/bars.bin: file not found" ./bt_debug pack bars.csv missing_dir/bars.bin
expect_failure 1 "cannot write ${WORK}: path is a directory" ./bt_debug gen "${WORK}" 10
expect_failure 1 "cannot create the directory bars.csv: already exists" ./bt_debug run bars.csv bars.csv
expect_failure 1 "cannot create the directory missing_dir/out: file not found" ./bt_debug run bars.csv missing_dir/out
expect_failure 1 "the averages need 1 <= FAST < SLOW" ./bt_debug run bars.csv out_x 50 5
expect_failure 2 "usage: backtester gen" ./bt_debug
expect_failure 2 "usage: backtester gen" ./bt_debug frobnicate a b
expect_failure 2 "usage: backtester gen" ./bt_debug gen rows.csv 0
# A number of the command line that is not one: what is wrong, then the usage.
expect_failure 2 "backtester: ROWS is not a number: character 3 of '20k'" ./bt_debug gen rows.csv 20k
expect_failure 2 "usage: backtester gen" ./bt_debug gen rows.csv 20k
expect_failure 2 "backtester: SEED is empty" ./bt_debug gen rows.csv 20 ""
expect_failure 2 "backtester: FAST is not a number: character 1 of 'five'" ./bt_debug run bars.csv out_x five 50
expect_failure 2 "backtester: SLOW is out of range: '99999999999999999999'" ./bt_debug run bars.csv out_x 5 99999999999999999999
[ -e rows.csv ] && fail "a wrong command line wrote a file"
[ -e out_x ] && fail "a failed run left an output directory"
if [ "$(uname -s)" = "Linux" ] && [ -e /dev/full ]; then
    expect_failure 1 "cannot write /dev/full: the disk is full after 0 bytes" ./bt_debug gen /dev/full 50000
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
