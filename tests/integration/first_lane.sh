#!/usr/bin/env bash
# A search that asks a mask of 16 bytes only whether a lane is set and which
# is the first does not pack its bits (#3519). The program compares such
# searches with a loop over the bytes for every place and every pair of
# places a byte can stand at; the C says which form each function has: the
# marks where every use fits, the bits where one does not.
# Usage: first_lane.sh IRONC_BIN
set -u
IRONC="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
cd "$WORK" || exit 2
stop() { echo "first_lane FAILED: $1"; exit 1; }
cat > lanes.iron <<'X'
func block(data: Bytes, at: Int) -> Simd[UInt8, 16] { return Simd[UInt8, 16].load_or(data, at, 0) }

-- Every use is of the first lane.
//iron:noinline
func marks_first(data: Bytes) -> Int {
    var i = 0
    while i < data.len() {
        val stops = (block(data, i) == 34).bits()
        if stops != 0 { return i + stops.trailing_zeros() }
        i += 16
    }
    return -1
}

//iron:noinline
func marks_signed(data: Bytes) -> Int {
    val stops = (block(data, 0).bitcast[Simd[Int8, 16]]() < 0).bits()
    if stops == 0 { return -1 }
    return stops.trailing_zeros()
}

-- 64 where no lane is set.
//iron:noinline
func marks_none(data: Bytes) -> Int { return (block(data, 0) == 34).bits().trailing_zeros() }

-- The bits themselves are read.
//iron:noinline
func bits_all(data: Bytes) -> Int {
    var stops = (block(data, 0) == 34).bits()
    var sum = 0
    while stops != 0 {
        sum = sum * 17 + stops.trailing_zeros() + 1
        stops = stops & (stops - 1)
    }
    return sum
}

//iron:noinline
func bits_given(data: Bytes) -> UInt64 {
    val stops = (block(data, 0) == 34).bits()
    if stops.trailing_zeros() > 3 { return 0 }
    return stops
}

//iron:noinline
func bits_one(data: Bytes) -> Bool { return (block(data, 0) == 34).bits() == 1 }

func check(name: String, got: Int, want: Int, a: Int, b: Int) {
    if got != want { println("FAIL {name} with {a} and {b}: {got}, not {want}") }
}

func main() {
    var checked = 0
    for a in range(41) {
        for b in range(41) {
            var data = fill(40, UInt8(97))
            if a < 40 { data[a] = 34 }
            if b < 40 { data[b] = 34 }
            var first = -1
            var sum = 0
            var bits: UInt64 = 0
            for i in range(40) {
                if data[i] != 34 { continue }
                if first < 0 { first = i }
                if i < 16 {
                    sum = sum * 17 + i + 1
                    bits = bits | (UInt64(1) << i)
                }
            }
            val near = first >= 0 and first < 16
            var place = 64
            if near { place = first }
            val view = data.view()
            check("marks_first", marks_first(view), first, a, b)
            check("marks_none", marks_none(view), place, a, b)
            check("bits_all", bits_all(view), sum, a, b)
            var given: UInt64 = 0
            if near and first < 4 { given = bits }
            check("bits_given", Int(bits_given(view) & 0xffff), Int(given & 0xffff), a, b)
            check("bits_one", Int(bits_one(view)), Int(bits == 1), a, b)
            for i in range(40) { if data[i] == 34 { data[i] = 200 } }
            if not near { place = -1 }
            check("marks_signed", marks_signed(data.view()), place, a, b)
            checked += 6
        }
    }
    println("{checked} searches")
}
X
for mode in "" --release --no-optimize --simd=off; do
    "$IRONC" build $mode lanes.iron -o lanes > log 2>&1 || { cat log; stop "does not build ($mode)"; }
    [ "$(./lanes)" = "10086 searches" ] || { ./lanes | head; stop "a search is wrong ($mode)"; }
done
"$IRONC" build --release --emit-c lanes.iron > log 2>&1 || { cat log; stop "no C"; }
body() { awk -v name="$1" '$0 ~ "(^|[ *])Iron_" name "\\(" && /\{$/ { on = 1 } on { print } on && /^}/ { exit }' .iron-build/lanes.c; }
for name in marks_first marks_signed marks_none; do
    body $name | grep -q "iron_simd_marks(" || { body $name; stop "$name packs the bits"; }
    body $name | grep -qE "iron_simd_bits\(|iron_ctz_u64\(" && { body $name; stop "$name mixes the two forms"; }
done
for name in bits_all bits_given bits_one; do
    body $name | grep -q "iron_simd_bits(" || { body $name; stop "$name does not have the bits"; }
    body $name | grep -qE "iron_simd_marks\(|iron_simd_first_mark\(" && { body $name; stop "$name takes marks for bits"; }
done
echo "first_lane OK"
