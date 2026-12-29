#!/usr/bin/env bash
# The globals of a library in a program that uses its `.iron-stub` (#1612).
# The stub declares each `pub val` and `pub var`; they are the globals of
# the archive, which the program reads and writes by name. The library's
# initializers, those of its private globals too, run once before the
# program's own, and its globals are dropped after the program's. Each
# program is built against the stub and run, and compared with the same
# program built with the library's source in it.
# Usage: stub_globals.sh IRON_BIN
set -uo pipefail
IRON="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
BIN="$(dirname "${IRON}")"
IRONC="${BIN}/ironc"
export PATH="${BIN}:${PATH}"
WORK="$(mktemp -d -t iron-stub-globals-XXXXXX)"
trap 'rm -rf "${WORK}"' EXIT
fail() { echo "FAIL: $*"; exit 1; }
mkdir -p "${WORK}/lib/src"
cd "${WORK}/lib"

cat > iron.toml <<'TOML'
[package]
name = "wares-2"
version = "0.1.0"
type = "lib"
TOML

cat > src/lib.iron <<'IRON'
pub object Res {
    pub val name: String
    drop { println("drop {self.name}") }
}

func note(s: String) -> Int {
    println("init {s}")
    return 1
}

func size(n: Int) -> Int { return n + 1 }

// A constant, a list of constants, and a size a program may name.
pub val limit: Int = 9
pub val words = ["x", "y", "z"]
pub val N = comptime size(3)
// Initialized by code, with something to see when it runs.
pub var counter: Int = 5 + note("counter")
pub val label = "c{counter}"
pub var log: [String] = []
// Declared by destructuring: each name is a global of its own.
pub val (first, second) = (1, "two")
// No initializer.
pub var bare: Int
// Nothing in the library reads it.
pub val unread: Int = 70 + note("unread")
// Owns something to drop.
pub val res = Res("wares")
// Private: a program cannot name them, and they are initialized all the same.
var hidden: Int = 40
val names: [String] = ["a", "b"]
val quiet = note("quiet")

pub func bump() -> Int {
    counter = counter + 1
    hidden = hidden + 1
    log.push("bump")
    return counter + hidden + names.len()
}
pub func counter_now() -> Int { return counter }
pub func bare_now() -> Int { return bare }

// One owner: a program reads it and does not give it a second one (#3832).
pub nocopy object Badge {
    pub val id: Int
}
pub val badge = Badge(7)

// For the borrow and thread rules of a program that names the globals.
pub object Item {
    pub var n: Int
    pub init(n: Int) { self.n = n }
}
pub interface Shape {
    func area() -> Int
    func each(f: func() -> Void)
}
pub object Sq impl Shape {
    pub var s: Int
    pub init(s: Int) { self.s = s }
    pub func area() -> Int { return self.s }
    pub func each(f: func() -> Void) {
        f()
        println("{self.s}")
    }
}
pub var shape: Shape = Sq(2)
pub var items: [Item] = [Item(1), Item(2)]
pub val steady: [Int] = [1, 2, 3]
pub func add_item() { items.push(Item(counter)) }
pub func clear_items() { items = [] }
pub func touch_item() { if items.len() > 0 { items[0].n = 7 } }
pub func count_only() { counter = counter + 1 }
pub func reshape() { shape = Sq(9) }
// A constant handle: the object behind it is written.
pub object Holder {
    pub var x: Int
    pub init() { self.x = 1 }
}
pub val handle: shared Holder = shared Holder()
pub func handle_bump() { handle.x = handle.x + 1 }
// The same, declared by destructuring, beside a number.
pub val (twin, twin_n) = (shared Holder(), 4)
pub func twin_bump() { twin.x = twin.x + 1 }
pub func twin_now() -> Int { return twin.x }
// A text a function of the library replaces: a view of its bytes reads
// the buffer the old text had (#2840).
pub var motto: String = "a motto that is long enough to live on the heap"
pub func remotto() { motto = "motto number {counter} that is long enough for the heap" }
IRON
# A function that writes many globals, most of them numbers: the list
# among them is still one it changes.
{
    for i in $(seq 10 69); do echo "pub var n${i}: Int = 0"; done
    echo "pub func write_many() {"
    for i in $(seq 10 69); do echo "    n${i} = n${i} + 1"; done
    echo "    zitems.push(Item(1))"
    echo "}"
    echo "pub var zitems: [Item] = [Item(1), Item(2)]"
} >> src/lib.iron

