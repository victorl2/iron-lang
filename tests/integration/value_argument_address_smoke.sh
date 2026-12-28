#!/usr/bin/env bash
# A value given to a call by copy does not make the place it was read from
# one whose address is taken (#3404): the store that fills a local array,
# bounded vector or optional then has no IRON_PLACE_WRITTEN, clang knows the
# length of the array, and no bounds check is left. A place that a pointer, a
# `var` parameter or a method that changes it can reach keeps it, and a
# pointer to what the place no longer holds still stops the program.
#
# Usage: value_argument_address_smoke.sh [IRONC_BIN]
set -euo pipefail
IRONC="${1:-./build/ironc}"
IRONC="$(cd "$(dirname "${IRONC}")" && pwd)/$(basename "${IRONC}")"
SANDBOX="$(mktemp -d)"
trap 'rm -rf "${SANDBOX}"' EXIT
cd "${SANDBOX}"
cat > ring.iron <<'IRON'
object Ticks {
    var n: Int
    init(n: Int) { self.n = n }
    pure func plus(o: Ticks) -> Ticks { return Ticks(self.n + o.n) }
    pure func minus(o: Ticks) -> Ticks { return Ticks(self.n - o.n) }
    func bump() { self.n += 1 }
}
object Named {
    val n: Int
    val name: String
}
//iron:noinline
func less(a: Int, b: Int) -> Int { return a - b }
//iron:noinline
func moved(var t: Ticks) { t.n += 1 }
//iron:noinline
func read(p: *Ticks) -> Int { return p.n }
//iron:noinline
func size(t: Named) -> Int { return t.n + t.name.len() }

func copied_unit(xs: [Ticks]) -> Int {
    var ring: [Ticks; 4] = [Ticks(0), Ticks(0), Ticks(0), Ticks(0)]
    var total = Ticks(0)
    for i in range(xs.len()) {
        total = total.plus(xs[i]).minus(ring[i % 4])
        ring[i % 4] = xs[i]
    }
    return total.n
}
func copied_receiver(xs: [Ticks]) -> Int {
    var ring: [Ticks; 4] = [Ticks(0), Ticks(0), Ticks(0), Ticks(0)]
    var total = Ticks(0)
    for i in range(xs.len()) {
        total = ring[i % 4].plus(total)
        ring[i % 4] = xs[i]
    }
    return total.n
}
func copied_int(xs: [Ticks]) -> Int {
    var ring: [Int; 4] = [0, 0, 0, 0]
    var total = 0
    for i in range(xs.len()) {
        total = less(total, ring[i % 4])
        ring[i % 4] = xs[i].n
    }
    return total
}
func copied_optional(xs: [Ticks]) -> Int {
    var last: Ticks? = null
    var total = Ticks(0)
    for i in range(xs.len()) {
        if last != null { total = total.plus(last) }
        last = if_even(xs[i], i)
    }
    return total.n
}
func if_even(t: Ticks, i: Int) -> Ticks? {
    if i % 2 == 0 { return t }
    return null
}
func lent_var(xs: [Ticks]) -> Int {
    var ring: [Ticks; 4] = [Ticks(0), Ticks(0), Ticks(0), Ticks(0)]
    moved(ring[1])
    ring = [xs[0], xs[1], xs[2], xs[3]]
    moved(ring[1])
    return ring[1].n
}
func lent_receiver(xs: [Ticks]) -> Int {
    var ring: [Ticks; 4] = [Ticks(0), Ticks(0), Ticks(0), Ticks(0)]
    ring[1].bump()
    ring = [xs[0], xs[1], xs[2], xs[3]]
    ring[1].bump()
    return ring[1].n
}
func lent_pointer(xs: [Ticks]) -> Int {
    var ring: [Ticks; 4] = [Ticks(0), Ticks(0), Ticks(0), Ticks(0)]
    val before = read(ring[1])
    ring = [xs[0], xs[1], xs[2], xs[3]]
    return before + read(ring[1])
}
func owned(xs: [Ticks]) -> Int {
    var ring: [Named; 2] = [Named(1, "a"), Named(2, "b")]
    val before = size(ring[1])
    ring = [Named(xs[0].n, "cc"), Named(xs[1].n, "dd")]
    return before + size(ring[1])
}
func main() {
    var xs: [Ticks] = []
    for i in range(9) { xs.push(Ticks(i)) }
    println("{copied_unit(xs)} {copied_receiver(xs)} {copied_int(xs)} {copied_optional(xs)}")
    println("{lent_var(xs)} {lent_receiver(xs)} {lent_pointer(xs)} {owned(xs)}")
}
IRON
# The pointer ends with the value although every other use is by copy.
cat > stale.iron <<'IRON'
object Ticks {
    val n: Int
    pure func plus(o: Ticks) -> Ticks { return Ticks(self.n + o.n) }
}
func main() {
    var last: Ticks? = Ticks(3)
    var total = Ticks(1)
    if last != null {
        total = total.plus(last)
        val p: *Int = last.n
        println("{p} {total.n}")
        last = null
        println("{p}")
    }
}
IRON
# The same with the pointer inside an object that is given by copy.
cat > held.iron <<'IRON'
object Ticks {
    val n: Int
}
object Held {
    val p: *Int
    val k: Int
}
//iron:noinline
func look(h: Held) { println("{h.p} {h.k}") }
func main() {
    var last: Ticks? = Ticks(3)
    if last != null {
        val h = Held(last.n, 1)
        look(h)
        last = null
        look(h)
    }
}
IRON
fail=0
"${IRONC}" build --release --debug-build ring.iron -o ring > build.log 2>&1 || { cat build.log; exit 1; }
body() { awk -v f="Iron_$1" 'index($0, " " f "(") && /\{$/ {p=1} p {print} p && /^}/ {exit}' .iron-build/ring.c; }
for f in copied_unit copied_receiver copied_int copied_optional; do
    [ -n "$(body "$f")" ] || { echo "FAIL: no body of $f"; fail=1; }
    if body "$f" | grep -q IRON_PLACE_WRITTEN; then
        echo "FAIL: $f gives values by copy and counts as addressed"; fail=1
    fi
done
for f in lent_var lent_receiver lent_pointer owned; do
    body "$f" | grep -q IRON_PLACE_WRITTEN || { echo "FAIL: $f lost IRON_PLACE_WRITTEN"; fail=1; }
done
printf '26 10 -10 12\n2 2 1 6\n' > expected
./ring | diff expected - || fail=1
for prog in stale held; do
    if [ "${prog}" = stale ]; then first="3 4"; else first="3 1"; fi
    for flags in --release ""; do
        # shellcheck disable=SC2086
        if "${IRONC}" build ${flags} --borrow-check=off "${prog}.iron" -o "${prog}" > build.log 2>&1; then
            if (ulimit -c 0; exec "./${prog}") > out 2> err; then
                echo "FAIL: ${prog}: a pointer to no value was read:"; cat out; fail=1
            fi
            [ "$(cat out)" = "${first}" ] || { echo "FAIL: ${prog} printed:"; cat out; fail=1; }
            grep -q "stale pointer" err || { echo "FAIL: ${prog}: stopped for another reason:"; cat err; fail=1; }
        else
            cat build.log; fail=1
        fi
    done
done
[ "${fail}" -eq 0 ] && echo "value_argument_address_smoke: PASS"
