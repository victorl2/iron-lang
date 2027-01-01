#!/usr/bin/env bash
# What a library function changes, in a consumer of its `.iron-stub`
# (#1635). The operand rule (E0377) reads the changes of a callee from its
# body; a stub has none, so the library's build writes them above each
# declaration (`//iron:changes`). Every consumer here is checked against
# the stub and against the same program with the library's source in it:
# the two verdicts must be the same.
# Usage: stub_changes.sh IRON_BIN [MAIN_IRONC]
# With MAIN_IRONC (a compiler from before the fix) the programs the stub
# build newly rejects are built with it and run under valgrind, which must
# report the read of freed memory.
# The verdicts at the ends of pipelines run in subshells. Propagate a
# failure on either side before printing the final success line.
set -euo pipefail
IRON="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
BIN="$(dirname "${IRON}")"
IRONC="${BIN}/ironc"
OLD="${2:-}"
export PATH="${BIN}:${PATH}"
WORK="$(mktemp -d -t iron-stub-changes-XXXXXX)"
trap '[ -n "${KEEP:-}" ] || rm -rf "${WORK}"' EXIT
fail() { echo "FAIL: $*"; exit 1; }
mkdir -p "${WORK}/lib/src"
cd "${WORK}/lib"

cat > iron.toml <<'TOML'
[package]
name = "cells"
version = "0.1.0"
type = "lib"
TOML

cat > src/lib.iron <<'IRON'
var hidden_names: [String] = []
var fired = 0