# One consumer; the program is in $1.iron.
pack() {   # $1: name
    {
        printf '%s\n' "-- @file: \"wares-2.iron-stub\" @line: 1 @lines: $(wc -l < lib/target/wares-2.iron-stub | tr -d ' ')"
        cat lib/target/wares-2.iron-stub
        printf '%s\n' '-- @file: "app.iron" @line: 1'
        cat "$1.iron"
    } > "$1.packed.iron"
}

for mode in dev release; do
    flag=""; [ "${mode}" = release ] && flag="--release"
    cd "${WORK}/lib"
    rm -rf target .iron-build
    iron build ${flag} > build.log 2>&1 || { cat build.log; fail "${mode}: library build"; }
    STUB="${WORK}/lib/target/wares-2.iron-stub"
    [ -f "${STUB}" ] || fail "${mode}: no stub written"
    cd "${WORK}"

    # What the stub declares: each pub global with its type, no initializer
    # but the value of an integer constant; no private global; the
    # library's initialization.
    for line in 'pub val limit: Int = 9' 'pub val words: [String]' 'pub val N: Int = 4' \
                'pub var counter: Int' 'pub val label: String' 'pub var log: [String]' \
                'pub var bare: Int' 'pub val handle: shared Holder' \
                'pub val unread: Int' 'pub val res: Res' 'pub val first: Int' 'pub val second: String' \
                'pub val twin: shared Holder' 'pub val twin_n: Int' 'func __iron_library_init_wares_2d2() {'; do
        grep -qxF "${line}" "${STUB}" || { cat "${STUB}"; fail "${mode}: the stub lacks \`${line}\`"; }
    done
    for name in hidden names quiet; do
        if grep -qE "^(pub )?(val|var) ${name}\b" "${STUB}"; then fail "${mode}: the stub declares the global ${name}"; fi
    done

    # The archive defines the pub globals for its consumers and keeps the
    # private ones to itself.
    # nm's letter for a defined external datum: B, D or R on ELF; Mach-O
    # also says S (a section other than text, data and bss, where a
    # zero-initialized global goes) and C (common). On macOS `counter` was
    # S and the test failed (#1904).
    syms="$(nm lib/target/libwares-2.a 2>/dev/null)"
    for name in limit words N counter label log bare unread res shape items steady handle first second twin twin_n; do
        grep -qE " [BDRSC] _?Iron_g_${name}$" <<< "${syms}" ||
            fail "${mode}: the archive does not define Iron_g_${name} for its consumers"
    done
    for name in hidden names quiet; do
        if grep -qE " [A-Z] _?Iron_g_${name}$" <<< "${syms}"; then
            fail "${mode}: the archive exports the global ${name}"
        fi
    done
    grep -qE " T _?iron_library_init_wares_2d2$" <<< "${syms}" ||
        fail "${mode}: the archive does not define iron_library_init_wares_2d2"

    n=0
    run_case() {   # $1: name; the program is on stdin
        local name="$1"
        cat > "${name}.iron"
        pack "${name}"
        cat lib/src/lib.iron "${name}.iron" > vendored.iron
        "${IRONC}" build ${flag} vendored.iron -o "${name}-src" > build.log 2>&1 ||
            { cat build.log; fail "${mode} ${name}: building with the source"; }
        want="$("./${name}-src")" || fail "${mode} ${name}: running with the source"
        "${IRONC}" build ${flag} --packed-source "${name}.packed.iron" -Llib/target -lwares-2 -o "${name}-stub" > build.log 2>&1 ||
            { cat build.log; fail "${mode} ${name}: building against the stub"; }
        got="$("./${name}-stub")" || fail "${mode} ${name}: running against the stub"
        [ "${got}" = "${want}" ] ||
            fail "${mode} ${name}: against the stub it prints
${got}
with the source
${want}"
        [ -n "${want}" ] || fail "${mode} ${name}: the program prints nothing"
        n=$((n + 1))
    }

    # Every kind of global, read.
    run_case read <<'IRON'
