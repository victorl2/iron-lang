#!/usr/bin/env bash
# A task that reaches a global of a library through the library's stub
# (#1721). The thread rule reports a read of a global by a task when some
# function writes the global, and it learns that from bodies; a stub has
# none, and the library's globals have no declaration in the consumer. A
# global a stub names therefore counts as written, and it is never taken
# for a global of the consumer that happens to have its name. Every
# consumer here is checked against the stub and against the same program
# with the library's source in it, in the three modes.
# Usage: stub_thread_globals.sh IRON_BIN [MAIN_IRONC]
# With MAIN_IRONC (a compiler from before the fix) the programs it accepted
# against the stub are listed, and those that race and can be written with
# the library's source are built with it under the thread sanitizer, which
# must report the race.
set -uo pipefail
IRON="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
BIN="$(dirname "${IRON}")"
IRONC="${BIN}/ironc"
OLD="${2:-}"
[ -z "${OLD}" ] || OLD="$(cd "$(dirname "${OLD}")" && pwd)/$(basename "${OLD}")"
export PATH="${BIN}:${PATH}"
WORK="$(mktemp -d -t iron-stub-thread-globals-XXXXXX)"
trap '[ -n "${KEEP:-}" ] || rm -rf "${WORK}"' EXIT
fail() { echo "FAIL: $*"; exit 1; }
mkdir -p "${WORK}/lib/src"
cd "${WORK}/lib"

cat > iron.toml <<'TOML'
[package]
name = "meters"
version = "0.1.0"
type = "lib"
TOML

cat > src/lib.iron <<'IRON'
var counter: Int = 5
-- A `var` no function of the library writes.
var quiet: Int = 7
val LIMIT: Int = 9
-- A function value that captures nothing.
val hook: func() -> Int = func() -> Int { return 1 }
var names: [Int] = []
var unseen: Int = 0

pub func read_it() -> Int { return counter }
pub func write_it() { counter = counter + 1 }
pub func read_quiet() -> Int { return quiet }
pub func read_limit() -> Int { return LIMIT }
pub func run_hook() -> Int { return hook() }
pub func count_names() -> Int { return names.len() }
pub func add_name(n: Int) { names.push(n) }
pub func plus_one(n: Int) -> Int { return n + 1 }
-- Written only by a function the stub does not have.
func bump_unseen() { unseen = unseen + 1 }
pub func read_unseen() -> Int { return unseen }

pub object Meter {
    pub val k: Int
    pub readonly func level() -> Int { return self.k + counter }
}
IRON
# Inspect the archive before linking a consumer. The consumer's own
# instrumentation would hide a library compiled without IRON_CFLAGS (#1735).
case "$(uname -s)-$(uname -m)" in
    Linux-x86_64|Linux-aarch64|Darwin-x86_64|Darwin-arm64)
        IRON_CFLAGS="-fsanitize=thread -g -O1" iron build > build.log 2>&1 ||
            { cat build.log; fail "thread-sanitized library build"; }
        nm -u target/libmeters.a > symbols || fail "reading the archive"
        grep -Eq '__tsan_(read|write)' symbols || fail "no instrumented access in the archive"
        ;;
esac
iron build > build.log 2>&1 || { cat build.log; fail "library build"; }
STUB="${WORK}/lib/target/meters.iron-stub"
[ -f "${STUB}" ] || fail "no stub written"
grep -qxF '//iron:summary globals(r: counter)' "${STUB}" || { cat "${STUB}"; fail "the stub does not name the global read"; }
grep -qxF '//iron:summary globals(r: quiet)' "${STUB}" || { cat "${STUB}"; fail "the stub does not name the unwritten global"; }
cd "${WORK}"

pack() {   # $1: stub, $2: consumer
    {
        printf '%s\n' "-- @file: \"meters.iron-stub\" @line: 1 @lines: $(wc -l < "$1" | tr -d ' ')"
        cat "$1"
        printf '%s\n' '-- @file: "app.iron" @line: 1'
        cat "$2"
    } > package.iron
}

# The sanitizer, when a compiler from before the fix is given.
TSAN=""
if [ -n "${OLD}" ]; then
    cat > probe.iron <<'IRON'
var hits = 0
func main() {
    val t = spawn("writer") {
        for i in range(20000) { hits = hits + 1 }
        return 0
    }
    for i in range(20000) { hits = hits + 1 }
    await t
    println("{hits > 0}")
}
IRON
    if IRON_CFLAGS="-fsanitize=thread -g -O1" "${OLD}" build probe.iron -o probe > probe.build 2>&1 &&
        TSAN_OPTIONS="halt_on_error=0 exitcode=0" ./probe 2>&1 | grep 'WARNING: ThreadSanitizer: data race' > /dev/null; then
        TSAN=yes
    else
        echo "no thread-sanitized build here: the programs are not run"
    fi
