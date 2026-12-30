#!/usr/bin/env bash
# Checked capabilities (#1131): the standard library declares the
# capabilities of every runtime function, `--report-caps`, the `caps` key of
# iron.toml and its vendored and test exemptions, and capabilities carried
# by a library's stub.
# Usage: caps_smoke.sh IRON_BIN
set -uo pipefail
IRON="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
BIN="$(dirname "${IRON}")"
IRONC="${BIN}/ironc"
export PATH="${BIN}:${PATH}"
WORK="$(mktemp -d -t iron-caps-XXXXXX)"
trap 'rm -rf "${WORK}"' EXIT
fail() { echo "FAIL: $*"; exit 1; }
expect_fail() {
    local re=$1; shift
    local out
    if out="$("$@" 2>&1)"; then echo "${out}"; fail "succeeded: $*"; fi
    grep -qE -- "${re}" <<< "${out}" || { echo "${out}"; fail "no '${re}' from: $*"; }
}
expect_ok() {
    local out
    out="$("$@" 2>&1)" || { echo "${out}"; fail "failed: $*"; }
}
cd "${WORK}"

# ── Every runtime function of the standard library states its capabilities
for m in raylib math io time log atomic os hint net http websocket encoding crypto json mysql ml url; do
    printf 'import %s\n\nfunc main() {\n}\n' "${m}" > "std_${m}.iron"
    out="$(IRON_CAPS_AUDIT=1 "${IRONC}" check "std_${m}.iron" 2>&1)" || { echo "${out}"; fail "import ${m}"; }
    grep -q 'E038[45]' <<< "${out}" && { echo "${out}"; fail "import ${m}: undeclared capabilities"; }
done

# ── The report ───────────────────────────────────────────────────────────
cat > app.iron <<'IRON'
import io
import time

//iron:caps none
func double(n: Int) -> Int {
    return n * 2
}

func load() -> String {
    return IO.read_file("missing.txt").value_or("")
}

func main() {
    println("{double(Time.now_ms() - Time.now_ms())} {len(load()) >= 0}")
}
IRON
out="$("${IRONC}" check app.iron --report-caps)" || { echo "${out}"; fail "report"; }
grep -qE '^none +double +app.iron:5 +\[caps none\]$' <<< "${out}" || { echo "${out}"; fail "report: double"; }
grep -qE '^io +load +app.iron:9$' <<< "${out}" || { echo "${out}"; fail "report: load"; }
grep -qE '^io time +main +app.iron:13$' <<< "${out}" || { echo "${out}"; fail "report: main"; }
grep -qxF 'functions: 3, 1 with no capability, 1 bounded' <<< "${out}" || { echo "${out}"; fail "report: totals"; }
grep -qxF 'capabilities: io 2, time 1' <<< "${out}" || { echo "${out}"; fail "report: per capability"; }
out="$("${IRONC}" check app.iron --report-caps=json)" || { echo "${out}"; fail "json report"; }
python3 - "${out}" <<'PY' || fail "json report content"
import json, sys
r = json.loads(sys.argv[1])
f = {x["name"]: x for x in r["functions"]}
assert f["load"]["caps"] == ["io"], f["load"]
assert f["load"]["via"]["io"] == {"call": "IO.read_file", "line": 10}, f["load"]
assert f["main"]["caps"] == ["io", "time"], f["main"]
assert f["main"]["via"]["io"]["call"] == "println", f["main"]
assert f["double"]["bound"] == [] and f["load"]["bound"] is None
assert r["totals"]["functions"] == 3 and r["totals"]["io"] == 2
PY
"${IRON}" check app.iron --report-caps > iron_report.txt 2>&1 || { cat iron_report.txt; fail "iron check --report-caps"; }
grep -qE '^none +double' iron_report.txt || { cat iron_report.txt; fail "iron check --report-caps: no report"; }
expect_fail "report-caps takes text or json" "${IRONC}" check app.iron --report-caps=xml
expect_fail "belongs to the check command" "${IRONC}" build app.iron --report-caps
expect_fail "caps takes" "${IRONC}" check app.iron --caps=disk
expect_fail "caps-path takes" "${IRONC}" check app.iron --caps-path=vendor/
# The package bound, as iron passes it, and a path rule that lifts it.
expect_fail "the package's \`caps = \"none\"\`" "${IRONC}" check app.iron --caps=none
expect_ok "${IRONC}" check app.iron --caps="io time"
expect_ok "${IRONC}" check app.iron --caps=none --caps-path=app=all

