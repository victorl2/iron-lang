#!/usr/bin/env bash
# fill(n, v) of numbers on the heap reads the address of the elements and the
# value once, before its loop: with either read in the loop, a store of a
# byte may change it, and the C compiler keeps one store for each element.
#
# Usage: fill_numbers_smoke.sh [IRONC_BIN]
set -euo pipefail
IRONC="${1:-./build/ironc}"
IRONC="$(cd "$(dirname "${IRONC}")" && pwd)/$(basename "${IRONC}")"
SANDBOX="$(mktemp -d)"
trap 'rm -rf "${SANDBOX}"' EXIT
cd "${SANDBOX}"
cat > fills.iron <<'IRON'
object Row {
    var bytes: [UInt8]
    var flags: [Bool]
    var prices: [Float]

    init(n: Int, b: UInt8, p: Float) {
        self.bytes = fill(n, b)
        self.flags = fill(n, b > 3)
        self.prices = fill(n, p * 2.0)
    }

    readonly func sum() -> Float {
        var t = 0.0
        for i in range(self.bytes.len()) {
            t += Float(self.bytes[i]) + self.prices[i]
            if self.flags[i] { t += 1.0 }
        }
        return t
    }
}

func main() {
    for n in [0, 1, 7, 1000] {
        val row = Row(n, 5, 0.25)
        println("{n} {row.bytes.len()} {row.flags.len()} {row.prices.len()} {row.sum()}")
    }
    var bytes = fill(300, UInt8(9))
    bytes.push(1)
    bytes[0] = 2
    println("{bytes.len()} {bytes[0]} {bytes[299]} {bytes[300]}")
}
IRON
fail=0
"${IRONC}" build --release --emit-c fills.iron >/dev/null 2>&1
grep -q '_fill_to = ' .iron-build/fills.c || { echo "FAIL: the elements' address is not read before the loop"; fail=1; }
! grep -qF '.items[_fill_i]' .iron-build/fills.c || { echo "FAIL: the elements' address is read in the loop"; fail=1; }
out="$("${IRONC}" run fills.iron)"
want='0 0 0 0 0
1 1 1 1 6.5
7 7 7 7 45.5
1000 1000 1000 1000 6500
301 2 9 1'
[ "${out}" = "${want}" ] || { echo "FAIL: program printed: ${out}"; fail=1; }
[ "${fail}" -eq 0 ] && echo "fill_numbers_smoke: PASS"
exit "${fail}"