fi

REJECTED=0
ACCEPTED=0
OVER=0
NEWLY=""
PROVEN=""
# $1: name, $2: verdict with the stub (ok | E0380), $3: verdict with the
# source (ok | E0380 | none: the program cannot be written with the source),
# $4: `race` when the program races at run time; the consumer on stdin,
# which marks its functions itself.
both() {
    local name="$1" stub_want="$2" source_want="$3" race="${4:-}"
    cat > "${name}.iron"
    pack "${STUB}" "${name}.iron"
    cat lib/src/lib.iron "${name}.iron" > "${name}-source.iron"
    local side want rc
    for side in stub source; do
        want="${stub_want}"
        [ "${side}" = stub ] || want="${source_want}"
        [ "${want}" != none ] || continue
        for mode in "--borrow-check=off" --borrow-check=on --borrow-check=strict; do
            if [ "${side}" = stub ]; then
                "${IRONC}" check ${mode} --packed-source package.iron > check.log 2>&1; rc=$?
            else
                "${IRONC}" check ${mode} "${name}-source.iron" > check.log 2>&1; rc=$?
            fi
            if [ "${want}" = ok ]; then
                grep -q '^error\[E0380\]' check.log && { cat check.log; fail "${name} ${side} ${mode}: E0380"; }
                [ "${mode}" != "--borrow-check=off" ] || [ "${rc}" = 0 ] || { cat check.log; fail "${name} ${side}: rejected"; }
            else
                [ "${rc}" != 0 ] || fail "${name} ${side} ${mode}: accepted"
                grep -q '^error\[E0380\]' check.log || { cat check.log; fail "${name} ${side} ${mode}: not E0380"; }
                [ "${mode}" != "--borrow-check=off" ] || ! grep '^error' check.log | grep -qv '^error\[E0380\]' ||
                    { cat check.log; fail "${name} ${side}: another error"; }
            fi
        done
    done
    if [ "${stub_want}" = ok ]; then ACCEPTED=$((ACCEPTED + 1)); else REJECTED=$((REJECTED + 1)); fi
    [ "${stub_want}" = "${source_want}" ] || [ "${source_want}" = none ] || OVER=$((OVER + 1))
    # A program the fix newly rejects races when the compiler before it
    # builds it. The old compiler ignored IRON_CFLAGS for archives, so the
    # sanitizer would not see the library's side: the program that is run
    # is the one with the library's source in it, unchecked.
    if [ "${stub_want}" != ok ] && [ -n "${OLD}" ]; then
        pack "${STUB}" "${name}.iron"
        "${OLD}" check --borrow-check=on --packed-source package.iron > old.log 2>&1 || return 0   # rejected before too
        NEWLY="${NEWLY} ${name}"
        [ "${race}" = race ] && [ -n "${TSAN}" ] || return 0
        grep -v '^//iron:borrow$' "${name}-source.iron" > "${name}-unchecked.iron"
        IRON_CFLAGS="-fsanitize=thread -g -O1" "${OLD}" build "${name}-unchecked.iron" -o "${name}-old" > old.log 2>&1 ||
            { cat old.log; fail "${name}: building with the older compiler"; }
        local found="" i
        for i in 1 2 3; do
            TSAN_OPTIONS="halt_on_error=0 exitcode=0" "./${name}-old" > tsan.log 2>&1
            if grep -q 'WARNING: ThreadSanitizer: data race' tsan.log; then found=yes; break; fi
        done
        [ -n "${found}" ] || { cat tsan.log; fail "${name}: accepted before, and the sanitizer reports nothing"; }
        PROVEN="${PROVEN} ${name}"
    fi
}

# The program of the issue.
both issue E0380 E0380 race <<'IRON'
//iron:borrow
func main() {
    val workers = Pool("p", 2)
    val h = spawn("w", workers) { return read_it() }
    write_it()
    println("{await h}")
}
IRON
"${IRONC}" check --borrow-check=on --packed-source package.iron > check.log 2>&1
pack "${STUB}" issue.iron
"${IRONC}" check --packed-source package.iron > check.log 2>&1
grep -qF 'error[E0380]: task `w` calls `read_it`, which reads the global `counter`, which its library may write without a lock' check.log ||
    { cat check.log; fail "issue: wording"; }

# No function of this consumer writes the global: the library's own may,
# as the source says they do.
both read-only E0380 E0380 <<'IRON'
//iron:borrow
func main() {
    val h = spawn("w") { return read_it() }
    println("{await h}")
}
IRON

# The writer is a function the stub does not have.
both unseen-writer E0380 E0380 <<'IRON'
//iron:borrow
func main() {
    val h = spawn("w") { return read_unseen() }
    println("{await h}")
}
IRON

