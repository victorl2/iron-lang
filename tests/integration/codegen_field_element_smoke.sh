#!/usr/bin/env bash
# One element of an array of fixed size, or of a bounded vector, that is a
# field of an object is read where it lies (#3593): the generated C copies
# neither the array nor the object the field is in. Where something between
# the field and the subscript may write the field, the value it had is read.
#
# Usage: codegen_field_element_smoke.sh [IRONC_BIN]
set -euo pipefail
IRONC="${1:-./build/ironc}"
IRONC="$(cd "$(dirname "${IRONC}")" && pwd)/$(basename "${IRONC}")"
SANDBOX="$(mktemp -d)"
trap 'rm -rf "${SANDBOX}"' EXIT
cd "${SANDBOX}"
cat > field.iron <<'IRON'
nocopy object Table {
    val kind: [Int; 5]
    var edge: [Int; 5]
    var some: [Int; <=5]
    var seen: Int
    init() {
        self.kind = [10, 11, 12, 13, 14]
        self.edge = [20, 21, 22, 23, 24]
        self.some = [30, 31, 32]
        self.seen = 0
    }
    readonly func here(i: Int) -> Int { return self.kind[i] }
}
object Plain {
    var part: [Bool; 5]
    var rows: [[Int; 5]]
    init() {
        self.part = [true, false, true, false, true]
        self.rows = [[1, 2, 3, 4, 5]]
    }
}
object Flags {
    var part: [Bool; 5]
    init() { self.part = [true, true, true, true, true] }
}
var g_plain = Plain()
func one(b: Bool) -> Int {
    if b { return 1 }
    return 0
}

-- Read in place.
func place_lent(t: Table, n: Int) -> Int {
    var sum = 0
    for i in range(n) { sum += t.kind[i % 5] + t.edge[i % 5] + t.some[i % 3] }
    return sum
}
func place_var(var t: Table, n: Int) -> Int {
    var sum = 0
    for i in range(n) { sum += t.edge[i % 5] + t.some[i % 3] }
    t.seen = n
    return sum
}
func place_handle(t: shared Table, n: Int) -> Int {
    var sum = 0
    for i in range(n) { sum += t.kind[i % 5] }
    return sum
}
func place_local(n: Int) -> Int {
    var p = Plain()
    p.part[n % 5] = false
    var sum = 0
    for i in range(n) { if p.part[i % 5] { sum += 1 } }
    return sum
}

-- The element as it was before the write.
func swap(var t: Table, i: Int, j: Int) {
    val before = t.edge[i]
    t.edge[i] = t.edge[j]
    t.edge[j] = before
}
func change(var t: Table, i: Int) -> Int {
    t.edge = [90, 91, 92, 93, 94]
    return i
}
func before_change(var t: Table) -> Int {
    val old = t.edge[1]
    val i = change(t, 2)
    return old * 100 + t.edge[i]
}
func whole_before(var t: Table) -> Int {
    val all = t.edge
    t.edge[1] = 5
    return all[1] * 100 + t.edge[1]
}
func change_global() -> Int {
    g_plain.part = [false, false, false, false, false]
    g_plain.rows[0] = [6, 7, 8, 9, 10]
    return 2
}
func global_before() -> Int {
    val old = g_plain.part[2]
    val row = g_plain.rows[0][2]
    val i = change_global()
    return one(old) * 1000 + row * 100 + g_plain.rows[0][i] + one(g_plain.part[i])
}
func in_loop(var t: Table) -> Int {
    var last = 0
    for i in range(5) {
        val x = t.edge[i]
        t.edge[(i + 1) % 5] = x + 1
        last = last * 3 + x
    }
    return last
}
func captured() -> Int {
    var p = Flags()
    val clear = func() { p.part = [false, false, false, false, false] }
    val was = p.part[4]
    clear()
    return one(was) * 10 + one(p.part[4])
}