pub object Cell {
    pub var s: String
    pub var n: Int
    pub var xs: [String]
    pub var o: String?
    pub var pair: (String, Int)
    pub var grid: [[String]]
    -- One field for each of the ways below that a change comes from
    -- outside the library's own functions.
    pub var a: String
    pub var b: String
    pub var d: String
    pub var e: String
    -- Three strings, each held once: one that is replaced is freed.
    pub init(s: String, t: String, u: String) {
        self.a = "{s} for a"
        self.b = "{s} for b"
        self.d = "{s} for d"
        self.e = "{s} for e"
        self.s = s
        self.n = 0
        self.xs = [t]
        self.o = null
        self.pair = ("pair", 1)
        self.grid = [[u]]
    }
    pub func rename(k: String) -> Int {
        self.s = "a new name that is long enough for the heap"
        return size(k)
    }
    -- Lends its list to a call of its own while it runs the function it
    -- is given (#1534).
    pub func walk(f: func() -> Int) -> Int { return first_after(self.grid, f) }
}

-- A private type behind a handle: the stub declares it for the lists.
object Hidden {
    var s: String
    init(s: String) { self.s = s }
}

pub object Crate {
    val h: shared Hidden
    var cb: func() -> Int
    pub init(f: func() -> Int) {
        self.h = shared Hidden("hidden string long enough for the heap")
        self.cb = f
    }
    pub func fire() -> Int { return self.cb() }
    pub func wipe_hidden() -> Int {
        self.h.s = "another hidden string long enough for the heap"
        return 1
    }
}

-- A private type that only a list of changes names.
object Registry {
    var last: String
    init(last: String) { self.last = last }
}
var registry: shared Registry = shared Registry("nothing yet")

-- An instance of a generic type: the stub cannot spell it in a list.
object Pair[T] {
    var a: T
    var b: T
    init(a: T, b: T) {
        self.a = a
        self.b = b
    }
}
pub object Twin {
    var p: Pair[String]
    pub init(s: String) { self.p = Pair[String](s, s) }
}
pub func make_twin(s: String) -> shared Twin { return shared Twin(s) }
pub func retwin(t: shared Twin) -> Int {
    t.p.a = "another string that is long enough for the heap"
    return 1
}

pub interface Poker { func poke() -> Int }
pub interface Tagger { func tag() -> Int }
-- Changes its receiver.
pub object Named impl Tagger {
    var nm: String
    pub init(nm: String) { self.nm = nm }
    func tag() -> Int {
        self.nm = "another name that is long enough for the heap"
        return 1
    }
}

-- Runs a function of the consumer. (A type of the consumer cannot implement
-- an interface of the library, #1625.)
pub object Ring impl Poker {
    val f: func() -> Int
    pub init(f: func() -> Int) { self.f = f }
    func poke() -> Int { return self.f() }
}

-- An implementation the consumer never sees.
object CellPoker impl Poker {
    val c: shared Cell
    func poke() -> Int {
        self.c.s = "poked string that is long enough for the heap"
        return 1
    }
}

-- Holds a value the consumer made: ending it runs the value's block.
pub object Slot {
    var held: Poker?
    pub init() { self.held = null }
    pub func put(p: Poker) { self.held = p.copy() }
    pub func clear() -> Int {
        self.held = null
        return 1
    }
}

pub object Quiet {
    pub val n: Int
    drop { fired = fired + 1 }
}

pub object Wiper {
    pub val n: Int
    val c: shared Cell
    pub init(n: Int, c: shared Cell) {
        self.n = n
        self.c = c
    }
    drop { self.c.xs = ["another string that is long enough for the heap"] }
}

-- A generic type: its methods and blocks are made where it is used, in
-- the consumer, under the stub's name.
pub object GenPoker[T] impl Poker {
    pub val c: shared Cell
    pub var t: T
    pub init(c: shared Cell, t: T) {
        self.c = c
        self.t = t
    }
    func poke() -> Int {
        self.c.a = "another string that is long enough for the heap"
        return 1
    }
}
-- The same where the consumer names the method nowhere: only the
-- library calls it.
pub interface Nudger { func nudge() -> Int }
pub object GenNudger[T] impl Nudger {
    pub val c: shared Cell
    pub var t: T
    pub init(c: shared Cell, t: T) {
        self.c = c
        self.t = t
    }
    -- A field no block of the library changes.
    func nudge() -> Int {
        self.c.grid = [["another string that is long enough for the heap"]]
        return 1
    }
}
pub func nudge_any[N: Nudger](var p: N) -> Int { return p.nudge() }
pub func poke_any[P: Poker](var p: P) -> Int { return p.poke() }
pub object GenWiper[T] {
    pub val c: shared Cell
    pub var t: T
    pub init(c: shared Cell, t: T) {
        self.c = c
        self.t = t
    }
    drop { self.c.d = "another string that is long enough for the heap" }
}
var kept: Poker? = null
pub func keep(p: Poker) { kept = p.copy() }
pub func let_go() -> Int {
    kept = null
    return 1
}

-- An interface with a default method: each implementor has a copy of it,
-- and the consumer makes that of an instance of a generic one.
pub interface Marker {
    func mark(c: shared Cell) -> Int {
        c.b = "another string that is long enough for the heap"
        return 1
    }
}
pub object Plain[T] impl Marker {
    pub val n: T
}
pub func mark_any[M: Marker](var m: M, c: shared Cell) -> Int { return m.mark(c) }

-- Private types with a drop block: the consumer holds one behind an
-- interface, another inside a function value, and ends it.
object Secret impl Poker {
    val c: shared Cell
    func poke() -> Int { return 1 }
    drop { self.c.e = "another string that is long enough for the heap" }
}
pub func make_secret(c: shared Cell) -> Poker { return Secret(c) }
object Trap {
    val c: shared Cell
    val n: Int
    drop { self.c.e = "another string that is long enough for the heap" }
}
func two() -> Int { return 2 }
pub func make_trap(c: shared Cell) -> func() -> Int {
    val w = Trap(c, 1)
    return func() -> Int { return w.n }
}
pub func make_two() -> func() -> Int { return two }

func size(k: String) -> Int {
    if k == "" { return 0 }
    return 1
}

pub func make_cell(s: String) -> shared Cell {
    return shared Cell(s, "{s} in the list", "{s} in the grid")
}
pub func make_poker(c: shared Cell) -> Poker { return CellPoker(c) }
pub func wipe(c: shared Cell) -> Int {
    c.s = "another string that is long enough for the heap"
    return 1
}
pub func wipe_list(c: shared Cell) -> Int {
    c.xs = ["another string that is long enough for the heap"]
    return 1
}
pub func wipe_opt(c: shared Cell) -> Int {
    c.o = null
    return 1
}
pub func wipe_pair(c: shared Cell) -> Int {
    c.pair = ("another string that is long enough for the heap", 2)
    return 1
}
pub func wipe_grid(c: shared Cell) -> Int {
    c.grid[0] = ["another string that is long enough for the heap"]
    return 1
}
pub func wipe_var(var c: Cell) -> Int {
    c.s = "another string that is long enough for the heap"
    return 1
}
pub func wipe_far(c: shared Cell) -> Int { return wipe(c) + 1 }
pub func peek(c: shared Cell) -> Int { return size(c.s) }
pub func bump(c: shared Cell) -> Int {
    c.n = c.n + 1
    return c.n
}
pub func grow(var xs: [String]) -> Int {
    xs.push("another string that is long enough for the heap")
    return 1
}
pub func run(f: func() -> Int) -> Int { return f() }
-- (A field that no block of the library changes.)
func first_after(xs: [[String]], f: func() -> Int) -> Int {
    val n = f()
    return size(xs[0][0]) + n
}
-- The same through a handle, and through another function of the library.
pub func visit(c: shared Cell, f: func() -> Int) -> Int { return first_after(c.grid, f) }
pub func visit_far(c: shared Cell, f: func() -> Int) -> Int { return visit(c, f) + 1 }
pub func visit_kept(c: shared Cell, f: func() -> Int) -> Int {
    var g = f
    val kept = [hand_back(g)]
    return first_after(c.grid, kept[0])
}
pub func hand_back(f: func() -> Int) -> func() -> Int { return f }
pub func count_hidden() -> Int { return hidden_names.len() }
pub func swap_read(k: String, c: shared Cell) -> String {
    c.s = "another string that is long enough for the heap"
    return "{k} was read"
}
pub func drop_quiet(n: Int) -> Int {
    val q = Quiet(n)
    return q.n
}
pub func poke_it(var p: Poker) -> Int { return p.poke() }
pub func tag_it(var t: Tagger) -> Int { return t.tag() }
pub func note(s: String) -> Int {
    registry.last = s
    return 1
}

-- A value lent out of an element of a view parameter (#2734): the list is
-- the consumer's, and the function says what it holds while it makes
-- which change.
pub object Row {
    pub var tag: String
    pub var parts: [String]
    pub init(s: String) {
        self.tag = s
        self.parts = ["{s} in the parts"]
    }
}
func read_after(r: Row, f: func() -> Int) -> Int {
    val n = f()
    return size(r.tag) + n
}
func put_then_read(r: Row, m: ViewMut[Row]) -> Int {
    m[0] = Row("another string that is long enough for the heap")
    return size(r.tag)
}
-- While the function it is given runs.
pub func over(v: View[Row], f: func() -> Int) -> Int { return read_after(v[0], f) }
-- While it writes through its second view parameter.
pub func over_two(v: View[Row], m: ViewMut[Row]) -> Int { return put_then_read(v[0], m) }
pub func over_two_far(v: View[Row], m: ViewMut[Row]) -> Int { return over_two(v, m) + 1 }
-- A String read for a call while a later operand writes through the view.
func put(m: ViewMut[Row]) -> Int {
    m[0] = Row("another string that is long enough for the heap")
    return 1
}
func both_sizes(k: String, n: Int) -> Int { return size(k) + n }
pub func later_two(v: View[Row], m: ViewMut[Row]) -> Int { return both_sizes(v[0].tag, put(m)) }
-- Calls the function it is given with the view it is given: what that
-- function holds is held in the consumer's list.
pub func each_view(g: func(View[Row]) -> Int, v: View[Row]) -> Int { return g(v) }
-- Reads through the view and changes nothing.
pub func first_size(v: View[Row]) -> Int { return size(v[0].tag) }
-- Runs the function it is given first with the one it is given second,
-- itself and through another function (#2991): it names no list.
pub func relay(a: func(func(View[Row], ViewMut[Row]) -> Int) -> Int, g: func(View[Row], ViewMut[Row]) -> Int) -> Int { return a(g) }
pub func relay_far(g: func(View[Row], ViewMut[Row]) -> Int, a: func(func(View[Row], ViewMut[Row]) -> Int) -> Int) -> Int { return relay(a, g) + 1 }

-- An object of numbers with a `drop` block, in an element (#2392). The
-- block of the second is its own and its type's alone.
pub nocopy object Ticket {
    pub var n: Int
    pub init(n: Int) { self.n = n }
    drop { println("drop {self.n}") }
}
pub object Desk {
    pub var ticket: Ticket
    pub init(n: Int) { self.ticket = Ticket(n) }
    pub func renew(n: Int) { self.ticket = Ticket(n) }
}
pub func renew_first(var desks: [Desk]) { desks[0].ticket = Ticket(9) }
pub func number(d: Desk, n: Int) -> Int { return d.ticket.n + n }
pub func renewed(var d: Desk) -> Int {
    d.renew(8)
    return 1
}
-- A part that is lent to a call of the library while it runs a function of
-- the consumer (#2581).
pub func hold(d: Desk, f: func() -> Void) -> Int {
    f()
    return d.ticket.n
}
pub object Room {
    pub var desk: Desk
    pub init() { self.desk = Desk(1) }
    pub func run(f: func() -> Void) -> Int { return hold(self.desk, f) }
}
IRON

cd "${WORK}"
(cd lib && iron build > build.log 2>&1) || { cat lib/build.log; fail "library build"; }
STUB="${WORK}/lib/target/cells.iron-stub"
[ -f "${STUB}" ] || fail "no stub written"

# What the stub states.
grep -q '^-- iron-stub-borrow: 35$' "${STUB}" || fail "the stub is not of borrow format 35"
expect_line() {   # $1: the declaration line, $2: the changes line above it
    grep -B1 -F -- "$1" "${STUB}" | head -1 | grep -qxF -- "$2" ||
        { grep -B3 -F -- "$1" "${STUB}"; fail "above \`$1\` the stub does not state \`$2\`"; }
}
expect_line 'pub func wipe(c: shared Cell) -> Int {' '//iron:changes handle{Cell}{shared Cell}.s'
expect_line 'pub func wipe_far(c: shared Cell) -> Int {' '//iron:changes handle{Cell}{shared Cell}.s'
expect_line 'pub func wipe_grid(c: shared Cell) -> Int {' '//iron:changes handle{Cell}{shared Cell}.grid{[[String]]}[]'
expect_line 'pub func wipe_var(var c: Cell) -> Int {' '//iron:changes param(0){Cell}.s'
expect_line 'pub func grow(var xs: [String]) -> Int {' '//iron:changes param(0){[String]}+'
expect_line 'pub func peek(c: shared Cell) -> Int {' '//iron:changes none'
expect_line 'pub func bump(c: shared Cell) -> Int {' '//iron:changes none'
expect_line '    pub func rename(k: String) -> Int {' '    //iron:changes self{Cell}.s'
expect_line '    func poke() -> Int' '    //iron:changes global(fired){} runs handle{Cell}{shared Cell}.xs handle{Cell}{shared Cell}.e blocks handle{Cell}{shared Cell}.s'
grep -A1 -F '    //iron:changes handle{Cell}{shared Cell}.xs' "${STUB}" | grep -qx '    drop {' ||
    fail "the drop block of Wiper has no list of changes"
grep -q '^    //iron:changes runs .*blocks' "${STUB}" || fail "Crate.fire does not state \`runs\` and \`blocks\`"
grep -q '^//iron:changes runs(0) .*blocks$' "${STUB}" || fail "run does not state \`runs(0)\`"
grep -q '^//iron:changes calls(Poker.poke)' "${STUB}" || fail "poke_it does not state \`calls(Poker.poke)\`"
expect_line 'pub func tag_it(var t: Tagger) -> Int {' '//iron:changes calls(Tagger.tag) param(0){Tagger} param(0){Tagger}.nm handle{Cell}{shared Cell}.xs handle{Cell}{shared Cell}.e blocks'
expect_line 'pub func note(s: String) -> Int {' '//iron:changes handle{Registry}{shared Registry}.last'
grep -q '^object Registry {$' "${STUB}" || fail "the stub does not declare Registry, which a list of changes names"
expect_line 'pub func retwin(t: shared Twin) -> Int {' '//iron:changes all handle{Twin}{Twin}*'
# What a function lends while it runs a function it is given (#1534).
lends_of() {   # $1: the declaration line, $2: the item its line of changes ends with
    grep -B1 -F -- "$1" "${STUB}" | head -1 | grep -qE -- "^ *//iron:changes runs\\(1\\) .* $2\$" ||
        { grep -B3 -F -- "$1" "${STUB}"; fail "above \`$1\` the stub does not state \`$2\`"; }
}
lends_of '    pub func walk(f: func() -> Int) -> Int {' 'lends\(1\)self\{Cell\}\.grid'
lends_of 'pub func visit(c: shared Cell, f: func() -> Int) -> Int {' 'lends\(1\)param\(0\)\{shared Cell\}\.grid'
lends_of 'pub func visit_far(c: shared Cell, f: func() -> Int) -> Int {' 'lends\(1\)param\(0\)\{shared Cell\}\.grid'
grep -B1 -F 'pub func run(f: func() -> Int) -> Int {' "${STUB}" | head -1 | grep -q lends &&
    fail "run states that it lends a place"
# What a function holds out of a view parameter while it makes a change
# (#2734), and the view it gives to a function it is given.
changes_of() {   # $1: the declaration line, $2: what its line of changes holds (a pattern)
    grep -B1 -F -- "$1" "${STUB}" | head -1 | grep -qE -- "^ *//iron:changes .*$2" ||
        { grep -B3 -F -- "$1" "${STUB}"; fail "above \`$1\` the stub does not state \`$2\`"; }
}
changes_of 'pub func visit_kept(c: shared Cell, f: func() -> Int) -> Int {' 'runs\(1\).* lends\(1\)param\(0\)\{shared Cell\}\.grid'
changes_of 'pub func over(v: View[Row], f: func() -> Int) -> Int {' 'lends\(1\)param\(0\)\{View\[Row\]\}\[\]'
changes_of 'pub func over_two(v: View[Row], m: ViewMut[Row]) -> Int {' 'while=param\(1\)\{ViewMut\[Row\]\}\[\] held\(o\)param\(0\)\{View\[Row\]\}\[\]'
changes_of 'pub func over_two_far(v: View[Row], m: ViewMut[Row]) -> Int {' 'while=param\(1\)\{ViewMut\[Row\]\}\[\] held\(o\)param\(0\)\{View\[Row\]\}\[\]'
changes_of 'pub func later_two(v: View[Row], m: ViewMut[Row]) -> Int {' 'while=param\(1\)\{ViewMut\[Row\]\}\[\] held\(l\)param\(0\)\{View\[Row\]\}\[\]'
changes_of 'pub func each_view(g: func(View[Row]) -> Int, v: View[Row]) -> Int {' 'gives\(0:0\)param\(1\)\{View\[Row\]\}'
changes_of 'pub func relay(a: func(func(View[Row], ViewMut[Row]) -> Int) -> Int, g: func(View[Row], ViewMut[Row]) -> Int) -> Int {' 'passes\(0:0\)param\(1\)'
changes_of 'pub func relay_far(g: func(View[Row], ViewMut[Row]) -> Int, a: func(func(View[Row], ViewMut[Row]) -> Int) -> Int) -> Int {' 'passes\(1:0\)param\(0\)'
grep -B1 -F 'pub func first_size(v: View[Row]) -> Int {' "${STUB}" | head -1 | grep -qE 'held|gives|lends|passes' &&
    fail "first_size states that it holds a place"
# The types the lists name, the private one declared for them.
grep -q '^func __iron_changes_types_cells(.*: shared Hidden' "${STUB}" || fail "the stub lists no \`shared Hidden\`"
grep -q '^object Hidden {$' "${STUB}" || fail "the stub does not declare Hidden"
[ "$(grep -c '^func __iron_changes_types_cells(' "${STUB}")" = 1 ] || fail "not one list of types"

cat > pre.iron <<'IRON'
func name(i: Int) -> String { return "name number {i} long enough for the heap" }
func width(k: String, n: Int) -> Int { return k.upper().len() + n }
var mine: [String] = []

func clear_mine() -> Int {
    mine.clear()
    return 1
}

func end_poker(var p: Poker?) -> Int {
    p = null
    return 1
}

func end_function(var f: func() -> Int) -> Int {
    f = make_two()
    return 1
}

-- Lists of the consumer that functions of the library are given views of.
var rows: [Row] = [Row(name(1)), Row(name(2))]
var others: [Row] = [Row(name(3)), Row(name(4))]
func keep_tag(r: Row) -> Int {
    rows[0] = Row(name(9))
    return r.tag.upper().len()
}
-- Lends an element of its view parameter to a call that replaces it.
func tag_of(v: View[Row]) -> Int { return keep_tag(v[0]) }
func other_put() -> Int {
    others[0] = Row(name(5))
    return 1
}
func rows_put() -> Int {
    rows[0] = Row(name(5))
    return 1
}
-- Give two views, of one list and of two; hold an element of the one while
-- the other is written through, and hold nothing.
func give_one(g: func(View[Row], ViewMut[Row]) -> Int) -> Int { return g(rows.view(), rows.view_mut()) }
func give_two(g: func(View[Row], ViewMut[Row]) -> Int) -> Int { return g(others.view(), rows.view_mut()) }
func put_under(r: Row, m: ViewMut[Row]) -> Int {
    m[0] = Row(name(6))
    return r.tag.upper().len()
}
func hold_and_put(v: View[Row], m: ViewMut[Row]) -> Int { return put_under(v[0], m) }
func read_then_put(v: View[Row], m: ViewMut[Row]) -> Int {
    val n = v[0].tag.len()
    m[0] = Row(name(6))
    return n
}
IRON

pack() {   # $1: the stub, $2: name
    {
        printf '%s\n' "-- @file: \"cells.iron-stub\" @line: 1 @lines: $(wc -l < "$1" | tr -d ' ')"
        cat "$1"
        printf '%s\n' '-- @file: "app.iron" @line: 1'
        cat "$2.iron"
    } > package.iron
}

REJECTED=0
ACCEPTED=0
# $1: name, $2: E0377 or ok, $3: `same-type` for a rejection that compares
# two references by their type and is right to, though this program reads
# nothing freed, `not-run` for one whose block a build against the stub
# does not run today, which is a fault of that build and not of the
# verdict; the body of main is on stdin. The stub build and the
# source build give the verdict stated, in the three modes.
both() {
    local name="$1" want="$2" kind="${3:-}"
    { cat pre.iron; printf '%s\n' '//iron:borrow' 'func main() {'; cat; printf '%s\n' '}'; } > "${name}.iron"
    pack "${STUB}" "${name}"
    cat lib/src/lib.iron "${name}.iron" > vendored.iron
    for mode in "--borrow-check=off" --borrow-check=on --borrow-check=strict; do
        for side in stub source; do
            local rc=0
            if [ "${side}" = stub ]; then
                "${IRONC}" check ${mode} --packed-source package.iron > check.log 2>&1 || rc=$?
            else
                "${IRONC}" check ${mode} vendored.iron > check.log 2>&1 || rc=$?
            fi
            if [ "${want}" = ok ]; then
                # Strict mode has reports of its own; the operand rule has none here.
                grep -q '^error\[E0377\]' check.log && { cat check.log; fail "${name} ${side} ${mode}: E0377"; }
                [ "${mode}" != "--borrow-check=off" ] || [ "${rc}" = 0 ] || { cat check.log; fail "${name} ${side}: rejected"; }
            else
                [ "${rc}" != 0 ] || fail "${name} ${side} ${mode}: accepted"
                grep -q '^error\[E0377\]' check.log || { cat check.log; fail "${name} ${side} ${mode}: not E0377"; }
            fi
        done
    done
    if [ "${want}" = ok ]; then ACCEPTED=$((ACCEPTED + 1)); else REJECTED=$((REJECTED + 1)); fi
    # A program the fix newly rejects reads freed memory when the compiler
    # before it builds it.
    if [ "${want}" != ok ] && [ -n "${OLD}" ] && command -v valgrind > /dev/null; then
        pack lib-old/target/cells.iron-stub "${name}"
        "${OLD}" check --packed-source package.iron > old.log 2>&1 || return 0   # rejected before too
        "${OLD}" build --packed-source package.iron -Llib-old/target -lcells -o "${name}-old" > old.log 2>&1 ||
            { cat old.log; fail "${name}: building with the older compiler"; }
        NEWLY="${NEWLY} ${name}"
        [ "${kind}" != same-type ] && [ "${kind}" != not-run ] || return 0
        if [ "${kind}" = pinned ]; then
            # The list is pinned for the call since #2011: the change stops
            # the program instead of freeing what the callee reads.
            valgrind -q --error-exitcode=9 "./${name}-old" > vg.log 2>&1 || true
            grep -q 'list changed while a pointer to one of its elements is in use' vg.log ||
                { cat vg.log; fail "${name}: accepted before, and the pin does not stop it"; }
            PROVEN="${PROVEN} ${name}"
            return 0
        fi
        rc=0
        valgrind -q --error-exitcode=9 "./${name}-old" > vg.log 2>&1 || rc=$?
        [ "${rc}" = 9 ] || { cat vg.log; fail "${name}: accepted before, and valgrind reports nothing"; }
        grep -q 'Invalid read' vg.log || { cat vg.log; fail "${name}: no invalid read"; }
        PROVEN="${PROVEN} ${name}"
    fi
}
PROVEN=""
NEWLY=""
if [ -n "${OLD}" ]; then
    cp -r lib lib-old
    (cd lib-old && rm -rf target .iron-build && PATH="$(dirname "${OLD}"):${PATH}" iron build > build.log 2>&1) ||
        { cat lib-old/build.log; fail "library build with the older compiler"; }
fi

# The program of the issue.
both issue E0377 <<'IRON'
    val c = make_cell(name(1))
    println("{width(c.s, wipe(c))}")
IRON
pack "${STUB}" issue
"${IRONC}" check --packed-source package.iron > check.log 2>&1 && fail "issue: accepted"
grep -q '`wipe` changes a value of this type through a pointer or a handle' check.log ||
    { cat check.log; fail "issue: the report does not name wipe"; }
# Its second form: a list in the field.
both list E0377 <<'IRON'
    val c = make_cell(name(1))
    println("{width(c.xs[0], wipe_list(c))}")
IRON
both through_callee E0377 <<'IRON'
    val c = make_cell(name(1))
    println("{width(c.s, wipe_far(c))}")
IRON
both another_handle E0377 same-type <<'IRON'
    val c = make_cell(name(1))
    val d = make_cell(name(2))
    println("{width(d.s, wipe(c))}")
IRON
both grid E0377 <<'IRON'
    val c = make_cell(name(1))
    println("{width(c.grid[0][0], wipe_grid(c))}")
IRON
both var_parameter E0377 <<'IRON'
    var c = Cell(name(1), name(2), name(3))
    println("{width(c.s, wipe_var(c))}")
IRON
both var_list E0377 <<'IRON'
    var xs = [name(1)]
    println("{width(xs[0], grow(xs))}")
IRON
both receiver E0377 <<'IRON'
    var c = Cell(name(1), name(2), name(3))
    println("{c.rename(c.s)}")
IRON
both lent_to_callee E0377 <<'IRON'
    val c = make_cell(name(1))
    println("{swap_read(c.s, c)}")
IRON
both function_given E0377 <<'IRON'
    mine.push(name(1))
    val f = func() -> Int {
        mine.clear()
        return 1
    }
    println("{width(mine[0], run(f))}")
IRON
# A function the library keeps in a field and runs.
both function_kept E0377 <<'IRON'
    mine.push(name(1))
    var b = Crate(func() -> Int {
        mine.clear()
        return 1
    })
    println("{width(mine[0], b.fire())}")
IRON
# An implementation in the library that the stub does not declare.
both interface_hidden E0377 <<'IRON'
    val c = make_cell(name(1))
    var p = make_poker(c)
    println("{width(c.s, p.poke())}")
IRON
# A function of the consumer, run by a method the library calls.
both interface_mine E0377 <<'IRON'
    mine.push(name(1))
    var p: Poker = Ring(clear_mine)
    println("{width(mine[0], poke_it(p))}")
IRON
# The block of a value of a private type, run by a method of the library.
both block_mine E0377 <<'IRON'
    val c = make_cell(name(1))
    var s = Slot()
    val held = make_secret(c)
    s.put(held)
    println("{width(c.e, s.clear())}")
IRON
# The drop block of a library value (#1611), now with its own list.
both block_library E0377 <<'IRON'
    val c = make_cell(name(1))
    println("{width(c.xs[0], Wiper(1, c).n)}")
IRON

# An instance of a generic type of the library, made in the consumer: a
# generic function of the library calls its method. (It does not implement
# the library's interface: the archive was built without it, #1625.)
both generic_implementor E0377 <<'IRON'
    val c = make_cell(name(1))
    var p = GenPoker[Int](c, 1)
    println("{width(c.a, poke_any(p))}")
IRON
# The drop block of such an instance.
both generic_block E0377 <<'IRON'
    val c = make_cell(name(1))
    println("{width(c.d, GenWiper[Int](c, 1).t)}")
IRON
# A block run by the library when it ends a value it kept.
both kept_block E0377 <<'IRON'
    val c = make_cell(name(1))
    val held = make_secret(c)
    keep(held)
    println("{width(c.e, let_go())}")
IRON
# The copy of an interface's default method in an instance the consumer makes.
both default_method E0377 <<'IRON'
    val c = make_cell(name(1))
    var m = Plain[Int](1)
    println("{width(c.b, mark_any(m, c))}")
IRON
# The drop block of a type the stub does not declare, behind an interface
# value and inside a function value that the consumer ends.
both hidden_block_interface E0377 <<'IRON'
    val c = make_cell(name(1))
    var p: Poker? = make_secret(c)
    println("{width(c.e, end_poker(p))}")
IRON
both hidden_block_function E0377 <<'IRON'
    val c = make_cell(name(1))
    var f = make_trap(c)
    println("{width(c.e, end_function(f))}")
IRON

# A function of the library lends a list while it runs the function it is
# given, and the function replaces the list (#1534): through a handle,
# through another function of the library, and of its receiver.
both lent_handle E0377 pinned <<'IRON'
    val c = make_cell(name(1))
    val got = visit(c, func() -> Int {
        c.grid = [[name(2)]]
        return 1
    })
    println("{got}")
IRON
both lent_far E0377 pinned <<'IRON'
    val c = make_cell(name(1))
    val got = visit_far(c, func() -> Int {
        c.grid = [[name(2)]]
        return 1
    })
    println("{got}")
IRON
# The library put the function in a `var` and a list first (#2148).
both lent_kept E0377 pinned <<'IRON'
    val c = make_cell(name(1))
    val got = visit_kept(c, func() -> Int {
        c.grid = [[name(2)]]
        return 1
    })
    println("{got}")
IRON
both lent_receiver E0377 pinned <<'IRON'
    val c = make_cell(name(1))
    val got = c.walk(func() -> Int {
        c.grid = [[name(2)]]
        return 1
    })
    println("{got}")
IRON
both lent_function_named E0377 pinned <<'IRON'
    val c = make_cell(name(1))
    val f = func() -> Int {
        c.grid = [[name(2)]]
        return 1
    }
    println("{visit(c, f)}")
IRON

# What is not a change of the place that is held.
# A part with a `drop` block replaced by the library under a loop that reads
# the element, and after its last read (#2392).
both ended_part E0377 not-run <<'IRON'
    var desks: [Desk] = [Desk(1), Desk(2)]
    for d in desks {
        renew_first(desks)
        println("{d.ticket.n}")
    }
IRON
both ended_part_method E0377 not-run <<'IRON'
    var desks: [Desk] = [Desk(1), Desk(2)]
    for d in desks {
        desks[0].renew(5)
        println("{d.ticket.n}")
    }
IRON
both ended_part_after ok <<'IRON'
    var desks: [Desk] = [Desk(1), Desk(2)]
    for d in desks {
        println("{d.ticket.n}")
        renew_first(desks)
    }
IRON
both ended_part_operand ok <<'IRON'
    var desks: [Desk] = [Desk(1), Desk(2)]
    println("{number(desks[1], renewed(desks[0]))}")
IRON
# The same part in a value that is lent (#2581): to a later operand, and to a
# call inside the library.
both ended_part_lent E0377 not-run <<'IRON'
    var desks: [Desk] = [Desk(1), Desk(2)]
    println("{number(desks[0], renewed(desks[0]))}")
IRON
both ended_part_relay E0377 not-run <<'IRON'
    var d = Room()
    println("{d.run(func() { d.desk.ticket = Ticket(7) })}")
IRON
both ended_part_relay_other ok <<'IRON'
    var d = Room()
    var e = Room()
    println("{d.run(func() { e.desk.ticket = Ticket(7) })}")
IRON
both lent_another_field ok <<'IRON'
    val c = make_cell(name(1))
    val got = visit(c, func() -> Int {
        c.s = name(2)
        return 1
    })
    println("{got}")
IRON
both lent_receiver_another_field ok <<'IRON'
    val c = make_cell(name(1))
    val got = c.walk(func() -> Int {
        c.s = name(2)
        return 1
    })
    println("{got}")
IRON
# A function of the library lends an element of its view parameter while
# it makes a change (#2734): the function it is given replaces the
# element, it writes through a second view of the same list, itself and
# through another function of the library, as a later operand; and it
# gives its view to a function of the consumer that holds an element
# while it replaces it.
both held_given E0377 pinned <<'IRON'
    val got = over(rows.view(), func() -> Int {
        rows[0] = Row(name(5))
        return 1
    })
    println("{got}")
IRON
both held_given_named E0377 pinned <<'IRON'
    println("{over(rows.view(), rows_put)}")
IRON
both held_two_views E0377 pinned <<'IRON'
    println("{over_two(rows.view(), rows.view_mut())}")
IRON
both held_two_views_far E0377 pinned <<'IRON'
    println("{over_two_far(rows.view(), rows.view_mut())}")
IRON
both held_later_operand E0377 same-type <<'IRON'
    println("{later_two(rows.view(), rows.view_mut())}")
IRON
both held_view_given_on E0377 pinned <<'IRON'
    println("{each_view(tag_of, rows.view())}")
IRON
# What is not a change of the place that is held.
# (By name: a lambda that names a list is E0328 against a stub, #1741.)
both held_given_other_list ok <<'IRON'
    println("{over(rows.view(), other_put)} {over(others.view(), rows_put)}")
IRON
both held_two_lists ok <<'IRON'
    println("{over_two(rows.view(), others.view_mut())} {later_two(others.view(), rows.view_mut())}")
IRON
both held_view_given_on_other_list ok <<'IRON'
    println("{each_view(tag_of, others.view())} {each_view(first_size, rows.view())}")
IRON
# The library runs a function that gives two views with the function that is
# given them (#2991).
both relayed E0377 pinned <<'IRON'
    println("{relay(give_one, hold_and_put)}")
IRON
both relayed_far E0377 pinned <<'IRON'
    println("{relay_far(hold_and_put, give_one)}")
IRON
both relayed_two_lists ok <<'IRON'
    println("{relay(give_two, hold_and_put)} {relay_far(hold_and_put, give_two)}")
IRON
both relayed_holds_nothing ok <<'IRON'
    println("{relay(give_one, read_then_put)} {relay_far(read_then_put, give_one)}")
IRON
both held_nothing ok <<'IRON'
    println("{first_size(rows.view())}")
IRON
both run_only ok <<'IRON'
    val c = make_cell(name(1))
    val got = run(func() -> Int {
        c.grid = [[name(2)]]
        return 1
    })
    println("{got}")
IRON
both reads_only ok <<'IRON'
    val c = make_cell(name(1))
    println("{width(c.s, peek(c))}")
IRON
both number_written ok <<'IRON'
    val c = make_cell(name(1))
    println("{width(c.s, bump(c))}")
IRON
both another_field ok <<'IRON'
    val c = make_cell(name(1))
    println("{width(c.s, wipe_list(c))}")
IRON
both local_held ok <<'IRON'
    val s = name(1)
    val c = make_cell(name(2))
    println("{width(s, wipe(c))}")
IRON
both private_handle ok <<'IRON'
    val c = make_cell(name(1))
    var b = Crate(func() -> Int { return 1 })
    println("{width(c.grid[0][0], b.wipe_hidden())}")
IRON
both library_global ok <<'IRON'
    mine.push(name(1))
    println("{width(mine[0], count_hidden())}")
IRON
# A drop block that writes a global of the library only: "anything" before.
both block_quiet ok <<'IRON'
    val c = make_cell(name(1))
    println("{width(c.s, Quiet(3).n)}")
IRON
both block_quiet_inside ok <<'IRON'
    val c = make_cell(name(1))
    println("{width(c.s, drop_quiet(3))}")
IRON

both private_global ok <<'IRON'
    val c = make_cell(name(1))
    println("{width(c.s, note(name(2)))}")
IRON

# A method called through the library's interface by the consumer itself:
# its changes are placed through the call, as always.
both interface_direct ok <<'IRON'
    val c = make_cell(name(1))
    var t: Tagger = Named(name(2))
    println("{width(c.grid[0][0], t.tag())}")
IRON

# The library calls a method through an interface that changes its receiver:
# the stub states which value that is.
both receiver_changed ok <<'IRON'
    val c = make_cell(name(1))
    var t: Tagger = Named(name(2))
    println("{width(c.grid[0][0], tag_it(t))}")
IRON

# A method of a generic library type that the consumer names nowhere and
# only the library calls: `ironc check` sets aside the bodies of the
# standard library that a program does not reach, and must not take a
# body of a stub for one of them.
cat > unnamed.iron <<'IRON'
func name(i: Int) -> String { return "name number {i} long enough for the heap" }
func width(k: String, n: Int) -> Int { return k.upper().len() + n }
//iron:borrow
func main() {
    val c = make_cell(name(1))
    var p = GenNudger[Int](c, 1)
    println("{width(c.grid[0][0], nudge_any(p))}")
}
IRON
pack "${STUB}" unnamed
"${IRONC}" check --packed-source package.iron > check.log 2>&1 && fail "unnamed: accepted against the stub"
grep -q '^error\[E0377\]' check.log || { cat check.log; fail "unnamed: not E0377"; }
cat lib/src/lib.iron unnamed.iron > vendored.iron
"${IRONC}" check vendored.iron > check.log 2>&1 && fail "unnamed: accepted with the source"
grep -q '^error\[E0377\]' check.log || { cat check.log; fail "unnamed: not E0377 with the source"; }

# Known over-rejection: a list the stub cannot spell is `all`. The source
# build compares the places and accepts.
{ cat pre.iron; cat <<'IRON'
//iron:borrow
func main() {
    val c = make_cell(name(1))
    val t = make_twin(name(2))
    println("{width(c.s, retwin(t))}")
}
IRON
} > unspelled.iron
pack "${STUB}" unspelled
"${IRONC}" check --packed-source package.iron > check.log 2>&1 && fail "unspelled: accepted against the stub"
grep -q '^error\[E0377\]' check.log || { cat check.log; fail "unspelled: not E0377"; }
grep -q '`retwin` may change `c.s`' check.log || { cat check.log; fail "unspelled: wording"; }
cat lib/src/lib.iron unspelled.iron > vendored.iron
"${IRONC}" check vendored.iron > check.log 2>&1 || { cat check.log; fail "unspelled: rejected with the source"; }

# The consumer builds and runs: the function that lists the types is
# declared, not defined and not called.
{ cat pre.iron; cat <<'IRON'
func main() {
    val c = make_cell(name(1))
    val n = wipe(c)
    println("{width(c.s, n)}")
}
IRON
} > runs.iron
pack "${STUB}" runs
"${IRONC}" build --packed-source package.iron -Llib/target -lcells -o runs-stub > build.log 2>&1 ||
    { cat build.log; fail "building a consumer"; }
grep -q 'warning' build.log && { cat build.log; fail "building a consumer: a warning"; }
[ "$(./runs-stub)" = "48" ] || fail "the consumer prints $(./runs-stub)"
"${IRONC}" build --emit-c --packed-source package.iron -Llib/target -lcells -o runs-stub > build.log 2>&1 ||
    { cat build.log; fail "consumer C"; }
grep -q '__iron_changes_types' .iron-build/runs-stub.c && fail "the consumer's C names __iron_changes_types"

# A stub without the lists: every function of it may change anything. An
# older format, a line taken out, a line that cannot be read, a type the
# stub does not list.
cat > strict.iron <<'IRON'
func name(i: Int) -> String { return "name number {i} long enough for the heap" }
func width(k: String, n: Int) -> Int { return k.upper().len() + n }
//iron:borrow
func main() {
    val c = make_cell(name(1))
    println("{width(c.s, peek(c))}")
}
IRON
unread() {   # $1: what was done to the stub; the stub is on stdin
    cat > edited.iron-stub
    pack edited.iron-stub strict
    "${IRONC}" check --packed-source package.iron > check.log 2>&1 && { cat check.log; fail "$1: accepted"; }
    grep -q '^error\[E0377\]' check.log || { cat check.log; fail "$1: not E0377"; }
    grep -q '`peek` may change `c.s`' check.log || { cat check.log; fail "$1: wording"; }
}
pack "${STUB}" strict
"${IRONC}" check --packed-source package.iron > check.log 2>&1 || { cat check.log; fail "strict: rejected with the stub as written"; }
grep -v '^ *//iron:changes ' "${STUB}" | grep -v '^func __iron_changes_types' | sed 's/^-- iron-stub-borrow: 35$/-- iron-stub-borrow: 6/' | unread "format 6"
awk '{ if (NR > 1 && !(prev ~ /iron:changes/ && $0 ~ /^pub func peek\(/)) print prev; prev = $0 } END { print prev }' "${STUB}" | unread "no line"
awk '/^pub func peek\(/ { print "//iron:changes none" } { print }' "${STUB}" | unread "two lines"
awk '{ if (prev ~ /iron:changes none/ && $0 ~ /^pub func peek\(/) sub(/none/, "handle{Nothing}{shared Cell}.s", prev); if (NR > 1) print prev; prev = $0 } END { print prev }' "${STUB}" | unread "a type that is not listed"
awk '{ if (prev ~ /iron:changes none/ && $0 ~ /^pub func peek\(/) sub(/none/, "self{Cell}.s and more", prev); if (NR > 1) print prev; prev = $0 } END { print prev }' "${STUB}" | unread "a line that cannot be read"

# A stub of format 7 does not say what its functions lend while they run a
# function they are given: any place. The same call is accepted against
# the stub as written (`run_only` above).
cat > lends.iron <<'IRON'
func name(i: Int) -> String { return "name number {i} long enough for the heap" }
//iron:borrow
func main() {
    val c = make_cell(name(1))
    val got = run(func() -> Int {
        c.grid = [[name(2)]]
        return 1
    })
    println("{got}")
}
IRON
sed -e 's/^-- iron-stub-borrow: 35$/-- iron-stub-borrow: 7/' -e '/iron:changes/s/ lends[_a-z]*([0-9_]*)[^ ]*//g' "${STUB}" > edited.iron-stub
grep -q 'iron:changes.*lends' edited.iron-stub && fail "format 7: a lends item is left"
pack edited.iron-stub lends
"${IRONC}" check --packed-source package.iron > check.log 2>&1 && { cat check.log; fail "format 7: accepted"; }
grep -q '^error\[E0377\]: `run` has a place of its own in use while it runs the function it is given' check.log ||
    { cat check.log; fail "format 7: wording"; }
# A `lends` item that cannot be read is no list.
lends_line() {   # $1: what replaces the items of `visit`
    awk -v with="$1" '{ if (prev ~ /iron:changes/ && $0 ~ /^pub func visit\(/) sub(/lends.*/, with, prev); if (NR > 1) print prev; prev = $0 } END { print prev }' "${STUB}"
}
cat > lends.iron <<'IRON'
func name(i: Int) -> String { return "name number {i} long enough for the heap" }
//iron:borrow
func main() {
    val c = make_cell(name(1))
    val got = visit(c, func() -> Int {
        c.s = name(2)
        return 1
    })
    println("{got}")
}
IRON
unread_visit() {   # $1: what was done; the stub is on stdin
    cat > edited.iron-stub
    pack edited.iron-stub lends
    "${IRONC}" check --packed-source package.iron > check.log 2>&1 && { cat check.log; fail "$1: accepted"; }
    grep -q '^error\[E0377\]' check.log || { cat check.log; fail "$1: not E0377"; }
}
pack "${STUB}" lends
"${IRONC}" check --packed-source package.iron > check.log 2>&1 || { cat check.log; fail "lends: rejected with the stub as written"; }
lends_line 'lends(1)' | unread_visit "a lends item with no place"
lends_line 'lends(x)any' | unread_visit "a lends item with no index"
lends_line 'lends(1)param(0){shared Nothing}.grid' | unread_visit "a lends item with a type that is not listed"
# `any`: a place the library could not write. The function may then change
# nothing a reference reaches; a number of its own it may.
lends_line 'lends(1)any' | unread_visit "lends(1)any"
cat > lends.iron <<'IRON'
func name(i: Int) -> String { return "name number {i} long enough for the heap" }
//iron:borrow
func main() {
    val c = make_cell(name(1))
    var k = 0
    val got = visit(c, func() -> Int {
        k += 1
        return 1
    })
    println("{got} {k}")
}
IRON
lends_line 'lends(1)any' > edited.iron-stub
pack edited.iron-stub lends
"${IRONC}" check --packed-source package.iron > check.log 2>&1 || { cat check.log; fail "lends(1)any: a number of the caller's rejected"; }
lends_line 'lends_address(_)any' > edited.iron-stub
pack edited.iron-stub lends
"${IRONC}" check --packed-source package.iron > check.log 2>&1 || { cat check.log; fail "lends_address(_)any: rejected"; }

# A stub of format 9 does not say what its functions hold out of a view
# parameter while they make a change (#2734): a function with a view
# parameter holds any place while it makes any change. The same call is
# accepted against the stub as written (`held_two_lists` above), and a
# function without a view parameter is read as before.
cat > held.iron <<'IRON'
func name(i: Int) -> String { return "name number {i} long enough for the heap" }
var rows: [Row] = [Row(name(1)), Row(name(2))]
var others: [Row] = [Row(name(3)), Row(name(4))]
//iron:borrow
func main() {
    println("{over_two(rows.view(), others.view_mut())}")
}
IRON
pack "${STUB}" held
"${IRONC}" check --packed-source package.iron > check.log 2>&1 || { cat check.log; fail "held: rejected with the stub as written"; }
# (A type in braces may hold a space: `{shared Cell}`.)
sed -E -e 's/^-- iron-stub-borrow: 35$/-- iron-stub-borrow: 9/' \
    -e '/iron:changes/s/ (while=([^ {]|\{[^}]*\})* )?held[_a-z]*\([ol]\)([^ {]|\{[^}]*\})*//g' \
    -e '/iron:changes/s/ (gives|passes)\([0-9_:]*\)([^ {]|\{[^}]*\})*//g' "${STUB}" > edited.iron-stub
grep -qE 'iron:changes.* (while=|held[_a-z]*\(|gives\(|passes\()' edited.iron-stub && fail "format 9: a held item is left"
pack edited.iron-stub held
"${IRONC}" check --packed-source package.iron > check.log 2>&1 && { cat check.log; fail "format 9: accepted"; }
grep -q '^error\[E0377\]' check.log || { cat check.log; fail "format 9: not E0377"; }
pack edited.iron-stub strict
"${IRONC}" check --packed-source package.iron > check.log 2>&1 ||
    { cat check.log; fail "format 9: a function without a view parameter is rejected"; }
# A `held` item that cannot be read is no list.
held_line() {   # $1: what replaces the items of `over_two` from `while=` on
    awk -v with="$1" '{ if (prev ~ /iron:changes/ && $0 ~ /^pub func over_two\(/) sub(/while=.*/, with, prev); if (NR > 1) print prev; prev = $0 } END { print prev }' "${STUB}"
}
unread_held() {   # $1: what was done; the stub is on stdin
    cat > edited.iron-stub
    cmp -s edited.iron-stub "${STUB}" && fail "$1: the stub was not edited"
    pack edited.iron-stub held
    "${IRONC}" check --packed-source package.iron > check.log 2>&1 && { cat check.log; fail "$1: accepted"; }
    grep -q '^error\[E0377\]' check.log || { cat check.log; fail "$1: not E0377"; }
}
held_line 'while=param(1){ViewMut[Row]}[] held(o)' | unread_held "a held item with no place"
held_line 'while=param(1){ViewMut[Row]}[] held(x)param(0){View[Row]}[]' | unread_held "a held item with no kind"
held_line 'while=param(1){ViewMut[Row]}[]' | unread_held "a change with no held item"
held_line 'while=param(1){ViewMut[Nothing]}[] held(o)param(0){View[Row]}[]' | unread_held "a held item with a type that is not listed"
held_line 'held(o)any' | unread_held "held(o)any"
held_line 'gives(0:0)' | unread_held "a gives item with no place"

# A stub of format 11 does not say which functions its functions run with
# which (#2991): one that is given a function of functions may run it with
# any. The same call is accepted against the stub as written
# (`relayed_two_lists` above), and the other functions are read as before.
cat > relayed.iron <<'IRON'
func name(i: Int) -> String { return "name number {i} long enough for the heap" }
var rows: [Row] = [Row(name(1)), Row(name(2))]
var others: [Row] = [Row(name(3)), Row(name(4))]
func give_two(g: func(View[Row], ViewMut[Row]) -> Int) -> Int { return g(others.view(), rows.view_mut()) }
func put_under(r: Row, m: ViewMut[Row]) -> Int {
    m[0] = Row(name(6))
    return r.tag.upper().len()
}
func hold_and_put(v: View[Row], m: ViewMut[Row]) -> Int { return put_under(v[0], m) }
//iron:borrow
func main() {
    println("{relay(give_two, hold_and_put)}")
}
IRON
relayed_verdict() {   # $1: what was done, $2: ok or E0377; the stub is on stdin
    cat > edited.iron-stub
    pack edited.iron-stub relayed
    if "${IRONC}" check --packed-source package.iron > check.log 2>&1; then
        [ "$2" = ok ] || { cat check.log; fail "$1: accepted"; }
    else
        [ "$2" = E0377 ] || { cat check.log; fail "$1: rejected"; }
        grep -q '^error\[E0377\]' check.log || { cat check.log; fail "$1: not E0377"; }
    fi
}
relayed_verdict "relayed: the stub as written" ok < "${STUB}"
sed -E -e 's/^-- iron-stub-borrow: 35$/-- iron-stub-borrow: 11/' \
    -e '/iron:changes/s/ passes\([0-9_:]*\)([^ {]|\{[^}]*\})*//g' "${STUB}" > format11.iron-stub
grep -q 'iron:changes.* passes(' format11.iron-stub && fail "format 11: a passes item is left"
relayed_verdict "format 11" E0377 < format11.iron-stub
pack format11.iron-stub held
"${IRONC}" check --packed-source package.iron > check.log 2>&1 ||
    { cat check.log; fail "format 11: a function that is given no function of functions is rejected"; }
# A `passes` item that cannot be read is no list.
passes_line() {   # $1: what replaces the passes item of `relay`
    awk -v with="$1" '{ if (prev ~ /iron:changes/ && $0 ~ /^pub func relay\(/) sub(/passes[^ ]*/, with, prev); if (NR > 1) print prev; prev = $0 } END { print prev }' "${STUB}" > passes.iron-stub
    cmp -s passes.iron-stub "${STUB}" && fail "passes_line $1: the stub was not edited"
    cat passes.iron-stub
}
passes_line 'passes(0:0)' | relayed_verdict "a passes item with no function" E0377
passes_line 'passes(x:0)param(1)' | relayed_verdict "a passes item with no index" E0377
passes_line 'passes(0:0)param(1' | relayed_verdict "a passes item cut short" E0377
# Without param(1) the checker no longer knows which function receives
# the views. It conservatively rejects the two globals (#3218).
passes_line 'passes(0:0)any' | relayed_verdict "passes(0:0)any with globals" E0377
passes_line 'passes(_)any' | relayed_verdict "passes(_)any" E0377

# The same item still identifies the giver and slot. With two private
# local lists the views are disjoint even for an unknown recipient.
sed 's/relay(give_two, /relay(give_local, /' relayed.iron > local.iron
cat >> local.iron <<'IRON'
func give_local(g: func(View[Row], ViewMut[Row]) -> Int) -> Int {
    var a: [Row] = [Row(name(1))]
    var b: [Row] = [Row(name(2))]
    return g(a.view(), b.view_mut())
}
IRON
mv local.iron relayed.iron
relayed_verdict "local lists: the stub as written" ok < "${STUB}"
passes_line 'passes(0:0)any' | relayed_verdict "passes(0:0)any with local lists" ok
passes_line 'passes(_)any' | relayed_verdict "passes(_)any with local lists" E0377

# An item that is cut short does not hide the ones after it.
awk '{ if (prev ~ /iron:changes none/ && $0 ~ /^pub func peek\(/) sub(/none/, "calls(Poker handle{Cell}{shared Cell}.s calls(Poker.poke)", prev); if (NR > 1) print prev; prev = $0 } END { print prev }' "${STUB}" | unread "a call item cut short"

# What the library's blocks change is stated once for the stub, the blocks
# of types it does not declare included.
grep -A1 -x '//iron:changes .*handle{Cell}{shared Cell}\.e.*' "${STUB}" | grep -qx 'func __iron_changes_blocks_cells() {' ||
    fail "the stub does not state what the library's blocks change"
grep -q '__iron_changes_blocks' .iron-build/runs-stub.c && fail "the consumer's C names __iron_changes_blocks"

# A verdict kept in the borrow cache is not used once a block's list in the
# stub is another: no function of the consumer names the block.
cat > cached.iron <<'IRON'
func width(k: String, n: Int) -> Int { return k.upper().len() + n }
//iron:borrow
func show(c: shared Cell, w: Wiper) -> Int {
    return width(c.xs[0], w.n)
}
func main() { println("cached") }
IRON
awk '{ if ($0 ~ /^    drop \{/ && prev ~ /iron:changes handle\{Cell\}\{shared Cell\}\.xs/) sub(/handle.*/, "none", prev); if (NR > 1) print prev; prev = $0 } END { print prev }' "${STUB}" |
    sed 's/^\/\/iron:changes .*handle{Cell}{shared Cell}\.xs.*$/\/\/iron:changes none/' > quiet.iron-stub
cmp -s quiet.iron-stub "${STUB}" && fail "cached: the stub was not edited"
pack quiet.iron-stub cached
IRON_BORROW_CACHE_MIN_FUNCS=0 "${IRONC}" check --borrow-cache-dir=cache --packed-source package.iron > check.log 2>&1 ||
    { cat check.log; fail "cached: rejected with a block that changes nothing"; }
pack "${STUB}" cached
IRON_BORROW_CACHE_MIN_FUNCS=0 "${IRONC}" check --borrow-cache-dir=cache --packed-source package.iron > check.log 2>&1 &&
    fail "cached: a verdict of the cache outlived the block's list"
grep -q '^error\[E0377\]' check.log || { cat check.log; fail "cached: not E0377"; }

# The line is the compiler's to write, in a stub.
cat > written.iron <<'IRON'
//iron:changes none
func quiet() -> Int { return 1 }
func main() { println("{quiet()}") }
IRON
"${IRONC}" check written.iron > check.log 2>&1 && fail "\`//iron:changes\` in a program: accepted"
grep -q '^error\[E0382\].*`//iron:changes` outside a library stub' check.log || { cat check.log; fail "\`//iron:changes\` in a program: wording"; }

[ -z "${OLD}" ] || echo "accepted before the fix:${NEWLY}"
[ -z "${OLD}" ] || echo "of those, read freed memory when built before the fix:${PROVEN}"
echo "stub_changes OK: ${REJECTED} rejected, ${ACCEPTED} accepted, the same with the stub and with the source"