# Through a function of the consumer.
both wrapped E0380 E0380 race <<'IRON'
func wrap() -> Int { return read_it() + 1 }
//iron:borrow
func main() {
    val h = spawn("w") { return wrap() }
    write_it()
    println("{await h}")
}
IRON
pack "${STUB}" wrapped.iron
"${IRONC}" check --packed-source package.iron > check.log 2>&1
grep -qF 'task `w` calls `wrap`, which reads the global `counter` (in `read_it`), which its library may write' check.log ||
    { cat check.log; fail "wrapped: the library function is not named"; }

# Through a method of a library type.
both method E0380 E0380 race <<'IRON'
//iron:borrow
func main() {
    val m = Meter(2)
    val h = spawn("w") { return m.level() }
    write_it()
    println("{await h}")
}
IRON

# A list of the library, grown on the main thread.
both list E0380 E0380 race <<'IRON'
//iron:borrow
func main() {
    val h = spawn("w") { return count_names() }
    add_name(3)
    println("{await h}")
}
IRON

# A parallel loop.
both parallel-for E0380 E0380 <<'IRON'
//iron:borrow
func main() {
    for i in range(4) parallel {
        val n = read_it()
    }
    println("done")
}
IRON

# A write was reported before the fix and still is.
both write E0380 E0380 <<'IRON'
//iron:borrow
func main() {
    val h = spawn("w") {
        write_it()
        return 0
    }
    println("{await h}")
}
IRON

# Nothing a task may not do.
both constant ok ok <<'IRON'
//iron:borrow
func main() {
    val h = spawn("w") { return read_limit() + plus_one(1) }
    println("{await h}")
}
IRON
both no-task ok ok <<'IRON'
//iron:borrow
func main() {
    write_it()
    println("{read_it()} {read_quiet()} {run_hook()} {count_names()}")
}
IRON
both after-await ok ok <<'IRON'
//iron:borrow
func main() {
    val h = spawn("w") { return plus_one(1) }
    val n = await h
    write_it()
    println("{n} {read_it()}")
}
IRON

# Rejected through the stub and accepted with the source: the stub does
# not say that no function of the library writes the global (#1734).
both unwritten-var E0380 ok <<'IRON'
//iron:borrow
func main() {
    val h = spawn("w") { return read_quiet() }
    println("{await h}")
}
IRON
# A global that holds a function whose type is not `threadsafe func` is
# called by a task: rejected both ways, by the type (#1763).
both plain-function-value E0380 E0380 <<'IRON'
//iron:borrow
func main() {
    val h = spawn("w") { return run_hook() }
    println("{await h}")
}
IRON

# A global of the consumer with the name of one of the library is another
# variable. (With the library's source the two are one program, which may
# not declare a name twice: there is no source verdict.)
# The consumer's is a lock: the library's is not guarded by it.
both same-name-lock E0380 none <<'IRON'
val counter = Mutex(0)
//iron:borrow
func main() {
    val h = spawn("w") {
        write_it()
        return 0
    }
    write_it()
    println("{await h} {read_it()}")
}
IRON
# The consumer's is never written: the library's is.
both same-name-val E0380 none <<'IRON'
val counter: Int = 1
//iron:borrow
func main() {
    val h = spawn("w") { return read_it() + counter }
    write_it()
    println("{await h}")
}
IRON
# A function that reads both: the library's is not lost behind the
# consumer's in its summary.
both same-name-both E0380 none <<'IRON'
var counter: Int = 1
func mine() -> Int { return counter }
func each_of_them() -> Int { return mine() + read_it() }
//iron:borrow
func main() {
    val h = spawn("w") { return each_of_them() }
    write_it()
    println("{await h}")
}
IRON
# The consumer's own, which nothing writes, is read by a task as before.
both same-name-own ok none <<'IRON'
var quiet: Int = 1
func mine() -> Int { return quiet }
//iron:borrow
func main() {
    val h = spawn("w") { return mine() + plus_one(1) }
    println("{await h} {read_quiet()}")
}
IRON
# The consumer's own, written on the main thread while the task reads it,
# is reported as the consumer's.
both same-name-own-written E0380 none <<'IRON'
var quiet: Int = 1
func mine() -> Int { return quiet }
//iron:borrow
func main() {
    val h = spawn("w") { return mine() }
    quiet = 2
    println("{await h}")
}
IRON
pack "${STUB}" same-name-own-written.iron
"${IRONC}" check --packed-source package.iron > check.log 2>&1
grep -qF 'calls `mine`, which reads the global `quiet`, which is written without a lock' check.log ||
    { cat check.log; fail "same-name-own-written: wording"; }

[ -z "${OLD}" ] || echo "accepted before the fix:${NEWLY}"
[ -z "${OLD}" ] || echo "of those, a race under the thread sanitizer when built before the fix:${PROVEN}"
echo "stub_thread_globals OK: ${REJECTED} rejected, ${ACCEPTED} accepted; ${OVER} rejected with the stub only"