# ── A package: the manifest key, tests and vendored code ─────────────────
mkdir -p pkg/src pkg/vendor/own/src pkg/vendor/plain
cd pkg
manifest() { printf '[package]\nname = "pkg"\nversion = "0.1.0"\n%s\n' "$1" > iron.toml; }
cat > src/main.iron <<'IRON'
func shout(s: String) {
    println(s)
}

//iron:caps io
func main() {
    shout("{own_one() + plain_one()}")
}

test "shout prints" {
    shout("from a test")
}
IRON
printf 'pub func plain_one() -> Int {\n    println("plain")\n    return 1\n}\n' > vendor/plain/plain.iron
printf 'pub func own_one() -> Int {\n    return 1\n}\n' > vendor/own/src/lib.iron
printf '[package]\nname = "own"\nversion = "0.1.0"\ntype = "lib"\n' > vendor/own/iron.toml
manifest 'caps = "none"'
expect_fail "\`shout\` may use \`io\`, which the package's \`caps = \"none\"\` does not allow: it calls \`println\`" \
    "${IRON}" check
expect_fail 'E0384' "${IRON}" build
# A bound on the function replaces the package's; test blocks and vendored
# code without a `caps` of their own are not bound.
sed -i.bak 's/^func shout/\/\/iron:caps io\nfunc shout/' src/main.iron
expect_ok "${IRON}" check
[ "$("${IRON}" run 2>/dev/null | tail -1)" = 2 ] || fail "iron run with caps"
expect_ok "${IRON}" test
# A vendored package with its own `caps` follows it.
printf '[package]\nname = "own"\nversion = "0.1.0"\ntype = "lib"\ncaps = "none"\n' > vendor/own/iron.toml
printf 'pub func own_one() -> Int {\n    println("own")\n    return 1\n}\n' > vendor/own/src/lib.iron
expect_fail "\`own_one\` may use \`io\`, which the package's \`caps = \"none\"\`" "${IRON}" check
printf '[package]\nname = "own"\nversion = "0.1.0"\ntype = "lib"\ncaps = "disk"\n' > vendor/own/iron.toml
expect_fail 'invalid vendor/own/iron.toml: line 5: caps must be' "${IRON}" check
printf '[package]\nname = "own"\nversion = "0.1.0"\ntype = "lib"\n' > vendor/own/iron.toml
expect_ok "${IRON}" check --report-caps
out="$("${IRON}" check --report-caps 2>&1)"
grep -qE '^io +own_one +vendor/own/src/lib.iron:1$' <<< "${out}" || { echo "${out}"; fail "report: vendored function"; }
# A misspelled limit limits nothing: a name iron does not read stops the
# build, in the package's manifest and in a vendored one (#3265).
for c in build check run test; do
    manifest 'cpas = "none"'
    expect_fail "invalid iron.toml: line 4: unknown \[package\] key 'cpas'; did you mean 'caps'" "${IRON}" "${c}"
    manifest ''
    printf '[package]\nname = "own"\nversion = "0.1.0"\ntype = "lib"\ncpas = "none"\n' > vendor/own/iron.toml
    expect_fail "invalid vendor/own/iron.toml: line 5: unknown \[package\] key 'cpas'" "${IRON}" "${c}"
    printf '[package]\nname = "own"\nversion = "0.1.0"\ntype = "lib"\n' > vendor/own/iron.toml
done
manifest $'[capz]\nx = "y"'
expect_fail "invalid iron.toml: line 4: unknown table 'capz'" "${IRON}" check
# The key may be one a newer compiler knows: the constraint says so.
manifest $'newkey = "x"\niron = ">= 9999.0.0"'
expect_fail "unknown \[package\] key 'newkey'" "${IRON}" check
expect_fail "pkg requires iron >= 9999.0.0" "${IRON}" build
manifest 'caps = "disk"'
expect_fail 'caps must be "none", "all" or capabilities from' "${IRON}" check
manifest 'caps = "none io"'
expect_fail 'E0385' "${IRON}" check
cd "${WORK}"

# ── The initializer of a global (#3264) ──────────────────────────────────
# It runs before `main`, so the package's bound holds for it as for a
# function without a hint, and the report lists it.
cat > globals.iron <<'IRON'
import io

//iron:caps io
object Noisy {
    val n: Int
    drop {
        println("drop {self.n}")
    }
}

//iron:caps io
func made() -> Int {
    println("made")
    return 1
}

//iron:caps io
func pair() -> (Int, Int) {
    println("pair")
    return (1, 2)
}