func main() {
    println("{limit} {words.len()} {words[2]} {N} {counter} {label} {log.len()}")
    println("{bare} {unread} {res.name} {handle.x}")
    println("{first} {second} {twin.x} {twin_n}")
    twin_bump()
    println("{twin_now()} {twin.x}")
}
IRON

    # A constant of the library as the size of a fixed array.
    run_case size <<'IRON'
func main() {
    val a: [Int; N] = [1, 2, 3, 4]
    val b: [Int; limit] = [1, 1, 1, 1, 1, 1, 1, 1, 1]
    println("{a.len()} {b.len()}")
}
IRON

    # The library and the program read and write the same variable.
    run_case write <<'IRON'
func main() {
    println("{bump()} {counter}")
    counter = 50
    println("{counter_now()} {bump()} {counter}")
    bare = 7
    println("{bare_now()}")
    log.push("app")
    println("{log.len()} {log[0]} {log[2]}")
}
IRON

    # The library's globals are initialized before the program's, which may
    # read them, and dropped after the program's.
    run_case order <<'IRON'
func mark(s: String) -> Int {
    println("init {s}")
    return 100
}
val mine = Res("app")
val start = counter + bump() + mark("start")
func main() {
    println("{start} {counter} {mine.name} {res.name}")
}
IRON

    # A program that names no global of the library still has them
    # initialized: the library's functions read them.
    run_case unnamed <<'IRON'
func main() {
    println("{bump()} {counter_now()}")
}
IRON

    # A program with no global of its own, in a function other than main.
    run_case lambda <<'IRON'
func main() {
    val add = func(k: Int) -> Int { return k + counter + limit }
    println("{add(1)}")
    for w in words { println(w) }
}
IRON

    # What a program may not do is rejected as with the source.
    reject() {   # $1: name, $2: error code; the program is on stdin
        local name="$1"
        cat > "${name}.iron"
        pack "${name}"
        cat lib/src/lib.iron "${name}.iron" > vendored.iron
        if "${IRONC}" check --packed-source "${name}.packed.iron" > check.log 2>&1; then
            fail "${mode} ${name}: accepted against the stub"
        fi
        grep -q "error\[$2\]" check.log || { cat check.log; fail "${mode} ${name}: no $2 against the stub"; }
        n=$((n + 1))
    }
    reject assign_val E0203 <<'IRON'
func main() {
    limit = 3
}
IRON
    reject private E0200 <<'IRON'
func main() {
    println("{hidden}")
}
IRON
    reject destructured_assign E0203 <<'IRON'
func main() {
    first = 3
}
IRON

    # The borrow and thread rules see the library's globals as they see
    # the program's own: what the source build rejects, the stub build
    # rejects with the same code.
    verdict() {   # $1: name, $2: the code both builds report, or `ok`; the program is on stdin
        local name="$1"
        cat > "${name}.iron"
        pack "${name}"
        cat lib/src/lib.iron "${name}.iron" > vendored.iron
        "${IRONC}" check --borrow-check=on vendored.iron > source.log 2>&1
        "${IRONC}" check --borrow-check=on --packed-source "${name}.packed.iron" > stub.log 2>&1
        local src stub
        src="$(grep -o 'error\[E[0-9]*\]' source.log | sort -u | tr '\n' ' ')"
        stub="$(grep -o 'error\[E[0-9]*\]' stub.log | sort -u | tr '\n' ' ')"
        local want=""; [ "$2" = ok ] || want="error[$2] "
        [ "${src}" = "${want}" ] || { cat source.log; fail "${mode} ${name}: with the source: ${src:-accepted}, not $2"; }
        [ "${stub}" = "${want}" ] || { cat stub.log; fail "${mode} ${name}: against the stub: ${stub:-accepted}, not $2"; }
        n=$((n + 1))
    }
    verdict second_owner E0286 <<'IRON'
val mine = badge
func main() { println("{mine.id}") }
IRON
    verdict second_owner_read ok <<'IRON'
val id = badge.id
func main() { println("{id}") }
IRON
    verdict loop_replaced E0377 <<'IRON'
func main() {
    for it in items {
        clear_items()
        println("{it.n}")
    }
}
IRON
    verdict loop_grown_through_own E0377 <<'IRON'
func more() { add_item() }
func main() {
    for it in items {
        more()
        println("{it.n}")
    }
}
IRON
    verdict loop_other_global ok <<'IRON'
