#!/usr/bin/env bash
# A view a function takes of its String, fixed array or bounded vector
# parameter is a view of the caller's argument (#2781).
#
# A String of 23 bytes or less, an array of fixed size and a bounded vector
# keep their bytes in the value. Such a parameter was passed by value, so
# the view was one of the callee's copy, gone when the function returned. A
# default build printed the right text for most programs by luck (the bytes
# were still on the stack), and neither valgrind nor AddressSanitizer in its
# default mode watches that part of the stack. This test
#   - reads the generated C: a parameter of such a type, in a function that
#     hands out a view, is a pointer to the caller's place, the function
#     copies the value on entry and takes the view at the pointer, and each
#     way of calling it (by name, a method, through an interface, through a
#     function value) passes the address of the place;
#   - builds tests/conventional/accept/strings/view_of_parameter.iron with
#     AddressSanitizer, runs it with the detection of a use of the stack
#     after a return, and compares what it prints with the expected text
#     (before the change the first row stopped with stack-use-after-return).
#
# Usage: view_of_parameter_place.sh [IRONC_BIN] [SOURCE_DIR]
set -euo pipefail
IRONC="${1:-./build/ironc}"
IRONC="$(cd "$(dirname "${IRONC}")" && pwd)/$(basename "${IRONC}")"
SRC="$(cd "${2:-$(dirname "$0")/../..}" && pwd)"
# shellcheck source=tests/support/borrow_mode.sh
. "${SRC}/tests/support/borrow_mode.sh"
build_unchecked
FIXTURE="${SRC}/tests/conventional/accept/strings/view_of_parameter"
SANDBOX="$(mktemp -d)"
trap 'rm -rf "${SANDBOX}"' EXIT
cd "${SANDBOX}"
cat > forms.iron <<'IRON'
interface Window {
    readonly func of(s: String) -> Bytes
}

object Rest impl Window {
    val n: Int
    readonly func of(s: String) -> Bytes {
        var i = 0
        while i < self.n and i < s.len() { i += 1 }
        return s.bytes().slice(i, s.len())
    }
}

object Row {
    val name: String
    val cells: [Int; 4]
}

func tail(s: String) -> Bytes {
    val b = s.bytes()
    var i = 0
    while i < b.len() and b[i] == 32 { i += 1 }
    return b.slice(i, b.len())
}

func outer(s: String) -> Bytes {
    var k = 0
    while k < 2 { k += 1 }
    return tail(s)
}

func into(s: String, var out: Bytes) {
    var i = 0
    while i < s.len() and s.bytes()[i] == 32 { i += 1 }
    out = s.bytes().slice(i, s.len())
}

func last_two(a: [Int; 4]) -> View[Int] {
    var i = 0
    while i < 2 and a[i] > 0 { i += 1 }
    return a.view().slice(i, 4)
}

func from_second(a: [Int; <=4]) -> View[Int] {
    var i = 0
    while i < 1 and a.len() > 1 { i += 1 }
    return a.view().slice(i, a.len())
}

func count(s: String) -> Int {
    return s.len()
}

func apply(f: func(String) -> Bytes, s: String) -> Int {
    return f(s).len()
}

func main() {
    val row = Row("  ab{1}", [1, 2, 3, 4])
    val names = ["  cd{2}", "  ef{3}"]
    val b = tail(row.name)
    val c = outer(names[1])
    var d = "zz".bytes()
    into(row.name, d)
    val v = last_two(row.cells)
    var bv: [Int; <=4] = []
    bv.push(7)
    bv.push(8)
    val w = from_second(bv)
    val windows: [Window] = [Rest(2)]
    val e = windows[0].of(row.name)
    println("{b.to_string()} {c.to_string()} {d.to_string()} {v[0]} {w[0]} {e.to_string()}")
    println("{count(row.name)} {apply(tail, names[0])}")
}
IRON
fail=0
want() { grep -qF -- "$1" .iron-build/forms.c || { echo "FAIL: missing in generated C: $1"; fail=1; }; }
lack() { ! grep -qF -- "$1" .iron-build/forms.c || { echo "FAIL: unexpected in generated C: $1"; fail=1; }; }
"${IRONC}" build --emit-c forms.iron >/dev/null 2>&1
# The callee: a pointer to the caller's place, the value copied on entry,
# the view taken at the pointer.
want 'Iron_View_uint8_t Iron_tail(Iron_String const *_iron_src_1) {'
want 'Iron_String _v1 = *_iron_src_1;'
want 'iron_string_bytes(((Iron_String *)_iron_src_1))'
want 'void Iron_into(Iron_String const *_iron_src_1, Iron_View_uint8_t *_v2)'
want 'Iron_View_int64_t Iron_last_two(Iron_BVec_int64_t_4 const *_iron_src_1) {'
want 'Iron_View_int64_t Iron_from_second(Iron_BVec_int64_t_4 const *_iron_src_1) {'
want 'Iron_View_uint8_t Iron_rest_of(Iron_Rest _v1, Iron_String const *_iron_src_2) {'
want 'static inline Iron_View_uint8_t Iron__iron_dispatch6_Window_of(Iron_Window self, Iron_String const *s)'
# A function that hands out no view takes its String by value, as before.
want 'int64_t Iron_count(Iron_String _v1)'
lack 'iron_string_bytes(&_v1)'
# The callers: the address of the place, never of a copy made for the call.
want 'Iron_tail(&((*&'
want 'Iron_tail(((Iron_String *)_iron_src_1))'
want '.items[iron_bounds_idx('
want '(Iron_View_uint8_t (*)(void*, Iron_String const *))'
lack 'Iron_tail(_v'
out="$("${IRONC}" run forms.iron)"
want_out="ab1 ef3 ab1 3 8 ab1
5 3"
[ "${out}" = "${want_out}" ] || { echo "FAIL: forms.iron printed: ${out}"; fail=1; }