val LIMIT: Int = 3
val WROTE: Result[Void, IOError] = IO.write_file("made_by_none", "x")
var count: Int = made()
val (left, right) = pair()
val CALLBACK: func() -> Int = made
val KEPT: Noisy? = Noisy(1)

//iron:caps none
func quiet() -> Int {
    return count + left + right + LIMIT
}

//iron:caps io
func main() {
    if WROTE.is_err() {
        println("not written")
    }
    println("{quiet()}")
}
IRON
out="$("${IRONC}" check globals.iron --report-caps)" || { echo "${out}"; fail "report: globals"; }
for g in 'WROTE \(initializer\)  globals.iron:24' 'count \(initializer\)  globals.iron:25' \
         'left, right \(initializer\)  globals.iron:26' 'CALLBACK \(initializer\)  globals.iron:27' \
         'KEPT \(initializer\)  globals.iron:28'; do
    grep -qE "^io +${g}$" <<< "${out}" || { echo "${out}"; fail "report: ${g}"; }
done
grep -q 'LIMIT' <<< "${out}" && { echo "${out}"; fail "report: a constant is listed"; }
grep -qE '^none +quiet ' <<< "${out}" || { echo "${out}"; fail "report: a reader of globals"; }
grep -qxF 'functions: 5, 1 with no capability, 5 bounded' <<< "${out}" || { echo "${out}"; fail "report: totals with globals"; }
grep -qxF 'initializers of globals with a capability: 5' <<< "${out}" || { echo "${out}"; fail "report: initializers"; }
out="$("${IRONC}" check globals.iron --report-caps=json)" || { echo "${out}"; fail "json report: globals"; }
python3 - "${out}" <<'PY' || fail "json report content: globals"
import json, sys
r = json.loads(sys.argv[1])
f = {x["name"]: x for x in r["functions"]}
assert f["WROTE"]["kind"] == "initializer" and f["main"]["kind"] == "function"
assert f["WROTE"]["via"]["io"] == {"call": "IO.write_file", "line": 24}, f["WROTE"]
assert r["totals"]["functions"] == 5 and r["totals"]["initializers"] == 5, r["totals"]
PY
out="$("${IRONC}" check globals.iron --caps=none 2>&1)" && { echo "${out}"; fail "initializers outside the bound"; }
for g in '`WROTE` may use `io`, which the package'"'"'s `caps = "none"` does not allow: it calls `IO.write_file`' \
         '`count` may use `io`, which the package'"'"'s `caps = "none"` does not allow: it calls `made`, which calls `println`' \
         '`left, right` may use `io`' '`CALLBACK` may use `io`' \
         '`KEPT` may use `io`, which the package'"'"'s `caps = "none"` does not allow: it uses a value for which the compiler runs `Noisy.drop`'; do
    grep -qF "the initializer of ${g}" <<< "${out}" || { echo "${out}"; fail "no E0384 for the initializer: ${g}"; }
done
grep -qF '`LIMIT`' <<< "${out}" && { echo "${out}"; fail "a constant is refused"; }
expect_ok "${IRONC}" check globals.iron --caps=io
# In a package, and in a vendored package that states its own bound.
mkdir -p gp/src gp/vendor/own/src
cd gp
printf '[package]\nname = "gp"\nversion = "0.1.0"\ncaps = "none"\n' > iron.toml
printf 'import io\n\nval HOST: Result[Void, IOError] = IO.write_file("made_by_none", "x")\n\nfunc main() {\n    if HOST.is_err() { return }\n}\n' > src/main.iron
expect_fail 'the initializer of `HOST` may use `io`' "${IRON}" check
expect_fail 'the initializer of `HOST` may use `io`' "${IRON}" run
[ -e made_by_none ] && fail "a package with caps = \"none\" wrote a file"
printf '[package]\nname = "gp"\nversion = "0.1.0"\n' > iron.toml
printf 'func main() {\n    println("{own_one()}")\n}\n' > src/main.iron
printf '[package]\nname = "own"\nversion = "0.1.0"\ntype = "lib"\ncaps = "none"\n' > vendor/own/iron.toml
printf 'import io\n\nval HOST: String = IO.read_file("/etc/hostname").value_or("none")\n\npub func own_one() -> Int {\n    return HOST.len()\n}\n' > vendor/own/src/lib.iron
expect_fail 'the initializer of `HOST` may use `io`' "${IRON}" check
printf '[package]\nname = "own"\nversion = "0.1.0"\ntype = "lib"\ncaps = "io"\n' > vendor/own/iron.toml
expect_ok "${IRON}" check
cd "${WORK}"