// A captured name has no variable of its own in the C function.
object Row {
    var edge: [Int; 5]
    init() { self.edge = [20, 21, 22, 23, 24] }
}
func array_in_turns(k: Int) -> Int {
    val a: [Int; 4] = [k, k + 1, k + 2, k + 3]
    var out = [0, 0, 0, 0, 0, 0, 0, 0]
    for i in range(8) parallel { out[i] = a[i % 4] }
    return out[0] * 1000 + out[3] * 100 + out[5] * 10 + out[7]
}
func field_in_turns(t: Row) -> Int {
    var out = [0, 0, 0, 0, 0]
    for i in range(5) parallel { out[i] = t.edge[4 - i] - t.edge[i] }
    return out[0] * 1000 + out[1] * 100 + out[4]
}
func in_closure(t: Row, i: Int) -> Int {
    val f = func(j: Int) -> Int { return t.edge[(i + j) % 5] }
    return f(1) * 100 + f(2)
}
func in_task(k: Int) -> Int {
    val t = Row()
    val h = spawn("edge") { return t.edge[k % 5] }
    return await h
}
func changed_in_closure() -> Int {
    var t = Row()
    val f = func(j: Int) -> Int {
        val before = t.edge[j % 5]
        t = Row()
        t.edge[j % 5] = 77
        return before * 100 + t.edge[j % 5]
    }
    return f(1)
}

func main(args: [String]) {
    val t = Table()
    println("{array_in_turns(3)} {field_in_turns(Row())} {in_closure(Row(), 1)} {in_task(7)} {changed_in_closure()}")
    println("{place_lent(t, 9)} {t.here(3)}")
    var v = Table()
    println("{place_var(v, 7)} {v.seen}")
    println("{place_handle(shared Table(), 8)} {place_local(9)}")
    swap(v, 0, 4)
    println("{v.edge[0]} {v.edge[4]}")
    println("{whole_before(v)}")
    println("{before_change(v)}")
    println("{in_loop(v)}")
    println("{global_before()}")
    println("{captured()}")
    println("{place_lent(t, 1)} {t.some[2 + args.len()]}")
    println("{t.some[3 + args.len()]}")
}
IRON
cat > expected <<'E2'
3646 4196 2223 22 2177
581 13
367 7
93 4
24 20
2105
592
10948
1308
10
60 32
E2
fail=0
"${IRONC}" build --release --emit-c field.iron >/dev/null 2>&1
body() { awk -v f=" Iron_$1\\\\(.*\\\\{\$" '$0 ~ f { on = 1 } on { print } on && /^}/ { exit }' .iron-build/field.c; }
for fn in place_lent place_var place_handle place_local table_here; do
    # The loop, or all of a function without one.
    b="$(body "${fn}" | awk '/while \(1\)/ { n = 0; t = "" } { t = t $0 "\n" } END { printf "%s", t }')"
    [ -n "${b}" ] || { echo "FAIL: no C function for ${fn}"; fail=1; }
    # The array as a value, or the object as one.
    if grep -E '[.>](kind|edge|some|part);|= \(?\*?_v1\)?;|_v[0-9]+ = _v3;' <<< "${b}"; then
        echo "FAIL: ${fn} copies an array to read an element"; fail=1
    fi
done
for mode in "" --release "--borrow-check=on"; do
    # shellcheck disable=SC2086
    "${IRONC}" build ${mode} field.iron -o field >/dev/null 2>&1 || { echo "FAIL: build ${mode}"; fail=1; }
    ./field > got 2> err && { echo "FAIL: the index past the end did not stop"; fail=1; }
    diff expected got || { echo "FAIL: the output of a build ${mode}"; fail=1; }
    grep -q 'index' err || { echo "FAIL: no message for the index"; cat err; fail=1; }
done
[ "${fail}" -eq 0 ] && echo "codegen_field_element_smoke: PASS"
exit "${fail}"
