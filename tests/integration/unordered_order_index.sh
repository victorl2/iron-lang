#!/bin/bash
# unordered_order_index.sh: the order index of a list of interface values
# is in the list exactly when the program needs it (#1673).
#
# When every list literal of an interface is `[I, unordered]` the list
# keeps no order index (the position of each element) unless some emitted
# code reads it. That used to be decided from the literals alone, so an
# operation that walks the list by position (map, filter, reduce, forEach,
# the list indexed through a `[I]` parameter or binding) passed
# `ironc check` and failed in the C compiler. Each case below is one
# operation in a program whose only literal is unordered: it must build,
# print what the same program prints with an ordered literal added, and
# say in its generated C whether the index is kept. A `for` loop over an
# unordered list never needs it, whatever its body (#1674).
#
# Usage: unordered_order_index.sh path/to/ironc
set -u
ironc="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
work=$(mktemp -d "${TMPDIR:-/tmp}/iron_unordered_order_XXXXXX")
trap 'rm -rf "${work}"' EXIT
cd "${work}" || exit 1
fail=0

prelude() {
cat <<'IRON'
interface Shape {
    readonly func area() -> Int
}
object Sq impl Shape {
    val side: Int
    readonly func area() -> Int { return self.side * self.side }
}
object Rect impl Shape {
    val w: Int
    val h: Int
    readonly func area() -> Int { return self.w * self.h }
}
func first(ys: [Shape]) -> Int { return ys[0].area() }
func find(ys: [Shape, unordered], a: Int) -> Int {
    for s in ys {
        if s.area() == a { return a }
    }
    return 0
}
IRON
}

# case NAME KEEPS BODY: KEEPS is 1 when the body needs the order index.
case_() {
    local name="$1" keeps="$2" body="$3"
    for variant in only mixed; do
        {
            prelude
            echo 'func main() {'
            echo '    var xs: [Shape, unordered] = [Sq(3), Rect(2, 5), Sq(4)]'
            [ "${variant}" = mixed ] && echo '    val other: [Shape] = [Sq(1)]'
            printf '%s\n' "${body}"
            [ "${variant}" = mixed ] && echo '    println("{other.len()}")'
            echo '}'
        } > "${name}_${variant}.iron"
    done
    for flag in "" "--release" "--no-optimize"; do
        "${ironc}" build ${flag} "${name}_only.iron" -o "${name}_only" > build.log 2>&1 ||
            { echo "[FAIL] ${name} ${flag}: does not build"; grep -m3 'error' build.log; fail=1; continue; }
        "${ironc}" build ${flag} "${name}_mixed.iron" -o "${name}_mixed" > build.log 2>&1 ||
            { echo "[FAIL] ${name} ${flag}: does not build with an ordered literal"; fail=1; continue; }
        got="$("./${name}_only" 2>&1)"
        want="$("./${name}_mixed" 2>&1 | sed '$d')"
        [ "${got}" = "${want}" ] ||
            { echo "[FAIL] ${name} ${flag}: prints \`${got}\`, with an ordered literal \`${want}\`"; fail=1; }
    done
    "${ironc}" build "${name}_only.iron" --emit-c > build.log 2>&1 ||
        { echo "[FAIL] ${name}: no generated C"; fail=1; return; }
    grep -qx "#define IRON_SPLIT_ORDER_Iron_Shape ${keeps}" ".iron-build/${name}_only.c" ||
        { echo "[FAIL] ${name}: expected the order index to be $([ "${keeps}" = 1 ] && echo kept || echo left out)"; fail=1; }
    "${ironc}" build "${name}_mixed.iron" --emit-c > build.log 2>&1
    grep -q "IRON_SPLIT_ORDER_" ".iron-build/${name}_mixed.c" &&
        { echo "[FAIL] ${name}: an interface with an ordered literal always has the index"; fail=1; }
}

case_ straight 0 '    xs.push(Sq(5))
    var n = 0
    for s in xs { n = n + s.area() }
    val ys = xs.copy()
    println("{n} {xs.len()} {ys.len()}")
    xs.clear()
    println("{xs.len()}")'
case_ literal_of_values 0 '    val a: Shape = Sq(2)
    val b: Shape = Rect(1, 3)
    val ys: [Shape, unordered] = [a.copy(), b.copy()]
    var n = 0
    for s in ys { n = n + s.area() }
    println("{n} {ys.len()} {xs.len()}")'
case_ if 0 '    var n = 0
    for s in xs { if s.area() > 9 { n = n + 1 } }
    println("{n}")'
case_ break 0 '    var n = 0
    for s in xs {
        if s.area() > 9 { break }
        n = n + 1
    }
    println("{n}")'
case_ continue 0 '    var n = 0
    for s in xs {
        if s.area() > 9 { continue }
        n = n + 1
    }
    println("{n}")'
case_ return 0 '    println("{find(xs, 10)} {find(xs, 11)}")'
case_ inner_loop 0 '    var n = 0
    for s in xs { for t in xs { n = n + s.area() * t.area() } }
    println("{n}")'
case_ forEach 1 '    xs.forEach(func(s: Shape) { println("{s.area()}") })'
case_ map 1 '    val a = xs.map(func(s: Shape) -> Int { return s.area() })
    println("{a[0]} {a[1]} {a[2]}")'
case_ filter 1 '    val a = xs.filter(func(s: Shape) -> Bool { return s.area() > 9 })
    println("{a.len()}")'
case_ reduce 1 '    println("{xs.reduce(0, func(acc: Int, s: Shape) -> Int { return acc * 3 + s.area() })}")'
case_ ordered_param 1 '    println("{first(xs)}")'
case_ take_then_index 1 '    val ys: [Shape] = xs.take()
    println("{ys[0].area()} {ys[2].area()}")'

# Two interfaces in one program are decided separately.
{
    prelude
    cat <<'IRON'
interface Named {
    readonly func id() -> Int
}
object P impl Named {
    val i: Int
    readonly func id() -> Int { return self.i }
}
object Q impl Named {
    val i: Int
    readonly func id() -> Int { return self.i * 2 }
}
func main() {
    val xs: [Shape, unordered] = [Sq(3), Rect(2, 5)]
    val ns: [Named, unordered] = [P(1), Q(2)]
    var a = 0
    for s in xs { a = a + s.area() }
    var b = 0
    ns.forEach(func(q: Named) { println("{q.id()}") })
    for q in ns { if q.id() > 1 { b = b + q.id() } }
    println("{a} {b}")
}
IRON
} > two.iron
if "${ironc}" build two.iron -o two > build.log 2>&1; then
    [ "$(./two | tr '\n' ' ')" = "1 4 19 4 " ] || { echo "[FAIL] two interfaces: prints $(./two)"; fail=1; }
    "${ironc}" build two.iron --emit-c > build.log 2>&1
    grep -qx "#define IRON_SPLIT_ORDER_Iron_Shape 0" .iron-build/two.c ||
        { echo "[FAIL] two interfaces: Shape should have no order index"; fail=1; }
    grep -qx "#define IRON_SPLIT_ORDER_Iron_Named 1" .iron-build/two.c ||
        { echo "[FAIL] two interfaces: Named should keep its order index"; fail=1; }
else
    echo "[FAIL] two interfaces: does not build"; grep -m3 'error' build.log; fail=1
fi

[ "${fail}" -eq 0 ] && echo "unordered order index: ok"
exit "${fail}"