# ── What an interface or a function value holds (#1776) ─────────────────
# Each way such a value ends or is copied, by each place that holds it: the
# blocks behind it print, and `check` says so. What the function is lent
# (tests/integration/caps/held_values.iron) counts for its owner.
held() {   # $1: name, $2: the one block Noisy has, $3: the body of a `//iron:caps none` function
    cat > held.iron <<IRON
object Noisy {
    var n: Int
    init(n: Int) { self.n = n }
    $2 { println("$2 {self.n}") }
}
interface Thing { readonly func id() -> Int }
patch object Noisy impl Thing { readonly func id() -> Int { return self.n } }
object Plain impl Thing {
    val n: Int
    readonly func id() -> Int { return self.n }
}
object Crate { val t: Thing }
object Calls {
    var f: func() -> Int
    init(f: func() -> Int) { self.f = f }
}
enum Slot { Empty, Full(Thing) }
func mk(n: Int) -> Thing { return Noisy(n) }
func mkf(n: Int) -> func() -> Int {
    val k = Noisy(n)
    return func() -> Int { return k.n }
}
var slot: Thing? = null
var things: [Thing] = []
var fslot: [func() -> Int] = []
var fopt: Calls? = null

//iron:caps none
$3

func main() {}
IRON
    out="$("${IRONC}" check held.iron 2>&1)" && { echo "${out}"; fail "held: $1 is accepted"; }
    grep -qF '`quiet` may use `io`, which its `//iron:caps none` does not allow: it uses a value for which the compiler runs `Noisy.'"$2"'`, which calls `println`' <<< "${out}" \
        || { echo "${out}"; fail "held: $1"; }
    grep 'error\[' <<< "${out}" | grep -v E0384 && { echo "${out}"; fail "held: $1: another error"; }
}
held "optional set to null" drop 'func quiet() -> Int { slot = null
    return 1 }'
held "list emptied" drop 'func quiet() -> Int { things = []
    return 1 }'
held "list copied" copy 'func quiet() -> Int { val c = things.copy()
    return c.len() }'
held "copy of a parameter" copy 'func quiet(t: Thing) -> Int { val c = t.copy()
    return 1 }'
held "assigned through a var parameter" drop 'func quiet(var t: Thing) { t = Plain(1) }'
held "field of an object" copy 'func quiet(c: Crate) -> Int { val d = c.copy()
    return 1 }'
held "payload of an enum" drop 'func quiet(var s: Slot) { s = Slot.Empty }'
held "shared handle" drop 'func quiet(c: shared Crate) -> Int { val d = c
    return 1 }'
held "list of closures" drop 'func quiet() -> Int { fslot = []
    return 1 }'
held "closure in an optional object" drop 'func quiet() -> Int { fopt = null
    return 1 }'
held "closure in a field" drop 'func quiet(var c: Calls) { c.f = func() -> Int { return 1 } }'
held "closure assigned through a var parameter" drop 'func quiet(var f: func() -> Int) { f = func() -> Int { return 1 } }'

# ── A library's stub carries the capabilities ───────────────────────────
mkdir -p lib/src
cd lib
printf '[package]\nname = "files"\nversion = "0.1.0"\ntype = "lib"\n' > iron.toml
cat > src/lib.iron <<'IRON'
pub func size_of(path: String) -> Int {
    println("measuring {path}")
    return len(path)
}

pub func twice(n: Int) -> Int {
    return n * 2
}

pub object Closer {
    pub val id: Int
    drop {
        println("closed {self.id}")
    }
}

