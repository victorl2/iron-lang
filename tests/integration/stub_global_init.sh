#!/usr/bin/env bash
# The initializers of a library's globals run in every program that uses
# its `.iron-stub` (#1733). On a compiler without the library's
# initialization each global of the library read as zero bytes in such a
# program, with no diagnostic. Covered here, beside stub_globals.sh:
#   - the program of the issue: a library whose globals are all private;
#   - a library with no global at all, whose stub still ends with its
#     initialization;
#   - two libraries whose names differ in `-` and `_` only, in one program;
#   - a library built over another library's stub: the program names the
#     two stubs and both are initialized once, the lower one first,
#     and dropped in the reverse order;
#   - a test binary over a library with private globals only.
# Each program is built against the stub and run, and compared with the
# same program built with the libraries' source in it.
# Usage: stub_global_init.sh IRON_BIN
set -uo pipefail
IRON="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
BIN="$(dirname "${IRON}")"
IRONC="${BIN}/ironc"
export PATH="${BIN}:${PATH}"
WORK="$(mktemp -d -t iron-stub-global-init-XXXXXX)"
trap 'rm -rf "${WORK}"' EXIT
fail() { echo "FAIL: $*"; exit 1; }
cd "${WORK}"

# A library package; its source is on stdin.
lib_source() {   # $1: package name
    mkdir -p "$1/src"
    printf '[package]\nname = "%s"\nversion = "0.1.0"\ntype = "lib"\n' "$1" > "$1/iron.toml"
    cat > "$1/src/lib.iron"
}
lib_build() {   # $1: package name; $2: flag
    (cd "$1" && rm -rf target .iron-build && iron build $2 > build.log 2>&1) ||
        { cat "$1/build.log"; fail "${mode}: building the library $1"; }
    [ -f "$1/target/$1.iron-stub" ] || fail "${mode}: no stub written for $1"
}
# A library supplies its initialization, never the entry point (#1757).
# Check both ways of building an archive before linking a consumer.
lib_source entry <<'IRON'
var c: Int = 5
pub func get() -> Int { return c }
func main() { println("lib main") }
IRON
if (cd entry && iron build > build.log 2>&1); then fail "library with main built"; fi
grep -qF 'a library cannot define `func main`' entry/build.log ||
    { cat entry/build.log; fail "no diagnostic for library main"; }
[ ! -e entry/target/libentry.a ] && [ ! -e entry/target/entry.iron-stub ] ||
    fail "wrote a library with main"

for decl in 'func main() {}' 'pub func main(args: [String]) {}' 'func main[T](x: T) {}'; do
    echo "${decl}" > direct.iron
    if "${IRONC}" build --emit-archive --pkg-name entry direct.iron -o libentry.a > build.log 2>&1; then
        fail "built archive with ${decl}"
    fi
    grep -qF 'a library cannot define `func main`' build.log &&
        grep -qF 'direct.iron:1:' build.log || { cat build.log; fail "no location for ${decl}"; }
    [ ! -e libentry.a ] || fail "wrote archive for ${decl}"
done
# Neither an object member nor a test is an entry point.
lib_source names <<'IRON'
pub object Names { pub static func main() -> Int { return 4 } }
test "main" { assert(Names.main() == 4) }
IRON
lib_build names ""
grep -qF 'func __iron_library_init_names()' names/target/names.iron-stub ||
    fail "method main suppressed library initialization"

# One stub as a file of a packed source.
stub_part() {   # $1: stub path
    printf '%s\n' "-- @file: \"$(basename "$1")\" @line: 1 @lines: $(wc -l < "$1" | tr -d ' ')"
    cat "$1"
}

lib_source glib <<'IRON'
var counter: Int = 5
var names: [Int] = [1, 2, 3]
val title: String = "t{counter}"
pub func read_it() -> Int { return counter }
pub func count_names() -> Int { return names.len() }
pub func title_now() -> String { return title }
pub func step() -> Int {
    counter = counter + 1
    names.push(counter)
    return counter
}
IRON

lib_source plain <<'IRON'
pub func twice(n: Int) -> Int { return n * 2 }
IRON

lib_source a-b <<'IRON'
var mark: Int = 11
func deep(n: Int) -> Int { return n + 1 }
pub func dash() -> Int { return deep(mark) }
IRON

lib_source a_b <<'IRON'
var mark: Int = 22
func deep(n: Int) -> Int { return n + 2 }
pub func under() -> Int { return deep(mark) }
IRON

lib_source low <<'IRON'
pub object Cell {
    pub var n: Int
    pub init() { self.n = 1 }
}
pub func one(c: Cell) -> Int { return c.n }
pub enum Shade { Dark, Light }
pub interface Count { readonly func read() -> Int }
pub object Wrap[T] { pub val value: T }
pub func ident[T](v: T) -> T { return v }
pub val number: Int = 9