func main() {
    for it in items {
        count_only()
        println("{it.n} {counter}")
    }
}
IRON
    verdict loop_constant ok <<'IRON'
func main() {
    for k in steady {
        add_item()
        println("{k}")
    }
}
IRON
    verdict receiver_replaced E0377 <<'IRON'
func main() {
    shape.each(func() { reshape() })
}
IRON
    verdict receiver_kept ok <<'IRON'
func main() {
    shape.each(func() { count_only() })
}
IRON
    verdict task_reads_written E0380 <<'IRON'
func main() {
    val workers = Pool("p", 2)
    val h = spawn("w", workers) { return items.len() }
    clear_items()
    println("{await h}")
}
IRON
    verdict task_reads_var E0380 <<'IRON'
func main() {
    val workers = Pool("p", 2)
    val h = spawn("w", workers) { return counter }
    count_only()
    println("{await h}")
}
IRON
    verdict task_writes E0380 <<'IRON'
func main() {
    val workers = Pool("p", 2)
    val h = spawn("w", workers) {
        counter = counter + 1
        return 1
    }
    println("{await h} {counter}")
}
IRON
    verdict task_reads_handle E0380 <<'IRON'
func main() {
    val workers = Pool("p", 2)
    val h = spawn("w", workers) { return handle.x }
    handle_bump()
    println("{await h}")
}
IRON
    verdict task_reads_twin E0380 <<'IRON'
func main() {
    val workers = Pool("p", 2)
    val h = spawn("w", workers) { return twin.x }
    twin_bump()
    println("{await h}")
}
IRON
    verdict task_calls_twin_reader E0380 <<'IRON'
func main() {
    val workers = Pool("p", 2)
    val h = spawn("w", workers) { return twin_now() }
    twin_bump()
    println("{await h}")
}
IRON
    verdict task_reads_twin_number ok <<'IRON'
func main() {
    val workers = Pool("p", 2)
    val h = spawn("w", workers) { return twin_n + first }
    twin_bump()
    println("{await h}")
}
IRON
    # A view of a global of the library, read after a function of the
    # library changed the global: an error of every build (#2840), with
    # the source and against the stub, which says what the function writes.
    every_build() {   # $1: name; the program is on stdin
        local name="$1"
        cat > "${name}.iron"
        pack "${name}"
        cat lib/src/lib.iron "${name}.iron" > vendored.iron
        "${IRONC}" check vendored.iron > source.log 2>&1
        "${IRONC}" check --packed-source "${name}.packed.iron" > stub.log 2>&1
        local src stub
        src="$(grep -o 'error\[E[0-9]*\]' source.log | sort -u | tr '\n' ' ')"
        stub="$(grep -o 'error\[E[0-9]*\]' stub.log | sort -u | tr '\n' ' ')"
        [ "${src}" = "error[E0377] " ] || { cat source.log; fail "${mode} ${name}: a default check with the source: ${src:-accepted}, not E0377"; }
        [ "${stub}" = "error[E0377] " ] || { cat stub.log; fail "${mode} ${name}: a default check against the stub: ${stub:-accepted}, not E0377"; }
        n=$((n + 1))
    }
    every_build view_list_grown <<'IRON'
func main() {
    val v = items.view()
    for i in range(100) { add_item() }
    println("{v[0].n}")
}
IRON
    every_build view_text_replaced <<'IRON'
func main() {
    val b = motto.bytes()
    remotto()
    println("{b[0]}")
}
IRON
    every_build view_text_replaced_by_function_given <<'IRON'
func run(f: func() -> Void) { f() }
func main() {
    val b = motto.bytes()
    run(remotto)
    println("{b[0]}")
}
IRON
    verdict view_text_replaced_checked E0377 <<'IRON'
func main() {
    val b = motto.bytes()
    remotto()
    println("{b[0]}")
}
IRON
    verdict view_text_read ok <<'IRON'
func main() {
    val b = motto.bytes()
    count_only()
    println("{b[0]} {counter_now()}")
}
IRON
    verdict loop_many_written E0377 <<'IRON'
func main() {
    for it in zitems {
        write_many()
        println("{it.n}")
    }
}
IRON
    verdict task_reads_constant ok <<'IRON'