pub object Plain {
    pub val id: Int
}
IRON
"${IRON}" build > build.log 2>&1 || { cat build.log; fail "library build"; }
STUB=target/files.iron-stub
[ "$(sed -n 2p "${STUB}")" = "-- iron-stub-borrow: 16" ] || { cat "${STUB}"; fail "stub format"; }
above() {   # $1: signature, $2: a line among the hints directly above it
    local n; n="$(grep -nF -- "$1" "${STUB}" | head -1 | cut -d: -f1)"
    [ -n "${n}" ] || { cat "${STUB}"; fail "stub has no \`$1\`"; }
    local k=$((n - 1))
    while [ "${k}" -gt 0 ] && sed -n "${k}p" "${STUB}" | grep -q '^ *//iron:'; do
        [ "$(sed -n "${k}p" "${STUB}" | sed 's/^ *//')" = "$2" ] && return 0
        k=$((k - 1))
    done
    cat "${STUB}"; fail "above \`$1\`: no \`$2\`"
}
above 'pub func size_of(' '//iron:caps io'
above 'pub func twice(' '//iron:caps none'
above 'pub object Closer' '//iron:caps blocks io'
grep -B3 'pub object Plain' "${STUB}" | grep -q 'iron:caps' && { cat "${STUB}"; fail "a type with no blocks states capabilities"; }
cd "${WORK}"
pack() {   # $1: stub file, $2: app file
    {
        printf '%s\n' "-- @file: \"files.iron-stub\" @line: 1 @lines: $(wc -l < "$1" | tr -d ' ')"
        cat "$1"
        printf '%s\n' '-- @file: "app.iron" @line: 1'
        cat "$2"
    } > package.iron
}
cat > use.iron <<'IRON'
//iron:caps none
func measure(n: Int) -> Int {
    return twice(n)
}

//iron:caps none
func probe() -> Int {
    return size_of("x")
}

//iron:caps none
func hold() -> Int {
    val h = Closer(1)
    return h.id
}

func main() {
    println("{measure(1) + probe() + hold()}")
}
IRON
pack lib/target/files.iron-stub use.iron
out="$("${IRONC}" check --packed-source package.iron 2>&1)" && { echo "${out}"; fail "a consumer bound to none calls I/O"; }
grep -q '`probe` may use `io`, which its `//iron:caps none` does not allow: it calls `size_of`' <<< "${out}" \
    || { echo "${out}"; fail "stub function capabilities"; }
grep -q '`hold` may use `io`, which its `//iron:caps none` does not allow: it uses a value of the library type `Closer`' <<< "${out}" \
    || { echo "${out}"; fail "stub block capabilities"; }
grep -q '`measure` may use' <<< "${out}" && { echo "${out}"; fail "a function with no capability is reported"; }
# The stub does not say what a closure or an interface value that comes from
# the library holds: the owner of one can do anything. A function that is
# lent one, or holds a value of an interface of the program, cannot (#1776).
cat > held_use.iron <<'IRON'
interface Own { readonly func id() -> Int }
object Mine impl Own {
    val n: Int
    readonly func id() -> Int { return self.n }
}

var slots: [func() -> Int] = []
var owned: [Own] = []

//iron:caps none
func ends() { slots = [] }

//iron:caps none
func calls(f: func() -> Int) -> Int { return f() }

//iron:caps none
func ends_own() { owned = [] }

func main() {}
IRON
pack lib/target/files.iron-stub held_use.iron
out="$("${IRONC}" check --packed-source package.iron 2>&1)" && { echo "${out}"; fail "closures that may come from a library"; }
grep -q '`ends` may use `io`, `net`, .*a `func` value that may come from the library' <<< "${out}" \
    || { echo "${out}"; fail "closures that may come from a library: no E0384"; }
[ "$(grep -c 'error\[' <<< "${out}")" = 1 ] || { echo "${out}"; fail "closures that may come from a library: other errors"; }
# A stub of an earlier format states none: its functions can do anything.
sed 's/^-- iron-stub-borrow: 16$/-- iron-stub-borrow: 4/' lib/target/files.iron-stub > old.stub
printf '//iron:caps none\nfunc measure(n: Int) -> Int {\n    return twice(n)\n}\n\nfunc main() {\n    println("{measure(1)}")\n}\n' > old_use.iron
pack old.stub old_use.iron
out="$("${IRONC}" check --packed-source package.iron 2>&1)" && { echo "${out}"; fail "format 4 stub taken as stating capabilities"; }
grep -q '`measure` may use `io`, `net`, `spawn`, `time`, `random`, `ffi` and `panic`' <<< "${out}" \
    || { echo "${out}"; fail "format 4 stub: every capability"; }