-- A private global declared in the stub because a template needs it,
-- and another named only by the summaries of the archive (#3767).
var kept: [String] = ["first"]
pub func size_of_kept[T](x: T) -> Int { return kept.len() }
pub func reset_kept() { kept = ["last"] }
pub func show_kept(f: func() -> Void) {
    val view = kept.view()
    f()
    println(view[0])
}
var hidden: [String] = ["before"]
pub func reset_hidden() { hidden = ["after"] }
pub func show_hidden(f: func() -> Void) {
    val view = hidden.view()
    f()
    println(view[0])
}

pub object Res {
    pub val name: String
    drop { println("drop {self.name}") }
}
func low_note(s: String) -> Int {
    println("init {s}")
    return 1
}
var low_count: Int = 10 + low_note("low")
val low_res = Res("low")
pub func low_get() -> Int { return low_count }
pub func low_step() { low_count = low_count + 1 }
IRON

cat > high.iron <<'IRON'
pub func two(c: Cell) -> Int { return one(c) + 1 }
pub func pass[T](v: T) -> T { return ident(v) }
pub func forward_kept(f: func() -> Void) { show_kept(f) }
pub func forward(f: func() -> Void) { show_hidden(f) }

func high_note(s: String) -> Int {
    println("init {s}")
    return 1
}
var high_count: Int = low_get() * 2 + high_note("high")
val high_res = Res("high")
pub func high_get() -> Int { return high_count + low_get() }
IRON

n=0
# $1: name; $2: the source build's files; $3: the stubs; $4: link flags;
# the program is on stdin.
run_case() {
    local name="$1"
    cat > "${name}.iron"
    cat $2 "${name}.iron" > "${name}.vendored.iron"
    "${IRONC}" build ${flag} "${name}.vendored.iron" -o "${name}-src" > build.log 2>&1 ||
        { cat build.log; fail "${mode} ${name}: building with the source"; }
    want="$("./${name}-src")" || fail "${mode} ${name}: running with the source"
    {
        for s in $3; do stub_part "$s"; done
        printf '%s\n' '-- @file: "app.iron" @line: 1'
        cat "${name}.iron"
    } > "${name}.packed.iron"
    "${IRONC}" build ${flag} --packed-source "${name}.packed.iron" $4 -o "${name}-stub" > build.log 2>&1 ||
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

for mode in dev release; do
    flag=""; [ "${mode}" = release ] && flag="--release"
    for l in glib plain a-b a_b low; do lib_build "$l" "${flag}"; done

    # The program of the issue: it printed `0 0`.
    run_case issue glib/src/lib.iron glib/target/glib.iron-stub "-Lglib/target -lglib" <<'IRON'
func main() {
    println("{read_it()} {count_names()}")
}
IRON
    [ "${got}" = "5 3" ] || fail "${mode} issue: prints ${got}, not 5 3"

    # Private globals initialized by code, then written by the library.
    run_case private glib/src/lib.iron glib/target/glib.iron-stub "-Lglib/target -lglib" <<'IRON'
val before = read_it()
func main() {
    println("{before} {title_now()} {step()} {step()} {count_names()} {read_it()}")
}
IRON
    [ "${got}" = "5 t5 6 7 5 7" ] || fail "${mode} private: prints ${got}"

    # A library with no global: its stub ends with its initialization all
    # the same, and the archive defines it.
    grep -qxF 'func __iron_library_init_plain() {' plain/target/plain.iron-stub ||
        fail "${mode}: the stub of a library with no global lacks its initialization"
    run_case plain plain/src/lib.iron plain/target/plain.iron-stub "-Lplain/target -lplain" <<'IRON'
func main() {
    println("{twice(21)}")
}
IRON

    # Two libraries named `a-b` and `a_b`: each has an initialization of
    # its own name, and both run.
    grep -qxF 'func __iron_library_init_a_2db() {' a-b/target/a-b.iron-stub ||
        fail "${mode}: the initialization of a-b is not named a_2db"
    grep -qxF 'func __iron_library_init_a__b() {' a_b/target/a_b.iron-stub ||
        fail "${mode}: the initialization of a_b is not named a__b"
    # Two private functions and the consumer's own with the same name
    # (#1719). Give each a distinct spelling in the single source file.
    sed 's/mark/mark_dash/g;s/deep/deep_dash/g' a-b/src/lib.iron > dash.src.iron
    sed 's/deep/deep_under/g' a_b/src/lib.iron > under.src.iron
    run_case names "dash.src.iron under.src.iron" "a-b/target/a-b.iron-stub a_b/target/a_b.iron-stub" \
        "-La-b/target -la-b -La_b/target -la_b" <<'IRON'
func deep(n: Int) -> Int { return 100 }
func main() {
    println("{dash()} {under()} {deep(1)}")
}
IRON
    [ "${got}" = "12 24 100" ] || fail "${mode} names: prints ${got}, not 12 24 100"

    # The program receives both stubs as written. The upper library
    # names declarations from the lower one without exporting them (#3074).
    { stub_part low/target/low.iron-stub; printf '%s\n' '-- @file: "high.iron" @line: 1'; cat high.iron; } > high.packed.iron
    rm -rf high-out && mkdir high-out
    "${IRONC}" build ${flag} --emit-archive --pkg-name high --packed-source high.packed.iron -o high-out/libhigh.a > build.log 2>&1 ||
        { cat build.log; fail "${mode}: building the library high over the stub of low"; }
    nm high-out/libhigh.a 2>/dev/null | grep -E " U _?iron_library_init_low$" > /dev/null ||
        fail "${mode}: the archive of high does not call the initialization of low"
    if grep -Eq '^(pub )?(object (Cell|Res|Wrap)|interface Count|enum Shade|val number|var kept|func (one|ident|show_|reset_|low_|__iron_library_init_low))' high-out/high.iron-stub; then
        fail "${mode}: high repeats a declaration of low"
    fi
    run_case over "low/src/lib.iron high.iron" "low/target/low.iron-stub high-out/high.iron-stub" "-Lhigh-out -lhigh -Llow/target -llow" <<'IRON'
val mine = high_get() + 1000
func main() {
    val c = Cell()
    println("{one(c)} {two(c)} {pass(number)}")
    low_step()
    println("{mine} {high_get()}")
}
IRON
    [ "${got}" = "init low
init high
1 2 9
1034 35
drop high
drop low" ] || fail "${mode} over: prints
${got}"

    # The upper stub describes a view of a global of the lower library
    # with extern(NAME), even if the declaration in low is private.
    for g in kept hidden; do
        grep -F 'iron:clashes ' high-out/high.iron-stub | grep -qF "extern(${g})" ||
            fail "${mode}: missing reference to ${g} in high"
    done
    for call in 'forward_kept(reset_kept)' 'show_hidden(reset_hidden)' 'forward(low_step)' 'forward(reset_hidden)'; do
        {
            stub_part low/target/low.iron-stub
            stub_part high-out/high.iron-stub
            printf '%s\n' '-- @file: "use.iron" @line: 1' "func main() { ${call} }"
        } > callbacks.iron
        for borrow in off on strict; do
            if "${IRONC}" check --borrow-check="${borrow}" --packed-source callbacks.iron > check.log 2>&1; then
                # A private global with no declaration is still missed
                # across two stubs (#3767). Check the run-time guard too.
                if [ "${call}" = 'forward(reset_hidden)' ]; then
                    if [ "${borrow}" = off ]; then
                        "${IRONC}" build ${flag} --borrow-check=off --packed-source callbacks.iron \
                            -Lhigh-out -lhigh -Llow/target -llow -o guarded > build.log 2>&1 ||
                            { cat build.log; fail "${mode}: building callback"; }
                        { (ulimit -c 0; ./guarded); } > guard.log 2>&1 && fail "${mode}: stale view was read"
                        grep -qF 'value changed while a view of it is in use' guard.log ||
                            { cat guard.log; fail "${mode}: missing view guard"; }
                    fi
                elif [ "${call}" != 'forward(low_step)' ]; then
                    fail "${mode} ${borrow}: accepted ${call}"
                fi
            elif [ "${call}" = 'forward(low_step)' ] || ! grep -qF 'error[E0377]' check.log; then
                cat check.log; fail "${mode} ${borrow}: wrong verdict on ${call}"
            fi
        done
    done

    # A test binary.
    cat > t.iron <<'IRON'
test "the library's globals are initialized" {
    assert(read_it() == 5)
    assert(count_names() == 3)
    assert(title_now() == "t5")
}
IRON
    { stub_part glib/target/glib.iron-stub; printf '%s\n' '-- @file: "t.iron" @line: 1'; cat t.iron; } > t.packed.iron
    "${IRONC}" build ${flag} --test --packed-source t.packed.iron -Lglib/target -lglib -o t-stub > build.log 2>&1 ||
        { cat build.log; fail "${mode}: building the test binary"; }
    ./t-stub > t.out 2>&1 || { cat t.out; fail "${mode}: the test binary fails"; }
    n=$((n + 1))
done

echo "stub_global_init OK (${n} programs)"
