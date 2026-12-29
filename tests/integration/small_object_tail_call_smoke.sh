#!/usr/bin/env bash
# A function that calls itself last runs as deep with a small object as with
# the integer in it (#3403): the calls are a loop, so two million of them fit
# in the default stack. Optimized builds only: the language does not promise
# it, and at -O0 an Int overflows as well.
#
# Usage: small_object_tail_call_smoke.sh [IRONC_BIN]
set -euo pipefail
IRONC="${1:-./build/ironc}"
IRONC="$(cd "$(dirname "${IRONC}")" && pwd)/$(basename "${IRONC}")"
SANDBOX="$(mktemp -d)"
trap 'rm -rf "${SANDBOX}"' EXIT
cd "${SANDBOX}"
cat > tail.iron <<'IRON'
object Ticks {
    val n: Int
    pure func plus(o: Ticks) -> Ticks { return Ticks(self.n + o.n) }
    pure func climb(left: Int) -> Ticks {
        if left == 0 { return self }
        return Ticks(self.n + left % 3).climb(left - 1)
    }
}
object Price {
    val n: Int
    init(n: Int) { self.n = n }
    pub pure func plus(o: Price) -> Price { return Price(self.n + o.n) }
}
object Small { val n: Int32 }
object Flag { val on: Bool }
object Weight { val w: Float }
object Order { val price: Ticks }
object Quote { val bid: Ticks  val ask: Ticks }
object Count[T] { val n: Int }
object Wide { val a: Int  val b: Int  val c: Int }

func raw(p: Int, left: Int) -> Int {
    if left == 0 { return p }
    return raw(p + left % 3, left - 1)
}
func ticks(p: Ticks, left: Int) -> Ticks {
    if left == 0 { return p }
    return ticks(p.plus(Ticks(left % 3)), left - 1)
}
func price(p: Price, left: Int) -> Price {
    if left == 0 { return p }
    return price(p.plus(Price(left % 3)), left - 1)
}
func small(p: Small, left: Int) -> Small {
    if left == 0 { return p }
    return small(Small(p.n + Int32(left % 3)), left - 1)
}
func flag(p: Flag, left: Int) -> Flag {
    if left == 0 { return p }
    return flag(Flag(left % 3 == 1), left - 1)
}
func weight(p: Weight, left: Int) -> Weight {
    if left == 0 { return p }
    return weight(Weight(p.w + Float(left % 3)), left - 1)
}
func order(p: Order, left: Int) -> Order {
    if left == 0 { return p }
    return order(Order(p.price.plus(Ticks(left % 3))), left - 1)
}
func quote(p: Quote, left: Int) -> Quote {
    if left == 0 { return p }
    return quote(Quote(p.ask, p.bid.plus(Ticks(left % 3))), left - 1)
}
func count(p: Count[Bool], left: Int) -> Count[Bool] {
    if left == 0 { return p }
    return count(Count[Bool](p.n + left % 3), left - 1)
}
func pair(p: (Int, Int), left: Int) -> (Int, Int) {
    if left == 0 { return p }
    val (a, b) = p
    return pair((a + left % 3, b + 1), left - 1)
}
func maybe(p: Int?, left: Int) -> Int? {
    if left == 0 { return p }
    return maybe(left, left - 1)
}
func total(p: Ticks, xs: [Ticks], left: Int) -> Ticks {
    if left == 0 { return p }
    return total(p.plus(xs[left % 3]), xs, left - 1)
}
func wide(p: Wide, left: Int) -> Int {
    if left == 0 { return p.a + p.b + p.c }
    return wide(Wide(p.b, p.c, p.a + left % 3), left - 1)
}
func hop(p: Ticks, left: Int) -> Ticks {
    if left == 0 { return p }
    return skip(p.plus(Ticks(left % 3)), left - 1)
}
func skip(p: Ticks, left: Int) -> Ticks {
    if left == 0 { return p }
    return hop(p.plus(Ticks(left % 3)), left - 1)
}
func main() {
    val n = 2000000
    println("raw {raw(0, n)}")
    println("ticks {ticks(Ticks(0), n).n}")
    println("method {Ticks(0).climb(n).n}")
    println("price {price(Price(0), n).n}")
    println("small {small(Small(Int32(0)), n).n}")
    println("flag {flag(Flag(false), n).on}")
    println("weight {weight(Weight(0.0), n).w}")
    println("order {order(Order(Ticks(0)), n).price.n}")
    val q = quote(Quote(Ticks(0), Ticks(0)), n)
    println("quote {q.bid.n + q.ask.n}")
    println("count {count(Count[Bool](0), n).n}")
    val (sum, steps) = pair((0, 0), n)
    println("pair {sum} {steps}")
    val m = maybe(0, n)
    if m != null { println("maybe {m}") }
    println("wide {wide(Wide(0, 0, 0), 1000)}")
    println("total {total(Ticks(0), [Ticks(0), Ticks(1), Ticks(2)], n).n}")
    println("two functions {hop(Ticks(0), n).n}")
}
IRON
cat > expected <<'OUT'
raw 2000001
ticks 2000001
method 2000001
price 2000001
small 2000001
flag true
weight 2000001
order 2000001
quote 2000001
count 2000001
pair 2000001 2000000
maybe 1
wide 1000
total 2000001
two functions 2000001
OUT
ulimit -S -s 8192 2>/dev/null || true
for flags in "" "--release" "--release --borrow-check=on" "--borrow-check=off"; do
    # shellcheck disable=SC2086
    "${IRONC}" build ${flags} tail.iron -o tail > build.log 2>&1 || { cat build.log; exit 1; }
    ./tail > got || { echo "FAIL: '${flags}' stopped after:"; cat got; exit 1; }
    diff expected got || { echo "FAIL: '${flags}' prints something else"; exit 1; }
done
# The struct that is passed in memory still opts out.
"${IRONC}" build --debug-build tail.iron -o tail > /dev/null
grep -q 'IRON_NO_TRE int64_t Iron_wide(' .iron-build/tail.c || { echo "FAIL: wide() lost IRON_NO_TRE"; exit 1; }
if grep -E 'IRON_NO_TRE ' .iron-build/tail.c | grep -v 'Iron_wide(\|_iron_dispatch'; then
    echo "FAIL: a function whose arguments travel in registers has IRON_NO_TRE"; exit 1
fi
echo "small_object_tail_call_smoke: PASS"