func main() {
    val workers = Pool("p", 2)
    val h = spawn("w", workers) { return steady.len() + limit }
    add_item()
    println("{await h}")
}
IRON

    # A function that only writes a number into an element does not replace
    # the list: the stub lists what it does to each global (#1770).
    cat > loop_element.iron <<'IRON'
func main() {
    for it in items {
        touch_item()
        println("{it.n}")
    }
}
IRON
    pack loop_element
    cat lib/src/lib.iron loop_element.iron > vendored.iron
    "${IRONC}" check --borrow-check=on vendored.iron > source.log 2>&1 ||
        { cat source.log; fail "${mode} loop_element: rejected with the source"; }
    if ! "${IRONC}" check --borrow-check=on --packed-source loop_element.packed.iron > stub.log 2>&1; then
        cat stub.log
        fail "${mode} loop_element: rejected against the stub"
    fi
    n=$((n + 1))

    # A second library with a private global named as a `pub` constant of
    # the first. Its stub names the global in what its functions read and
    # write, and the only declaration of that name is the other library's:
    # the name stands for both, so a task that reads it while the library
    # may write it is rejected, as it was before a stub declared globals.
    mkdir -p tally/src
    printf '[package]\nname = "tally"\nversion = "0.1.0"\ntype = "lib"\n' > tally/iron.toml
    cat > tally/src/lib.iron <<'IRON'
var limit: Int = 0
pub func raise() { limit = limit + 1 }
pub func raised() -> Int { return limit }
IRON
    (cd tally && rm -rf target .iron-build && iron build ${flag} > build.log 2>&1) ||
        { cat tally/build.log; fail "${mode}: building the second library"; }
    two() {   # $1: name; the program is on stdin
        cat > "$1.iron"
        {
            for stub in lib/target/wares-2.iron-stub tally/target/tally.iron-stub; do
                printf '%s\n' "-- @file: \"$(basename "${stub}")\" @line: 1 @lines: $(wc -l < "${stub}" | tr -d ' ')"
                cat "${stub}"
            done
            printf '%s\n' '-- @file: "app.iron" @line: 1'
            cat "$1.iron"
        } > "$1.packed.iron"
    }
    two other_private_read <<'IRON'
func main() {
    val workers = Pool("p", 2)
    val h = spawn("w", workers) { return raised() }
    raise()
    println("{await h}")
}
IRON
    if "${IRONC}" check --borrow-check=on --packed-source other_private_read.packed.iron > stub.log 2>&1; then
        fail "${mode} other_private_read: a task reads a private global of a library that the library writes; accepted"
    fi
    grep -q 'error\[E0380\]' stub.log || { cat stub.log; fail "${mode} other_private_read: no E0380"; }
    # The constant of the first library is still a constant to a task.
    two other_constant_read <<'IRON'
func main() {
    val workers = Pool("p", 2)
    val h = spawn("w", workers) { return limit }
    raise()
    println("{await h}")
}
IRON
    "${IRONC}" check --borrow-check=on --packed-source other_constant_read.packed.iron > stub.log 2>&1 ||
        { cat stub.log; fail "${mode} other_constant_read: rejected"; }
    "${IRONC}" build ${flag} --packed-source other_constant_read.packed.iron -Llib/target -lwares-2 -Ltally/target -ltally -o two-bin > build.log 2>&1 ||
        { cat build.log; fail "${mode} other_constant_read: build"; }
    out="$(./two-bin)"; grep -qx 9 <<< "${out}" || fail "${mode} other_constant_read: wrong output"
    n=$((n + 2))

    # A test build runs the library's initialization too.
    cat > tests.iron <<'IRON'
test "the library's globals are initialized" {
    assert_eq(counter, 6)
    assert_eq(label, "c6")
    assert_eq(bump(), 50)
}
IRON
    pack tests
    "${IRONC}" build ${flag} --test --packed-source tests.packed.iron -Llib/target -lwares-2 -o tests-bin > build.log 2>&1 ||
        { cat build.log; fail "${mode}: building the tests against the stub"; }
    ./tests-bin > tests.log 2>&1 || { cat tests.log; fail "${mode}: the tests against the stub fail"; }
    n=$((n + 1))
    echo "${mode}: ${n} programs"
done

echo "stub_globals OK"