# ── A long chain of types (#1617) ────────────────────────────────────────
# The blocks of a value are those of every type it holds, however far down:
# the 40th link's `drop` prints, and so does whoever holds the first.
chain() {   # $1: `pub ` or nothing
    printf '%sobject Link40 {\n    %sval id: Int\n    drop {\n        println("x")\n    }\n}\n' "$1" "$1"
    for i in $(seq 39 -1 1); do
        printf '%sobject Link%d {\n    %sval next: Link%d?\n    %sval n: Int\n}\n' "$1" "$i" "$1" "$((i + 1))" "$1"
    done
}
{
    chain ''
    cat <<'IRON'
func make() -> Link1 {
    return Link1(null, 1)
}

//iron:caps none
func far() -> Int {
    val d = make()
    return d.n
}

//iron:caps none
func near() -> Int {
    val d = Link40(1)
    return d.id
}

func main() {
    println("{far() + near()}")
}
IRON
} > chain.iron
out="$("${IRONC}" check chain.iron 2>&1)" && { echo "${out}"; fail "chain: a holder 40 types up is accepted"; }
for f in far near; do
    grep -qF "\`${f}\` may use \`io\`, which its \`//iron:caps none\` does not allow: it uses a value for which the compiler runs \`Link40.drop\`, which calls \`println\`" <<< "${out}" \
        || { echo "${out}"; fail "chain: no E0384 for \`${f}\`"; }
done
[ "$(grep -c 'error\[' <<< "${out}")" = 2 ] || { echo "${out}"; fail "chain: other errors"; }
# The same through a library: the stub states the capability for each
# public holder, and a consumer bound to none is told.
mkdir -p chainlib/src
cd chainlib
printf '[package]\nname = "chain"\nversion = "0.1.0"\ntype = "lib"\n' > iron.toml
{
    chain ''
    printf 'pub object Deep {\n    val next: Link1?\n    pub val n: Int\n}\npub object Shallow {\n    val next: Link36?\n    pub val n: Int\n}\n'
    printf 'pub func deep() -> Deep {\n    return Deep(null, 1)\n}\n'
} > src/lib.iron
"${IRON}" build > build.log 2>&1 || { cat build.log; fail "chain library build"; }
STUB=target/chain.iron-stub
above 'pub object Deep ' '//iron:caps blocks io'
above 'pub object Shallow ' '//iron:caps blocks io'
cd "${WORK}"
printf '//iron:caps none\nfunc hold() -> Int {\n    val d = deep()\n    return d.n\n}\n\nfunc main() {\n    println("{hold()}")\n}\n' > chain_use.iron
pack chainlib/target/chain.iron-stub chain_use.iron
out="$("${IRONC}" check --packed-source package.iron 2>&1)" && { echo "${out}"; fail "chain: a consumer bound to none holds a library value that prints"; }
grep -q '`hold` may use `io`, which its `//iron:caps none` does not allow: it uses a value of the library type `Deep`' <<< "${out}" \
    || { echo "${out}"; fail "chain: stub block capabilities"; }

# A library starts even when the program calls none of its functions
# (#3305). Only the initialization needs io.
printf 'func main() {}\n' > empty.iron
pack lib/target/files.iron-stub empty.iron
expect_ok "${IRONC}" check --packed-source package.iron --caps=none
mkdir -p startup/src
cd startup
printf '[package]\nname = "startup"\nversion = "0.1.0"\ntype = "lib"\n' > iron.toml
cat > src/lib.iron <<'IRON'
func seed() -> Int {
    println("the library started")
    return 1
}
val SEED: Int = seed()
pub func twice(n: Int) -> Int { return n * 2 * SEED }
IRON
expect_ok "${IRON}" build
cd "${WORK}"
STUB=startup/target/startup.iron-stub
printf 'func main() { if twice(2) == 4 { return } }\n' > called.iron
for app in empty called; do
    pack "${STUB}" "${app}.iron"
    expect_fail 'E0384.*initializer.*startup.*`io`' "${IRONC}" check --packed-source package.iron --caps=none
    expect_ok "${IRONC}" check --packed-source package.iron --caps=io
done
above 'func __iron_library_init_startup(' '//iron:caps io'
above 'pub func twice(' '//iron:caps none'
out="$("${IRONC}" check --packed-source package.iron --report-caps=json)" || fail "startup report"
grep -E '"kind": "initializer".*"caps": \["io"\]' <<< "${out}" | grep -q startup ||
    { echo "${out}"; fail "missing startup capability"; }
# A stub without the line gives no guarantee, even in the current format.
grep -vxF '//iron:caps io' "${STUB}" > missing.stub
pack missing.stub empty.iron
expect_fail 'E0384.*initializer.*`net`.*`ffi`' "${IRONC}" check --packed-source package.iron --caps=io
# The upper archive runs the lower one's initialization too.
echo 'pub func four() -> Int { return twice(2) }' > upper.iron
pack "${STUB}" upper.iron
expect_ok "${IRONC}" build --packed-source package.iron --emit-archive --pkg-name upper -o libupper.a
STUB=upper.iron-stub
above 'func __iron_library_init_upper(' '//iron:caps io'

echo "caps_smoke OK"
