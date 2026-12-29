#!/usr/bin/env bash
# Functions nothing can call are not emitted (#1123), through the real CLI:
# an unused function or method is absent from the generated C, while what a
# call, a function value, a lambda, a task, a drop block, an interface
# dispatcher or a test reaches is there and runs. Likewise a type nothing
# emitted uses (#1287).
#
# Usage: dead_functions_smoke.sh [IRONC_BIN]
set -euo pipefail
IRONC="${1:-./build/ironc}"
IRONC="$(cd "$(dirname "${IRONC}")" && pwd)/$(basename "${IRONC}")"
SANDBOX="$(mktemp -d)"
trap 'rm -rf "${SANDBOX}"' EXIT
cd "${SANDBOX}"
cat > reach.iron <<'IRON'
interface Shape {
    readonly func area() -> Int
}

object Square impl Shape {
    val side: Int

    readonly func area() -> Int {
        return self.side * self.side
    }

    readonly func never_called_method() -> Int {
        return 7
    }
}

object Res {
    val id: Int

    drop {
        println("drop {self.id}")
    }

    readonly func unused_res_method() -> Int {
        return self.id
    }
}

func never_called_free(x: Int) -> Int {
    return x + never_called_helper()
}

func never_called_helper() -> Int {
    return 1
}

func only_as_value(x: Int) -> Int {
    return x * 3
}

func apply(f: func(Int) -> Int, x: Int) -> Int {
    return f(x)
}

func from_lambda(x: Int) -> Int {
    return x + 100
}

func generic_id[T](x: T) -> T {
    return x
}

func main() {
    val shapes: [Shape] = [Square(3)]
    println("area {shapes[0].area()}")
    println("value {apply(only_as_value, 2)}")
    val g = func(x: Int) -> Int { return from_lambda(x) }
    println("lambda {g(1)}")
    println("generic {generic_id(5)}")
    {
        val r = Res(9)
        println("res {r.id}")
    }
}

test "reaches a test helper" {
    assert(only_in_test() == 4)
}

func only_in_test() -> Int {
    return 4
}
IRON
fail=0
want() { grep -qF -- "$1" .iron-build/reach.c || { echo "FAIL: missing in generated C: $1"; fail=1; }; }
lack() { ! grep -qF -- "$1" .iron-build/reach.c || { echo "FAIL: unexpected in generated C: $1"; fail=1; }; }
"${IRONC}" build --emit-c reach.iron >/dev/null 2>&1 || { "${IRONC}" build --emit-c reach.iron; exit 1; }
lack "never_called_free"
lack "never_called_helper"
lack "never_called_method"
lack "unused_res_method"
lack "only_in_test"
want "only_as_value"
want "from_lambda"
want "square_area"
want "res_drop"
out="$("${IRONC}" run reach.iron)"
expected="area 9
value 6
lambda 101
generic 5
res 9
drop 9"
[ "${out}" = "${expected}" ] || { echo "FAIL: program printed:"; echo "${out}"; fail=1; }
"${IRONC}" test reach.iron >test.log 2>&1 || { echo "FAIL: iron test"; cat test.log; fail=1; }

# Types nothing emitted uses are not emitted either, nor their drop / copy /
# to_string hooks, and the type tags count only the emitted types (#1287).
cat > types.iron <<'IRON'
object Unused {
    val name: String
    drop {
        println("drop unused")
    }
}

enum UnusedColor { Red, Green }

object OnlyInDeadCode {
    val items: [Int]
}

// Each interface signature alone keeps a different instance alive (#3127).
object Gb[T] { val v: T }
object Empty[T] {}
enum E3 { V1(Gb[Int]), N }
enum Listed { Item(Gb[Bool]) }
enum Returned { Item(Empty[Int]) }
enum Leaf { Item(Gb[String]) }
enum Nested { Item(Leaf) }
interface Reader {
    readonly func cnt(x: E3) -> Int
    readonly func count_list(xs: [Listed]) -> Int
    readonly func next_item() -> Returned
}

interface Visitor {
    readonly func visit(x: Nested) -> Int
}

object NeverBuilt impl Visitor {
    readonly func visit(x: Nested) -> Int { return 2 }
}

object Inner {
    val n: Int
}

object Outer {
    val inner: Inner
    drop {
        println("drop outer {self.inner.n}")
    }
}

interface Named {
    readonly func name() -> String
}

object Tagged impl Named {
    val label: String
    readonly func name() -> String {
        return self.label
    }
}

func dead_path() -> Int {
    val o = OnlyInDeadCode([1, 2])
    return o.items.len()
}

func main() {
    {
        val o = Outer(Inner(4))
        println("outer {o.inner.n}")
    }
    val n: Named = Tagged("t")
    println("named {n.name()}")
}
IRON
"${IRONC}" build --emit-c types.iron >/dev/null 2>&1 || { "${IRONC}" build --emit-c types.iron; exit 1; }
want_t() { grep -qF -- "$1" .iron-build/types.c || { echo "FAIL: missing in generated C: $1"; fail=1; }; }
lack_t() { ! grep -qF -- "$1" .iron-build/types.c || { echo "FAIL: unexpected in generated C: $1"; fail=1; }; }
lack_t "Iron_Unused"
lack_t "drop unused"
lack_t "Iron_UnusedColor"
lack_t "Iron_OnlyInDeadCode"
want_t "struct Iron_Outer {"
want_t "struct Iron_Inner {"
want_t "struct Iron_Tagged {"
tags="$(grep -c '^#define IRON_TAG_' .iron-build/types.c || true)"
max_tag="$(sed -n 's/^#define IRON_TAG_[A-Za-z0-9_]* \([0-9]*\)$/\1/p' .iron-build/types.c | sort -n | tail -1)"
[ -n "${max_tag}" ] && [ "${max_tag}" -eq "${tags}" ] || {
    echo "FAIL: type tags are not numbered 1..${tags} over the emitted types (max ${max_tag})"; fail=1; }
out="$("${IRONC}" run types.iron)"
expected="outer 4
drop outer 4
named t"
[ "${out}" = "${expected}" ] || { echo "FAIL: types.iron printed:"; echo "${out}"; fail=1; }
[ "${fail}" -eq 0 ] && echo "dead_functions_smoke: PASS"
exit "${fail}"