# The variable of a `for` loop is the element as the round read it: a view
# of it is a view of the variable, which a change of the element by a later
# operand, by the callee or by a function the callee runs does not reach.
# (The checker rejects these loops; a default build runs them.)
cat > rounds.iron <<'IRON'
var g_names: [String] = []

func short(n: Int) -> String { return "s{n}" }
func long(n: Int) -> String { return "a name long enough to be kept on the heap {n}" }

func swap(n: Int) -> Int {
    g_names[0] = short(n)
    g_names[1] = long(n)
    return 0
}

func from(s: String, n: Int) -> Bytes {
    var i = 0
    while i < n { i += 1 }
    return s.bytes().slice(i, s.len())
}

func swapped(s: String) -> Bytes {
    val b = s.bytes()
    val k = swap(7)
    return b.slice(k, b.len())
}

func between(s: String, f: func() -> Int) -> Bytes {
    val b = s.bytes()
    val k = f()
    return b.slice(k, b.len())
}

func main() {
    g_names.push(short(1))
    g_names.push(long(1))
    for t in g_names {
        val b = from(t, swap(5))
        println(b.to_string())
    }
    swap(1)
    for t in g_names {
        val b = swapped(t)
        println(b.to_string())
    }
    var local = [short(2), long(2)]
    for t in local {
        val b = between(t, func() -> Int {
            local[0] = short(9)
            local[1] = long(9)
            return 0
        })
        println(b.to_string())
    }
}
IRON
out="$("${IRONC}" run rounds.iron 2>&1)"
want_out="s1
a name long enough to be kept on the heap 5
s1
a name long enough to be kept on the heap 7
s2
a name long enough to be kept on the heap 9"
[ "${out}" = "${want_out}" ] || { echo "FAIL: rounds.iron printed: ${out}"; fail=1; }

# The fixture under AddressSanitizer, when the toolchain links it.
cat > hello.iron <<'IRON'
func main() { println("hello") }
IRON
if IRON_CFLAGS="-fsanitize=address" "${IRONC}" build hello.iron -o hello.bin >/dev/null 2>&1 &&
   [ "$(./hello.bin 2>/dev/null)" = "hello" ]; then
    cp "${FIXTURE}.iron" view_of_parameter.iron
    IRON_CFLAGS="-fsanitize=address -O0 -g" "${IRONC}" build view_of_parameter.iron \
        -o view_of_parameter.bin >/dev/null 2>build.err ||
        { echo "FAIL: view_of_parameter.iron does not build with AddressSanitizer"; cat build.err; fail=1; }
    if [ -x view_of_parameter.bin ]; then
        ASAN_OPTIONS="detect_leaks=0:detect_stack_use_after_return=1" \
            ./view_of_parameter.bin > got.txt 2> asan.err ||
            { echo "FAIL: view_of_parameter.bin exited $?"; head -20 asan.err; fail=1; }
        cmp -s got.txt "${FIXTURE}.expected" ||
            { echo "FAIL: view_of_parameter.iron under AddressSanitizer prints other text"; fail=1; }
    fi
else
    echo "note: AddressSanitizer does not link here; the generated C was checked"
fi
[ "${fail}" -eq 0 ] && echo "view_of_parameter_place: PASS"
exit "${fail}"
