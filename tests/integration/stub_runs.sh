#!/usr/bin/env bash
# A library function that runs the function it is given, in a consumer of
# its `.iron-stub` (#1723). The rule on loops (E0377) takes a lambda or a
# named function passed to a callee to run during the call when the callee
# may call that parameter. That fact is the `calls` item of the callee's
# summary, which a stub states above the declaration; it used to be read
# from the callee's body, and a stub has none. Every consumer here is
# checked against the stub and against the same program with the library's
# source in it: the two verdicts must be the same.
# Usage: stub_runs.sh IRON_BIN [MAIN_IRONC]
# With MAIN_IRONC (a compiler from before the fix) each program that is
# rejected now and replaces the list is built with it against the stub and
# run: it must stop with the trap of the list.
set -uo pipefail
IRON="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
BIN="$(dirname "${IRON}")"
IRONC="${BIN}/ironc"
OLD="${2:-}"
export PATH="${BIN}:${PATH}"
WORK="$(mktemp -d -t iron-stub-runs-XXXXXX)"
trap '[ -n "${KEEP:-}" ] || rm -rf "${WORK}"' EXIT
fail() { echo "FAIL: $*"; exit 1; }
mkdir -p "${WORK}/lib/src"
cd "${WORK}/lib"

cat > iron.toml <<'TOML'
[package]
name = "runs"
version = "0.1.0"
type = "lib"
TOML

cat > src/lib.iron <<'IRON'
var kept: func() -> Void = func() { }
var fired = 0

