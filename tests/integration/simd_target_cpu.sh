#!/usr/bin/env bash
# A program prints the same whatever processor it is built for (#1991), the
# end of a view and short comparisons included (#3477). Every element type and
# number of lanes is loaded with load_or at every distance from the end of a
# view that lies inside a longer list, and compared with a loop over the
# elements. The builds the machine cannot run are only built.
#
# Usage: simd_target_cpu.sh IRONC_BIN
set -u
IRONC="$1"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
fail() { echo "simd_target_cpu FAILED: $1"; [ -f "$WORK/log" ] && cat "$WORK/log"; exit 1; }

{
    calls=""
    while read -r type lanes zero fill; do
        name="tails_$(echo "$type" | tr '[:upper:]' '[:lower:]')_$lanes"
        calls="$calls    checked += $name()
"
        cat <<IRON
func $name() -> Int {
    var all: [$type] = []
    for i in range(3 * $lanes) { all.push($type(i % 50 + 1)) }
    var checked = 0
    for n in range($lanes + 3) {
        val view = all.view().slice(1, n + 1)
        for i in range(n) {
            val filled = Simd[$type, $lanes].load_or(view, i, $fill)
            val zeros = Simd[$type, $lanes].load_or(view, i, $zero)
            for lane in range($lanes) {
                var a: $type = $fill
                var b: $type = $zero
                if i + lane < n { a = all[1 + i + lane] b = all[1 + i + lane] }
                if filled[lane] != a or zeros[lane] != b { println("$name: view of {n} at {i}, lane {lane}") }
                checked += 1
            }
        }
    }
    return checked
}

IRON
    done <<TYPES
UInt8 16 0 32
UInt8 32 0 255
UInt8 64 0 93
Int8 64 0 -1
Int16 8 0 -2
UInt16 32 0 65535
Int32 4 0 -3
Int32 16 0 7
Int64 4 0 -9
UInt64 8 0 5
Float32 8 0.0 1.5
Float64 4 0.0 -2.5
Float64 8 0.0 0.5
TYPES
    cat <<IRON
-- The lengths where one text is the other, and where a byte differs.
func compared(text: Bytes) -> Int {
    var same = 0
    for n in range(text.len() / 2) {
        for at in range(text.len() - n) {
            if text.slice(0, n).equals(text.slice(at, at + n)) { same += 1 }
            var equal = true
            for i in range(n) { if text[i] != text[at + i] { equal = false } }
            if equal != text.slice(0, n).equals(text.slice(at, at + n)) { println("equals of {n} bytes at {at}") }
            if equal != text.slice(at, text.len()).starts_with(text.slice(0, n)) { println("starts_with of {n} bytes at {at}") }
        }
    }
    return same
}

func main() {
    var checked = 0
$calls    println("{checked} lanes, {compared("abcabcabcabcabcabcabcabdabcabcabcabcabcabcabcabcabcabcabx")} equal")
}
IRON
} > "$WORK/tails.iron"

cpus="native"
[ "$(uname -m)" = x86_64 ] && cpus="native x86-64 x86-64-v2 x86-64-v3 x86-64-v4"
has() { [ "$(uname -s)" != Linux ] || grep -qw "$1" /proc/cpuinfo; }
cd "$WORK" || exit 1

# A vector wider than the registers of the default processor in a signature
# is nothing to warn about.
cat > wide.iron <<'IRON'
func twice(v: Simd[Int16, 16]) -> Simd[Int16, 16] {
    return v + v
}

func main(args: [String]) {
    var v = Simd[Int16, 16].iota()
    for a_ in args { v = twice(v) }
    println("{v.reduce_add()}")
}
IRON
for mode in "" --release --simd=dispatch --simd=baseline --simd=off; do
    # shellcheck disable=SC2086
    "$IRONC" build wide.iron $mode -o wide > log 2>&1 || fail "a vector in a signature does not build $mode"
    ! grep -q warning log || { cat log; fail "warnings for a vector in a signature $mode"; }
    [ "$(./wide a a)" = 480 ] || fail "a vector in a signature is wrong $mode"
done

"$IRONC" build tails.iron --simd=off -o expected > log 2>&1 || fail "does not build with --simd=off"
./expected > expected.out 2>&1 || fail "does not run with --simd=off"
[ "$(wc -l < expected.out)" -eq 1 ] || { cat expected.out; fail "wrong with --simd=off"; }
ran=0
for cpu in "" $cpus; do
    for mode in "" --release; do
        # shellcheck disable=SC2086
        "$IRONC" build tails.iron $mode ${cpu:+--target-cpu=$cpu} -o tails > log 2>&1 || fail "does not build for ${cpu:-the default} $mode"
        case "$cpu" in
            x86-64-v3) has avx2 || continue ;;
            x86-64-v4) has avx512bw && has avx512vl || continue ;;
        esac
        [ "$(uname -s)-$cpu" = Darwin-x86-64-v4 ] && continue
        ./tails > out 2>&1 || { cat out; fail "stopped, built for ${cpu:-the default} $mode"; }
        cmp -s out expected.out || { cat expected.out out; fail "prints something else built for ${cpu:-the default} $mode"; }
        ran=$((ran + 1))
    done
done

# The lanes of a shuffle are given to the C compiler as numbers, so 32 of them
# are no loop (#3751).
cat > lanes.iron <<'IRON'
func main() {
    val a = Simd[UInt8, 32].iota()
    val b = Simd.shuffle(a, a + 32, [32, 0, 33, 1, 34, 2, 35, 3, 36, 4, 37, 5, 38, 6, 39, 7, 40, 8, 41, 9, 42, 10, 43, 11, 44, 12, 45, 13, 46, 14, 47, 15])
    println("{b[0]} {b[31]}")
}
IRON
"$IRONC" build lanes.iron --emit-c > log 2>&1 || fail "a shuffle of 32 lanes does not build"
grep -rq 'iron_t_simd_shuffle_lanes(' --include='*.c' . || fail "a shuffle does not have its lanes in the call"
echo "simd_target_cpu OK: $ran builds, $(cat expected.out)"
