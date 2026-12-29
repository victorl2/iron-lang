#!/usr/bin/env bash
# A library function that leaves a task running with an object the caller
# holds (#2555, #2557): the caller learns it from the stub (`task-reads(T)`,
# `task-writes(T)`, `result-reads(T)`). Every consumer is checked against the
# stub and against the same program with the library's source in it, in the
# three modes, and gets one answer.
# Usage: stub_task_objects.sh IRON_BIN
set -uo pipefail
IRON="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
IRONC="$(dirname "${IRON}")/ironc"
export PATH="$(dirname "${IRON}"):${PATH}"
WORK="$(mktemp -d -t iron-stub-task-objects-XXXXXX)"
trap '[ -n "${KEEP:-}" ] || rm -rf "${WORK}"' EXIT
fail() { echo "FAIL: $*"; exit 1; }
mkdir -p "${WORK}/lib/src"
cd "${WORK}/lib"

cat > iron.toml <<'TOML'
[package]
name = "feeds"
version = "0.1.0"
type = "lib"
TOML
cat > src/lib.iron <<'IRON'
pub object Cell {
    pub var v: Int
    pub init(v: Int) { self.v = v }
    pub func bump() { self.v += 1 }
}
pub interface Runs {
    func start()
}
pub object Own impl Runs {
    pub val c: shared Cell
    pub init(c: shared Cell) { self.c = c }
    pub func start() {
        val c = self.c
        spawn("own") {
            c.bump()
            return 0
        }
    }
}
pub object Feed {
    pub val c: shared Cell
    pub init(c: shared Cell) { self.c = c }
    pub func watch() {
        val c = self.c
        spawn("watch") { return c.v }
    }
    pub func fill() {
        val c = self.c
        spawn("fill") {
            c.bump()
            return 0
        }
    }
    pub func start() -> Task[Int] {
        val c = self.c
        val t = spawn("start") { return c.v }
        return t.take()
    }
    pub func now() -> Int {
        val c = self.c
        val t = spawn("now") { return c.v }
        return await t
    }
}
pub func watcher() -> func(shared Cell) -> Void {
    return func(c: shared Cell) {
        spawn("watcher") { return c.v }
    }
}
IRON
iron build > build.log 2>&1 || { cat build.log; fail "library build"; }
STUB="${WORK}/lib/target/feeds.iron-stub"
[ -f "${STUB}" ] || fail "no stub written"
for item in 'task-reads(Cell)' 'task-writes(Cell)' 'result-reads(Cell)'; do
    grep -q "^ *//iron:summary .*${item}" "${STUB}" || { cat "${STUB}"; fail "the stub does not state ${item}"; }
done
cd "${WORK}"

COUNT=0
# $1: name, $2: ok or E0379; the body of the marked `main` on stdin.
both() {
    { printf '//iron:borrow\nfunc main() {\n    val cell = shared Cell(0)\n    var f = Feed(cell)\n'; cat; printf '}\n'; } > "$1.iron"
    {
        printf '%s\n' "-- @file: \"feeds.iron-stub\" @line: 1 @lines: $(wc -l < "${STUB}" | tr -d ' ')"
        cat "${STUB}"
        printf '%s\n' '-- @file: "app.iron" @line: 1'
        cat "$1.iron"
    } > "$1-stub.iron"
    cat lib/src/lib.iron "$1.iron" > "$1-source.iron"
    local side mode out rc
    for side in stub source; do
        for mode in "" --borrow-check=on --borrow-check=strict; do
            local packed=()
            [ "${side}" = source ] || packed=(--packed-source)
            out="$("${IRONC}" check ${mode:+"${mode}"} ${packed[@]+"${packed[@]}"} "$1-${side}.iron" 2>&1)"
            rc=$?
            if [ "$2" = ok ]; then
                [ "${rc}" = 0 ] || { echo "${out}"; fail "$1, ${side} ${mode}: refused"; }
            else
                [ "${rc}" != 0 ] || fail "$1, ${side} ${mode}: accepted"
                [ "$(grep -oE '^error\[E[0-9]+\]' <<< "${out}" | sort -u)" = "error[$2]" ] \
                    || { echo "${out}"; fail "$1, ${side} ${mode}: another error"; }
            fi
            COUNT=$((COUNT + 1))
        done
    done
}
both watch_write E0379 <<< '    f.watch()
    cell.bump()'
both fill_read E0379 <<< '    f.fill()
    println("{cell.v}")'
both start_late E0379 <<< '    val t = f.start()
    cell.bump()
    println("{await t}")'
both watcher_write E0379 <<< '    val w = watcher()
    w(cell)
    cell.bump()'
# The library's interface: its signature states what every type that
# implements it does (a consumer cannot add one, E0339).
both runs_two ok <<< '    var a: Runs = Own(shared Cell(1))
    var b: Runs = Own(shared Cell(2))
    a.start()
    b.start()'
both runs_twice E0379 <<< '    var a: Runs = Own(shared Cell(1))
    a.start()
    a.start()'
both watch_read ok <<< '    f.watch()
    println("{cell.v}")'
both write_first ok <<< '    cell.bump()
    f.watch()'
both start_awaited ok <<< '    val t = f.start()
    println("{await t}")
    cell.bump()'
both now ok <<< '    println("{f.now()}")
    cell.bump()'
both other_object ok <<< '    val mine = shared Cell(3)
    f.fill()
    mine.bump()
    println("{mine.v}")'
echo "stub_task_objects OK: ${COUNT} checks"