-- Calls it.
pub func invoke(f: func() -> Void) { f() }
-- Hands it to a function that calls it.
pub func invoke2(f: func() -> Void) { invoke(f) }
-- Calls it on one path only.
pub func maybe(f: func() -> Void, yes: Bool) {
    if yes { f() }
}
-- Calls it and keeps it.
pub func invoke_keep(f: func() -> Void) {
    f()
    kept = f
}
-- Keeps it: it does not run during the call.
pub func keep_only(f: func() -> Void) { kept = f }
-- Keeps it and replaces an element of a list it is given: the stub cannot
-- write what it changes, and states `all` (#2135).
pub func keep_and_set(var xs: [String], f: func() -> Void) {
    kept = f
    xs[0] = "replaced by the library, long enough for the heap"
}
-- Replaces an element of a list it is given (#2135).
pub func set_first(var xs: [String]) {
    xs[0] = "replaced by the library, long enough for the heap"
}
-- Adds to the list on one path and replaces an element on the other: the
-- list of changes names the list, and keeps the element under it (#2135).
pub func grow_or_set(var xs: [String], yes: Bool) {
    if yes {
        xs.push("added by the library, long enough for the heap")
    }
    xs[0] = "replaced by the library, long enough for the heap"
}
-- Keeps the one it is given and runs the one it kept before (#2288).
pub func swap_run(f: func() -> Void) {
    val old = kept
    kept = f
    old()
}
-- A list behind a handle the library kept, and a function that replaces
-- an element of it; its list of changes cannot be written (it also assigns
-- the function it keeps) (#2288).
pub object Board {
    pub var lines: [String]
    pub var pair: [String; 2]
    pub init() {
        self.lines = ["board one long enough for the heap", "board two long enough for the heap"]
        self.pair = ["pair one long enough for the heap", "pair two long enough for the heap"]
    }
}
var board: shared Board = shared Board()
pub func hold_board(b: shared Board) { board = b }
pub func wipe_board() {
    board.lines[0] = "replaced by the library, long enough for the heap"
    kept = kept
}
-- Replaces an element of the fixed array behind the handle. The type in
-- its list of changes is `[String; 2]`, as a consumer's checker sees it,
-- though the backend holds it as `[String; <=2]` by the time the stub is
-- written (#2288).
pub func set_pair() { board.pair[1] = "replaced by the library, long enough for the heap" }
-- Adds to a bounded vector it is given, or empties it (#2288).
pub func add_one(var bv: [String; <=4]) {
    if bv.len() < 4 { bv.push("added by the library, long enough for the heap") }
}
pub func drain(var bv: [String; <=4]) { bv.clear() }
-- More places under the vector it adds to than a list of changes keeps: 65
-- places behind lists stored in the element, which the variable of a loop
-- does not hold (it has the header of such a list and reads its buffer
-- where it is), and then a String, which it does (#2288).
pub object Leaf {
    pub var a: String
    pub var b: String
    pub var c: String
    pub var d: String
    pub var e: String
    pub init() {
        self.a = "leaf a long enough for the heap"
        self.b = "leaf b long enough for the heap"
        self.c = "leaf c long enough for the heap"
        self.d = "leaf d long enough for the heap"
        self.e = "leaf e long enough for the heap"
    }
}
pub object Wide {
WIDE_FIELDS
    pub var label: String
    pub init() {
WIDE_INITS
        self.label = "wide label long enough for the heap"
    }
}
pub func churn(var rows: [Wide; <=4], yes: Bool) {
    if yes {
        if rows.len() < 4 { rows.push(Wide()) }
    }
WIDE_WRITES
    rows[0].label = "replaced by the library, long enough for the heap"
}
-- Does nothing with it.
pub func ignore(f: func() -> Void) { fired = fired + 1 }
-- Calls it in a loop over a list it is given.
pub func each(xs: [String], f: func(String) -> Void) {
    for x in xs { f(x) }
}
-- Calls it while it holds an element.
pub func with_elem(var s: String, f: func() -> Void) {
    s = "an element that is long enough for the heap"
    f()
}

pub interface Runner { readonly func run(f: func() -> Void) }
pub object Direct impl Runner {
    pub val n: Int
    pub readonly func run(f: func() -> Void) { f() }
}
-- Hands it to a method of an interface, whose implementation calls it.
pub func via_iface(r: Runner, f: func() -> Void) { r.run(f) }

pub object Shelf {
    pub var items: [String]
    pub init() {
        self.items = ["shelf one long enough for the heap", "shelf two long enough for the heap"]
    }
    pub func run(f: func() -> Void) { f() }
    pub func skip(f: func() -> Void) { fired = fired + 1 }
}
IRON
{
    fields=""; inits=""; writes=""
    for i in $(seq 1 13); do
        fields="${fields}    pub var t${i}: [Leaf]\n"
        inits="${inits}        self.t${i} = [Leaf()]\n"
        for part in a b c d e; do
            writes="${writes}    rows[0].t${i}[0].${part} = \"another tag long enough for the heap\"\n"
        done
    done
    awk -v f="${fields}" -v i="${inits}" -v w="${writes}" '
        $0 == "WIDE_FIELDS" { printf "%s", f; next }
        $0 == "WIDE_INITS" { printf "%s", i; next }
        $0 == "WIDE_WRITES" { printf "%s", w; next }
        { print }' src/lib.iron > src/lib.iron.new && mv src/lib.iron.new src/lib.iron
}
iron build > build.log 2>&1 || { cat build.log; fail "library build"; }
STUB="${WORK}/lib/target/runs.iron-stub"
[ -f "${STUB}" ] || fail "no stub"
cd "${WORK}"

# The fact the rule reads is in the stub.
expect_line() {   # $1: the declaration, $2: the line above it that must be there
    grep -B4 -F -- "$1" "${STUB}" | grep -qF -- "$2" ||
        { grep -B4 -F -- "$1" "${STUB}"; fail "above \`$1\` the stub does not state \`$2\`"; }
}
reject_line() {
    grep -B4 -F -- "$1" "${STUB}" | grep -F -- "$2" | grep -qv -F -- "$3" ||  return 0
    grep -B4 -F -- "$1" "${STUB}"; fail "above \`$1\` the stub states \`$2\`"
}
expect_line 'pub func invoke(f: func() -> Void) {' '//iron:summary calls(f)'
expect_line 'pub func invoke2(f: func() -> Void) {' '//iron:summary calls(f)'
expect_line 'pub func maybe(f: func() -> Void, yes: Bool) {' '//iron:summary calls(f)'
expect_line 'pub func invoke_keep(f: func() -> Void) {' 'calls(f)'
# A type that implements Runner may be in the program that uses the library.
expect_line 'pub func via_iface(r: Runner, f: func() -> Void) {' '//iron:summary reads-within(r.*), calls(f)'
expect_line '    pub func run(f: func() -> Void) {' '//iron:summary calls(f)'
grep -B4 -F 'pub func keep_only(f: func() -> Void) {' "${STUB}" | grep -q 'calls(f)' &&
    fail "keep_only states calls(f)"
# What a list that cannot be written says after `all` (#2288): what the
# function changes far from what it is given.
expect_line 'pub func keep_only(f: func() -> Void) {' '//iron:changes all global(kept){}* blocks'
expect_line 'pub func keep_and_set(var xs: [String], f: func() -> Void) {' '//iron:changes all global(kept){}* blocks'
expect_line 'pub func swap_run(f: func() -> Void) {' '//iron:changes all blocks global(kept){}* runs'
expect_line 'pub func wipe_board() {' \
    '//iron:changes all handle{Board}{shared Board}.lines{[String]}[] global(kept){}* blocks'
expect_line 'pub func set_pair() {' '//iron:changes handle{Board}{shared Board}.pair{[String; 2]}[]'
expect_line 'pub func add_one(var bv: [String; <=4]) {' '//iron:changes param(0){[String; <=4]}+'
expect_line 'pub func drain(var bv: [String; <=4]) {' '//iron:changes param(0){[String; <=4]}'
grep -B4 -F 'pub func churn(var rows: [Wide; <=4], yes: Bool) {' "${STUB}" | grep -q '^//iron:changes param(0){\[Wide; <=4\]}\* ' ||
    { grep -B4 -F 'pub func churn(' "${STUB}" | cut -c1-200; fail "churn does not state \`param(0){[Wide; <=4]}*\`"; }
grep -B4 -F 'pub func ignore(f: func() -> Void) {' "${STUB}" | grep -q 'calls(f)' &&
    fail "ignore states calls(f)"

cat > pre.iron <<'IRON'
var names: [String] = ["name one long enough for the heap", "name two long enough for the heap"]
var few: [String; <=4] = ["few one long enough for the heap", "few two long enough for the heap"]
var rows: [Wide; <=4] = [Wide(), Wide()]
func redo() { names[0] = "replaced by the program, long enough for the heap" }
func clear_names() { names = [] }
func grow() { names.push("another name long enough for the heap") }
func calm() { println("{names.len()}") }
-- A function of the program between the loop and the library.
func wrap(f: func() -> Void) { invoke(f) }
func wrap_each(xs: [String], f: func() -> Void) {
    for x in xs { invoke(f) }
}
IRON

pack() {   # $1: the stub, $2: name
    {
        printf '%s\n' "-- @file: \"runs.iron-stub\" @line: 1 @lines: $(wc -l < "$1" | tr -d ' ')"
        cat "$1"
        printf '%s\n' '-- @file: "app.iron" @line: 1'
        cat "$2.iron"
    } > package.iron
}

REJECTED=0
ACCEPTED=0
PROVEN=""
NEWLY=""
if [ -n "${OLD}" ]; then
    cp -r lib lib-old
    (cd lib-old && rm -rf target .iron-build && PATH="$(dirname "${OLD}"):${PATH}" iron build > build.log 2>&1) ||
        { cat lib-old/build.log; fail "library build with the older compiler"; }
fi
# $1: name, $2: E0377 or ok, $3: `no-trap` for a rejection the run-time
# check of the list does not stop (a `push` that does not move the list);
# the body of main is on stdin. The stub build and the source build give
# the verdict stated, in the three modes.
both() {
    local name="$1" want="$2" kind="${3:-}"
    { cat pre.iron; printf '%s\n' '//iron:borrow' 'func main() {'; cat; printf '%s\n' '}'; } > "${name}.iron"
    pack "${STUB}" "${name}"
    cat lib/src/lib.iron "${name}.iron" > vendored.iron
    for mode in "--borrow-check=off" --borrow-check=on --borrow-check=strict; do
        for side in stub source; do
            if [ "${side}" = stub ]; then
                "${IRONC}" check ${mode} --packed-source package.iron > check.log 2>&1
            else
                "${IRONC}" check ${mode} vendored.iron > check.log 2>&1
            fi
            local rc=$?
            if [ "${want}" = ok ]; then
                # Strict mode has reports of its own; the rule on loops has none here.
                grep -q '^error\[E0377\]' check.log && { cat check.log; fail "${name} ${side} ${mode}: E0377"; }
                [ "${mode}" != "--borrow-check=off" ] || [ "${rc}" = 0 ] || { cat check.log; fail "${name} ${side}: rejected"; }
            else
                [ "${rc}" != 0 ] || fail "${name} ${side} ${mode}: accepted"
                grep -q '^error\[E0377\]' check.log || { cat check.log; fail "${name} ${side} ${mode}: not E0377"; }
            fi
        done
    done
    if [ "${want}" = ok ]; then ACCEPTED=$((ACCEPTED + 1)); else REJECTED=$((REJECTED + 1)); fi
    # A program the fix newly rejects stops at the trap of the list when
    # the compiler before it builds it.
    if [ "${want}" != ok ] && [ -n "${OLD}" ]; then
        pack lib-old/target/runs.iron-stub "${name}"
        "${OLD}" check --packed-source package.iron > old.log 2>&1 || return 0   # rejected before too
        "${OLD}" build --packed-source package.iron -Llib-old/target -lruns -o "${name}-old" > old.log 2>&1 ||
            { cat old.log; fail "${name}: building with the older compiler"; }
        NEWLY="${NEWLY} ${name}"
        [ "${kind}" != no-trap ] || return 0
        { "./${name}-old" > run.log 2>&1; } 2> /dev/null
        [ $? != 0 ] || { cat run.log; fail "${name}: accepted before, and it runs to the end"; }
        grep -q 'list changed while a pointer to one of its elements is in use' run.log ||
            { cat run.log; fail "${name}: accepted before, and it does not stop at the trap of the list"; }
        PROVEN="${PROVEN} ${name}"
    fi
}

# The program of the issue.
both issue E0377 <<'IRON'
    for s in names {
        invoke(func() { clear_names() })
        println(s)
    }
IRON
pack "${STUB}" issue
"${IRONC}" check --packed-source package.iron > check.log 2>&1
grep -q 'cannot call `clear_names`, which changes list `names`, while a `for` loop over it is running' check.log ||
    { cat check.log; fail "issue: the report does not name clear_names and the loop"; }
# Its variants: a function of the program by name, a library function that
# hands the function on, a method.
both named E0377 no-trap <<'IRON'
    for s in names {
        invoke(grow)
        println(s)
    }
IRON
both named_clear E0377 <<'IRON'
    for s in names {
        invoke(clear_names)
        println(s)
    }
IRON
both handed_on E0377 <<'IRON'
    for s in names {
        invoke2(func() { clear_names() })
        println(s)
    }
IRON
both one_path E0377 <<'IRON'
    for s in names {
        maybe(func() { clear_names() }, s.len() > 0)
        println(s)
    }
IRON
both method E0377 <<'IRON'
    var b = Shelf()
    for s in names {
        b.run(func() { clear_names() })
        println(s)
    }
IRON
both method_named E0377 <<'IRON'
    var b = Shelf()
    for s in names {
        b.run(clear_names)
        println(s)
    }
IRON
# The change written in the lambda itself.
both direct_change E0377 <<'IRON'
    for s in names {
        invoke(func() { names = [] })
        println(s)
    }
IRON
# A function of the program hands it to the library.
both through_program E0377 <<'IRON'
    for s in names {
        wrap(func() { clear_names() })
        println(s)
    }
IRON
both through_program_loop E0377 <<'IRON'
    wrap_each(names, func() { clear_names() })
    println("{names.len()}")
IRON
# A lambda in a lambda: both run during the outer call.
both nested E0377 <<'IRON'
    for s in names {
        invoke(func() { invoke2(func() { clear_names() }) })
        println(s)
    }
IRON
# The callee calls it and keeps it: it runs during the call all the same.
# (With the source this was accepted too, and stopped at the trap.)
both called_and_kept E0377 <<'IRON'
    for s in names {
        invoke_keep(func() { clear_names() })
        println(s)
    }
IRON
both called_and_kept_named E0377 <<'IRON'
    for s in names {
        invoke_keep(clear_names)
        println(s)
    }
IRON
# Handed to a method of an interface whose implementation calls it.
both interface_inside E0377 <<'IRON'
    val d: Runner = Direct(1)
    for s in names {
        via_iface(d, func() { clear_names() })
        println(s)
    }
IRON
# The call itself is through the interface.
both interface_call E0377 <<'IRON'
    val d: Runner = Direct(1)
    for s in names {
        d.run(func() { clear_names() })
        println(s)
    }
IRON
both interface_call_named E0377 <<'IRON'
    val d: Runner = Direct(1)
    for s in names {
        d.run(clear_names)
        println(s)
    }
IRON
# The library iterates the list it is given while it runs the function.
both library_loop E0377 <<'IRON'
    each(names, func(s: String) { clear_names() })
    println("{names.len()}")
IRON
# The call holds an element of the list.
both element E0377 <<'IRON'
    with_elem(names[0], func() { clear_names() })
    println("{names.len()}")
IRON

# Accepted: the function does not run during the call, or it changes
# nothing that is held, or no loop is running.
both kept_not_called ok <<'IRON'
    for s in names {
        keep_only(func() { clear_names() })
        println(s)
    }
IRON
# A library function whose changes the stub states as `all` (#2135): it
# cannot name a variable of the program, so the element of the loop is its
# to replace only when the call gives it the list. (Replacing an element
# moves no list: no trap, the loop variable reads freed memory.)
both all_given_the_list E0377 no-trap <<'IRON'
    for s in names {
        keep_and_set(names, calm)
        println(s)
    }
IRON
expect_line 'pub func set_first(var xs: [String]) {' '//iron:changes param(0){[String]}[]'
expect_line 'pub func grow_or_set(var xs: [String], yes: Bool) {' \
    '//iron:changes param(0){[String]}+ param(0){[String]}[]'
# A library function that states the element it replaces, alone and under
# the list it may add to (#2135).
both element_stated E0377 no-trap <<'IRON'
    for s in names {
        set_first(names)
        println(s)
    }
IRON
both element_under_list E0377 no-trap <<'IRON'
    for s in names {
        grow_or_set(names, false)
        println(s)
    }
IRON
both all_given_another_list ok <<'IRON'
    var others = ["other one long enough for the heap", "other two long enough for the heap"]
    for s in names {
        keep_and_set(others, calm)
        println(s)
    }
    println(others[0])
IRON
both not_used ok <<'IRON'
    for s in names {
        ignore(func() { clear_names() })
        ignore(clear_names)
        println(s)
    }
IRON
both method_not_used ok <<'IRON'
    var b = Shelf()
    for s in names {
        b.skip(func() { clear_names() })
        println(s)
    }
IRON
both reads_only ok <<'IRON'
    for s in names {
        invoke(func() { calm() })
        invoke(calm)
        invoke2(calm)
        invoke_keep(calm)
        println(s)
    }
IRON
both after_the_loop ok <<'IRON'
    for s in names {
        println(s)
    }
    invoke(func() { clear_names() })
    invoke(grow)
    invoke_keep(clear_names)
IRON
both another_list ok <<'IRON'
    var b = Shelf()
    for s in b.items {
        invoke(func() { clear_names() })
        println(s)
    }
IRON
both library_loop_reads ok <<'IRON'
    each(names, func(s: String) { calm() })
    println("{names.len()}")
IRON

# What the stub states after `all` (#2288). A function the library kept and
# runs in a later call: `runs`.
both kept_run_later E0377 no-trap <<'IRON'
    keep_only(redo)
    for s in names {
        swap_run(calm)
        println(s)
    }
IRON
both kept_run_after_the_loop ok <<'IRON'
    keep_only(redo)
    for s in names {
        println(s)
    }
    swap_run(calm)
IRON
# An element replaced through a handle the library kept.
both kept_handle E0377 no-trap <<'IRON'
    val b = shared Board()
    hold_board(b)
    for s in b.lines {
        wipe_board()
        println(s)
    }
IRON
both kept_handle_other_list ok <<'IRON'
    val b = shared Board()
    hold_board(b)
    for s in names {
        wipe_board()
        println(s)
    }
IRON
# An element of a fixed array replaced through the handle: the type the
# stub names is the fixed array, not the bounded vector the backend made
# of it.
both kept_handle_fixed_array E0377 no-trap <<'IRON'
    val b = shared Board()
    hold_board(b)
    for s in b.pair {
        set_pair()
        println(s)
    }
IRON
# A bounded vector the library adds to (`+`) or empties.
both bounded_added_to ok <<'IRON'
    for s in few {
        add_one(few)
        println(s)
    }
IRON
both bounded_emptied E0377 no-trap <<'IRON'
    for s in few {
        drain(few)
        println(s)
    }
IRON
# More places under the list than its list of changes keeps: `*`.
both more_than_the_list_keeps E0377 no-trap <<'IRON'
    for r in rows {
        churn(rows, false)
        println(r.label)
    }
IRON
# Without the word the same program is accepted: the vector is added to,
# and the places the list still names lie behind lists the variable does
# not hold.
# (Without the line that lists the changes one by one for this rule, #1770.)
sed -e '/^ *\/\/iron:clashes /d' -e 's|^\(//iron:changes param(0){\[Wide; <=4\]}\)\*|\1+|' "${STUB}" > nostar.iron-stub
cmp -s "${STUB}" nostar.iron-stub && fail "no \`*\` to take out of the line of churn"
pack nostar.iron-stub more_than_the_list_keeps
"${IRONC}" check --borrow-check=strict --packed-source package.iron > check.log 2>&1 ||
    { cat check.log; fail "the line of churn without \`*\`: rejected, so the case does not test the word"; }

# A stub of format 8 has `all` alone, which does not say what the function
# changes far from what it is given: anything (#2288).
sed -e 's/^-- iron-stub-borrow: 19$/-- iron-stub-borrow: 8/' \
    -e 's|^\( *//iron:changes all\) [^l].*$|\1|' "${STUB}" > format8.iron-stub
pack format8.iron-stub kept_run_later
"${IRONC}" check --packed-source package.iron > check.log 2>&1 && fail "format 8, a kept function run later: accepted"
grep -q '^error\[E0377\]' check.log || { cat check.log; fail "format 8, a kept function run later: not E0377"; }

# A stub that does not state what a function changes (#2135): the function
# may change anything, the element the loop variable reads too.
grep -v -e '//iron:changes' -e '//iron:clashes' "${STUB}" > bare.iron-stub
pack bare.iron-stub kept_not_called
"${IRONC}" check --packed-source package.iron > check.log 2>&1 && fail "no stated changes: accepted"
grep -q '`s` is an element of `names` as it sits there' check.log ||
    { cat check.log; fail "no stated changes: the loop variable is not held"; }

if [ -n "${OLD}" ]; then
    echo "newly rejected (accepted by the older compiler):${NEWLY}"
    echo "of those, stopped at the trap of the list when built with it:${PROVEN}"
fi
echo "stub_runs OK: ${REJECTED} rejected and ${ACCEPTED} accepted, the same with the stub and with the source"
