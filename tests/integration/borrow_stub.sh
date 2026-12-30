#!/usr/bin/env bash
# Stamps and summaries in library stubs (#965): a library's build writes
# what the borrow checker found for each public function into its
# `.iron-stub`, and a consumer of the stub checks calls into the library
# with it and reports the functions with the stamps the library gave them.
# Usage: borrow_stub.sh IRON_BIN
set -uo pipefail
# Small programs keep no table by default; these tests are about the table.
export IRON_BORROW_CACHE_MIN_FUNCS=0
IRON="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
BIN="$(dirname "${IRON}")"
IRONC="${BIN}/ironc"
export PATH="${BIN}:${PATH}"
# shellcheck source=tests/support/borrow_mode.sh
. "$(dirname "$0")/../support/borrow_mode.sh"
build_unchecked
WORK="$(mktemp -d -t iron-borrow-stub-XXXXXX)"
trap 'rm -rf "${WORK}"' EXIT
fail() { echo "FAIL: $*"; exit 1; }
mkdir -p "${WORK}/lib/src"
cd "${WORK}/lib"

cat > iron.toml <<'TOML'
[package]
name = "shapes"
version = "0.1.0"
type = "lib"
TOML

lib_source() {   # $1: what `stronger` returns when `a` is not the stronger
cat > src/lib.iron <<IRON
pub object P {
    pub val hp: Int
}

pub object Slot {
    var p: ?*P
    pub init() {
        self.p = null
    }
    -- Keeps the pointer it is given.
    pub func set(x: *P) {
        self.p = x
    }
    pub func hp() -> Int {
        val q = self.p
        if q != null {
            return q.hp
        }
        return 0
    }
}

pub func stronger(a: *P, b: *P) -> *P {
    if a.hp > b.hp {
        return a
    }
    return $1
}

pub func total(a: *P, b: *P) -> Int {
    return a.hp + b.hp
}

pub func grow(var xs: [Int], n: Int) {
    xs.push(n)
}

//iron:noborrow
pub func trusted(n: Int) -> Int {
    return n + 1
}

pub object Buf {
    pub val id: Int
}

-- Reads a value it has freed: the library does not enforce the checker,
-- so it builds, and its stub says so.
pub func broken() -> Int {
    val b = heap Buf(7)
    free b
    return b.id
}

pub func leans() -> Int {
    return broken() + 1
}

var served = 0

-- Counts in a global of the library, which its stub does not declare.
pub func count() -> Int {
    served = served + 1
    return served
}

pub func served_so_far() -> Int {
    return served
}

-- Runs the function it is given, then reads through its pointer.
pub func each(p: *P, f: func() -> Void) -> Int {
    val before = p.hp
    f()
    return before + p.hp
}

-- Hands out a function that is not verified, and calls nothing itself.
func broken_plus(n: Int) -> Int {
    return broken() + n
}

pub func gives() -> func(Int) -> Int {
    return broken_plus
}

-- Runs the function it was made with, which only its maker names.
pub object Job {
    val step: func(Int, Int) -> Int
    pub init(step: func(Int, Int) -> Int) {
        self.step = step
    }
    pub func run() -> Int {
        return self.step(1, 2)
    }
}

-- The blocks the compiler runs for a value of a type: a stub has no
-- bodies, so their stamps stand above the object.
pub object Clean {
    pub val id: Int
    drop {
        println("clean {self.id}")
    }
}

pub object Res {
    pub val id: Int
    drop {
        println("{broken()}")
    }
}
IRON
}
STUB=target/shapes.iron-stub

# ── Writing ──────────────────────────────────────────────────────────────
lib_source b
iron build > build.log 2>&1 || { cat build.log; fail "library build"; }
[ -f "${STUB}" ] || fail "no stub written"
[ "$(sed -n 1p "${STUB}")" = "-- iron-stub: auto-generated from src/lib.iron of shapes v0.1.0. Do not edit." ] \
    || fail "the first line of the stub changed"
[ "$(sed -n 2p "${STUB}")" = "-- iron-stub-borrow: 22" ] || fail "no format version on line 2"
expect_above() {   # $1: signature line, $2...: the lines directly above it, top first
    local sig="$1"; shift
    # The capability lines (caps_smoke.sh) and the lists of changes
    # (stub_changes.sh) are not this test's.
    local view; view="$(grep -v -e '^ *//iron:caps ' -e '^ *//iron:changes ' -e '^ *//iron:clashes ' "${STUB}")"
    local n; n="$(grep -nF -- "${sig}" <<< "${view}" | head -1 | cut -d: -f1)"
    [ -n "${n}" ] || fail "stub has no \`${sig}\`"
    local k=$#
    for want in "$@"; do
        local got; got="$(sed -n "$((n - k))p" <<< "${view}" | sed 's/^ *//')"
        [ "${got}" = "${want}" ] || { cat "${STUB}"; fail "above \`${sig}\`: want \`${want}\`, got \`${got}\`"; }
        k=$((k - 1))
    done
}
expect_above "pub func stronger(" "//iron:stamp verified full" "//iron:summary a>result, b>result"
expect_above "pub func total(" "" "//iron:stamp verified full"
expect_above "pub func grow(" "//iron:stamp verified full" "//iron:summary restructures(xs)"
expect_above "pub func set(" "// Keeps the pointer it is given." "//iron:stamp verified full" "//iron:summary writes(self), x>self, replaces(x>self)"
expect_above "pub func trusted(" "//iron:noborrow" "//iron:stamp vouched full"
# `full` is only for a function that reaches no unverified code.
expect_above "pub func broken(" "//iron:stamp unverified"
expect_above "pub func leans(" "" "//iron:stamp verified"
# The globals a function touches, by name: the consumer cannot see them.
expect_above "pub func count(" "//iron:stamp verified full" "//iron:summary globals(r: served), globals(w: served)"
expect_above "pub func served_so_far(" "//iron:stamp verified full" "//iron:summary globals(r: served)"
# What a rule reads of a function that is given a function.
expect_above "pub func each(" "//iron:stamp verified full" "//iron:summary calls(f: p)"
# A function whose value it takes counts as one it calls (#3355).
expect_above "pub func gives(" "" "//iron:stamp verified"
expect_above "pub func run(" "//iron:stamp verified full" "//iron:summary calls-unfollowed"
# The blocks of a type, with the same ` full` as a function.
expect_above "pub object Clean " "//iron:stamp drop verified full"
expect_above "pub object Res " "//iron:stamp drop verified"
[ "$(grep -c '^//iron:stamp drop' "${STUB}")" = "2" ] || { cat "${STUB}"; fail "a type without blocks states one"; }
cp "${STUB}" ../first.stub
rm -rf target
iron build > build.log 2>&1 || { cat build.log; fail "second library build"; }
cmp -s "${STUB}" ../first.stub || fail "the stub is not deterministic"
cd "${WORK}"

# ── Reading ──────────────────────────────────────────────────────────────
pack() {   # $1: stub file, $2: app file, optional $3: logical stub filename
    {
        printf '%s\n' "-- @file: \"${3:-shapes.iron-stub}\" @line: 1 @lines: $(wc -l < "$1" | tr -d ' ')"
        cat "$1"
        printf '%s\n' '-- @file: "app.iron" @line: 1'
        cat "$2"
    } > package.iron
}
check() { "${IRONC}" check --packed-source package.iron "$@" 2>&1; }
errors() { grep '^error' | sed 's/^\(error\[E[0-9]*\]: [^,]*\).*/\1/'; }

cat > good.iron <<'IRON'
//iron:borrow
func main() {
    val base = P(1)
    val other = P(9)
    val best = stronger(base, other)
    var slot = Slot()
    slot.set(base)
    var xs: [Int] = [1]
    grow(xs, 2)
    println("{best.hp} {slot.hp()} {trusted(total(base, other))} {xs.len()}")
}
IRON
cat > result.iron <<'IRON'
//iron:borrow
func main() {
    val base = P(1)
    var best: *P = base
    {
        val challenger = P(9)
        best = stronger(base, challenger)
    }
    println("{best.hp}")
}
IRON
cat > kept.iron <<'IRON'
//iron:borrow
func main() {
    var slot = Slot()
    {
        val inner = P(8)
        slot.set(inner)
    }
    println("{slot.hp()}")
}
IRON

pack lib/target/shapes.iron-stub good.iron
out="$(check)" || { echo "${out}"; fail "a correct consumer is rejected"; }
grep -q 'E03[78][0-9]' <<< "${out}" && { echo "${out}"; fail "borrow diagnostic in a correct consumer"; }

# Execute the same consumer that was checked against the serialized summary.
# Both arguments live through the last read of the returned pointer.
mkdir -p picklib/src
cat > picklib/iron.toml <<'TOML'
[package]
name = "scores"
version = "0.1.0"
type = "lib"
TOML
cat > picklib/src/lib.iron <<'IRON'
pub object Score { pub val points: Int }
pub func best(a: *Score, b: *Score) -> *Score {
    if a.points > b.points { return a }
    return b
}
IRON
(cd picklib && iron build) || fail "pick: building the library"
grep -qxF '//iron:summary a>result, b>result' picklib/target/scores.iron-stub ||
    fail "pick: missing result origins in the stub"
cat > pick.iron <<'IRON'
func main() {
    val low = Score(2)
    val high = Score(7)
    val left = best(low, high)
    val right = best(high, low)
    println("{left.points} {right.points}")
}
IRON
pack picklib/target/scores.iron-stub pick.iron scores.iron-stub
for pass in cold warm; do
    check --borrow-check=strict --borrow-cache-dir="${WORK}/pick-cache" --report-borrow=json > "pick-${pass}.json" ||
        { cat "pick-${pass}.json"; fail "pick: ${pass} check"; }
    grep -qF '"name": "main", "stamp": "verified"' "pick-${pass}.json" || fail "pick: ${pass} stamp"
done
"${IRONC}" build --borrow-check=strict --packed-source package.iron -Lpicklib/target -lscores -o pick ||
    fail "pick: linking the checked consumer to its library"
out="$(./pick)" || fail "pick: running the checked consumer"
[ "${out}" = "7 7" ] || fail "pick: expected 7 7, got ${out}"

pack lib/target/shapes.iron-stub result.iron
out="$(check)" && { echo "${out}"; fail "a result that outlives its source is accepted"; }
grep -q 'error\[E0376\]: `best` is used after `challenger`' <<< "${out}" || { echo "${out}"; fail "result: no E0376"; }
grep -q '`stronger` returns a value that borrows from `b`, shapes.iron-stub:' <<< "${out}" \
    || { echo "${out}"; fail "result: the library function is not named"; }
stub_result="$(errors <<< "${out}")"

pack lib/target/shapes.iron-stub kept.iron
out="$(check)" && { echo "${out}"; fail "a kept pointer that dangles is accepted"; }
grep -q 'error\[E0376\]: `slot` is used after `inner`' <<< "${out}" || { echo "${out}"; fail "kept: no E0376"; }
grep -q '`Slot.set` keeps `x` in `self`, shapes.iron-stub:' <<< "${out}" \
    || { echo "${out}"; fail "kept: the library method is not named"; }
stub_kept="$(errors <<< "${out}")"

# A task that calls a library function which writes a global of the
# library: the stub names the global. A reader of it is reported too: the
# consumer sees no body of the library, so the global counts as written
# (#1721; `count` writes it here).
cat > racing.iron <<'IRON'
//iron:borrow
func main() {
    val t = spawn("worker") {
        return count()
    }
    println("{await t}")
}
IRON
cat > reading.iron <<'IRON'
//iron:borrow
func main() {
    val t = spawn("worker") {
        return served_so_far()
    }
    println("{await t}")
}
IRON
pack lib/target/shapes.iron-stub racing.iron
out="$(check)" && { echo "${out}"; fail "a task that writes a library global through a call is accepted"; }
grep -qF 'error[E0380]: task `worker` calls `count`, which writes the global `served` without a lock' <<< "${out}" \
    || { echo "${out}"; fail "racing: no E0380 naming the global"; }
pack lib/target/shapes.iron-stub reading.iron
out="$(check)" && { echo "${out}"; fail "a task that reads a library global through a call is accepted"; }
grep -qF 'error[E0380]: task `worker` calls `served_so_far`, which reads the global `served`, which its library may write without a lock' <<< "${out}" \
    || { echo "${out}"; fail "reading: no E0380 naming the global"; }

# A closure the library function runs before it reads its pointer: the stub
# says that it calls it and what it uses afterwards.
cat > closure.iron <<'IRON'
//iron:borrow
func main() {
    val a = Arena(4096)
    val h = heap(in: a) P(3)
    println("{each(h, func() { a.reset() })}")
}
IRON
pack lib/target/shapes.iron-stub closure.iron
out="$(check)" && { echo "${out}"; fail "a closure that resets the arena under a library call is accepted"; }
grep -qF 'error[E0376]: `each` uses `h` after it ran the closure it is given, which resets the arena `a`' <<< "${out}" \
    || { echo "${out}"; fail "closure: no E0376"; }
stub_closure="$(errors <<< "${out}")"

# The same errors as when the library's source is part of the program.
for case in result kept closure; do
    cat lib/src/lib.iron "${case}.iron" > vendored.iron
    out="$("${IRONC}" check vendored.iron 2>&1)" && fail "${case}: accepted with the source vendored"
    want="stub_${case}"
    [ "$(errors <<< "${out}")" = "${!want}" ] \
        || { echo "${out}"; echo "stub: ${!want}"; fail "${case}: stub and source disagree"; }
done

# ── Report ───────────────────────────────────────────────────────────────
pack lib/target/shapes.iron-stub good.iron
json="$(check --report-borrow=json)"
has() { grep -qF -- "$1" <<< "${json}" || { echo "${json}" | grep library; fail "report: no $1"; }; }
has '"group": "library", "file": "shapes.iron-stub"'
has '"name": "stronger", "stamp": "verified", "library": true, "full": true'
has '"name": "trusted", "stamp": "vouched", "library": true, "full": true'
has '"name": "leans", "stamp": "verified", "library": true, "full": false'
has '"name": "broken", "stamp": "unverified", "library": true, "full": false'
has '"name": "Slot.set", "stamp": "verified", "library": true, "full": true, "enforcement": "off", "summary": "writes(self), x>self, replaces(x>self)"'
has '"library": {"verified": 17, "vouched": 1, "unverified": 1, "foreign": 0}'
grep -qF '"group": "package", "file": "app.iron"' <<< "${json}" || fail "report: main is not in the package group"
text="$(check --report-borrow)"
grep -q '^libraries: 17 verified, 1 vouched, 1 unverified, 0 foreign$' <<< "${text}" \
    || { echo "${text}"; fail "report: no library totals"; }

# ── Strict (#966) ────────────────────────────────────────────────────────
# A strict function may call a library function only when the library's own
# build found it fully verified.
cat > strict_ok.iron <<'IRON'
func main() {
    val base = P(1)
    val other = P(9)
    println("{stronger(base, other).hp} {trusted(total(base, other))}")
}
IRON
cat > strict_unverified.iron <<'IRON'
func main() {
    println("{broken()}")
}
IRON
cat > strict_reaches.iron <<'IRON'
func main() {
    println("{leans()}")
}
IRON
cat > strict_vouched.iron <<'IRON'
//iron:noborrow
func main() {
    println("{broken()} {leans()}")
}
IRON
pack lib/target/shapes.iron-stub strict_ok.iron
out="$(check --borrow-check=strict)" || { echo "${out}"; fail "strict: a call to a fully verified library function is rejected"; }
grep -q 'E0381' <<< "${out}" && { echo "${out}"; fail "strict: E0381 on a fully verified library function"; }
json="$(check --borrow-check=strict --report-borrow=json)"
grep '"name": "main"' <<< "${json}" | grep '"fully_verified": true' > /dev/null \
    || { echo "${json}" | grep main; fail "strict: main is not fully verified"; }

pack lib/target/shapes.iron-stub strict_unverified.iron
out="$(check --borrow-check=strict)" && { echo "${out}"; fail "strict: a call to an unverified library function is accepted"; }
[ "$(grep -c '^error\[E0381\]' <<< "${out}")" = "1" ] || { echo "${out}"; fail "strict unverified: not exactly one E0381"; }
grep -q 'error\[E0381\]: `broken` is not verified' <<< "${out}" || { echo "${out}"; fail "strict unverified: wrong message"; }
out="$(check --borrow-check=on)" || { echo "${out}"; fail "on: a call to an unverified library function is rejected"; }
json="$(check --report-borrow=json)"
grep '"name": "main"' <<< "${json}" | grep '"fully_verified": false' > /dev/null \
    || { echo "${json}" | grep main; fail "main is fully verified though it calls an unverified library function"; }

pack lib/target/shapes.iron-stub strict_reaches.iron
out="$(check --borrow-check=strict)" && { echo "${out}"; fail "strict: a call to a library function that is not full is accepted"; }
[ "$(grep -c '^error\[E0381\]' <<< "${out}")" = "1" ] || { echo "${out}"; fail "strict reaches: not exactly one E0381"; }
grep -q 'error\[E0381\]: `leans` is a library function that can reach code that is not verified' <<< "${out}" \
    || { echo "${out}"; fail "strict reaches: wrong message"; }

pack lib/target/shapes.iron-stub strict_vouched.iron
out="$(check --borrow-check=strict)" || { echo "${out}"; fail "strict: a vouched caller is rejected"; }

# A library runs what it is given (#3355). `Job.run` calls the function the
# job was made with, and says only that it calls one it cannot name.
cat > dep.iron <<'IRON'
pub func stale(a: Int, b: Int) -> Int {
    val p = heap P(a)
    free p
    return p.hp + b
}
IRON
cat > given.iron <<'IRON'
func make() -> Job { return Job(stale) }
func use(var j: Job) -> Int { return j.run() }
func call(f: func(Int) -> Int) -> Int { return f(1) }
func sum(f: func() -> Int) -> Int { return f() }
func main() {
    var j = make()
    println("{use(j)}")
}
IRON
{
    printf '%s\n' "-- @file: \"shapes.iron-stub\" @line: 1 @lines: $(wc -l < lib/target/shapes.iron-stub | tr -d ' ')"
    cat lib/target/shapes.iron-stub
    printf '%s\n' "-- @file: \"dep/dep.iron\" @line: 1 @lines: $(wc -l < dep.iron | tr -d ' ')"
    cat dep.iron
    printf '%s\n' '-- @file: "app.iron" @line: 1'
    cat given.iron
} > package.iron
out="$(check --borrow-check=strict --borrow-check-path=dep/=off)" \
    && { echo "${out}"; fail "strict: a library is given a function that is not verified"; }
[ "$(grep -c '^error\[E0381\]' <<< "${out}")" = "2" ] || { echo "${out}"; fail "given: not two E0381"; }
grep -qF 'error[E0381]: `Job.init` may call `stale`, which is given to it here and is not verified' <<< "${out}" \
    || { echo "${out}"; fail "given: the call that gives it"; }
grep -qF 'error[E0381]: the function given to `Job.run` here may be `stale`, which is not verified' <<< "${out}" \
    || { echo "${out}"; fail "given: the call that runs it"; }
json="$(check --borrow-check=on --borrow-check-path=dep/=off --report-borrow=json)" || fail "given: rejected under on"
full() { grep '"group": "package"' <<< "${json}" | grep "\"name\": \"$1\"" | grep "\"fully_verified\": $2" > /dev/null \
    || { grep '"group": "package"' <<< "${json}"; fail "given: $1 fully verified is not $2"; }; }
full make false
full use false
full main false
# A function the library hands out may be one of its own that is not verified.
full call false
full sum true

# The `drop` block of a library type runs in the consumer's function with
# no call written: its stamp is in the stub, above the object.
cat > strict_drop_ok.iron <<'IRON'
func main() {
    val c = Clean(1)
    println("{c.id}")
}
IRON
cat > strict_drop_reaches.iron <<'IRON'
func main() {
    val r = Res(1)
    println("{r.id}")
}
IRON
pack lib/target/shapes.iron-stub strict_drop_ok.iron
out="$(check --borrow-check=strict)" || { echo "${out}"; fail "strict: a library type with a fully verified drop is rejected"; }
json="$(check --borrow-check=strict --report-borrow=json)"
grep '"name": "main"' <<< "${json}" | grep '"fully_verified": true' > /dev/null \
    || { echo "${json}" | grep main; fail "strict drop: main is not fully verified"; }
pack lib/target/shapes.iron-stub strict_drop_reaches.iron
out="$(check --borrow-check=strict)" && { echo "${out}"; fail "strict: a library type whose drop reaches unverified code is accepted"; }
[ "$(grep -c '^error\[E0381\]' <<< "${out}")" = "1" ] || { echo "${out}"; fail "strict drop: not exactly one E0381"; }
grep -qF 'error[E0381]: the compiler runs `Res.drop` of a library type for a value used here, and it can reach code that is not verified' <<< "${out}" \
    || { echo "${out}"; fail "strict drop: wrong message"; }
out="$(check --borrow-check=on)" || { echo "${out}"; fail "on: a library type whose drop reaches unverified code is rejected"; }
json="$(check --report-borrow=json)"
grep '"name": "main"' <<< "${json}" | grep '"fully_verified": false' > /dev/null \
    || { echo "${json}" | grep main; fail "main is fully verified though it drops a value whose block is not"; }

# A stub of format 1 has stamps but says nothing of the blocks of its
# types: they are not taken as verified.
sed -E -e 's/^-- iron-stub-borrow: 22$/-- iron-stub-borrow: 1/' -e '/^\/\/iron:stamp (drop|copy|hash|equals) /d' \
    lib/target/shapes.iron-stub > older.stub
pack older.stub strict_drop_ok.iron
out="$(check --borrow-check=strict)" && { echo "${out}"; fail "format 1: a library type is taken as verified"; }
grep -qF 'error[E0381]: a value used here holds the library type `Clean`, whose stub does not say whether its `drop`, `copy`, `hash` and `equals` are verified' <<< "${out}" \
    || { echo "${out}"; fail "format 1: wrong message"; }
out="$(check --borrow-check=on)" || { echo "${out}"; fail "format 1: rejected under on"; }
pack older.stub result.iron
out="$(check)" && { echo "${out}"; fail "format 1: its summaries are not used"; }
grep -q 'error\[E0376\]' <<< "${out}" || { echo "${out}"; fail "format 1: no E0376"; }

# ── A stub without the hints ─────────────────────────────────────────────
grep -v -e '^ *//iron:stamp' -e '^ *//iron:summary' -e '^ *//iron:caps' -e '^-- iron-stub-borrow' \
    lib/target/shapes.iron-stub > bare.stub
# Nothing is claimed about such a library, so strict has nothing to report.
pack bare.stub strict_unverified.iron
out="$(check --borrow-check=strict)" || { echo "${out}"; fail "strict: rejected against a stub with no hints"; }
for case in good result kept; do
    pack bare.stub "${case}.iron"
    out="$(check)" || { echo "${out}"; fail "${case}: rejected against a stub with no hints"; }
    grep -q 'E03[78][0-9]' <<< "${out}" && { echo "${out}"; fail "${case}: borrow diagnostic with no hints"; }
done
json="$(check --report-borrow=json)"
has '"name": "stronger", "stamp": "foreign", "enforcement": "off", "summary": "none"'
has '"library": {"verified": 0, "vouched": 0, "unverified": 0, "foreign": 19}'
# Nor about the blocks of its types.
pack bare.stub strict_drop_reaches.iron
out="$(check --borrow-check=strict)" || { echo "${out}"; fail "strict: a type of a stub with no hints is rejected"; }

# ── A stub of format 2 ───────────────────────────────────────────────────
# It lacks only the items format 3 added to a summary: its stamps, its
# summaries and the blocks of its types are read as before.
sed 's/^-- iron-stub-borrow: 22$/-- iron-stub-borrow: 2/' lib/target/shapes.iron-stub > format2.stub
grep -q '^-- iron-stub-borrow: 2$' format2.stub || fail "format 2: the version line was not rewritten"
pack format2.stub result.iron
out="$(check)" && { echo "${out}"; fail "format 2: its summaries are not used"; }
grep -q 'error\[E0376\]' <<< "${out}" || { echo "${out}"; fail "format 2: no E0376"; }
grep -q 'W0617' <<< "${out}" && { echo "${out}"; fail "format 2: warned about"; }
pack format2.stub strict_drop_ok.iron
out="$(check --borrow-check=strict)" || { echo "${out}"; fail "format 2: the blocks of its types are not read"; }

# ── A stub of a newer format ─────────────────────────────────────────────
sed 's/^-- iron-stub-borrow: 22$/-- iron-stub-borrow: 23/' lib/target/shapes.iron-stub > newer.stub
pack newer.stub result.iron
out="$(check)" || { echo "${out}"; fail "newer format: rejected"; }
[ "$(grep -c 'warning\[W0617\]: `shapes.iron-stub` states borrow format 23' <<< "${out}")" = "1" ] \
    || { echo "${out}"; fail "newer format: not exactly one warning"; }
grep -q 'E03[78][0-9]' <<< "${out}" && { echo "${out}"; fail "newer format: its hints were used"; }
json="$(check --report-borrow=json)"
has '"library": {"verified": 0, "vouched": 0, "unverified": 0, "foreign": 19}'
pack newer.stub strict_drop_reaches.iron
out="$(check --borrow-check=strict)" || { echo "${out}"; fail "newer format: the blocks of its types were used"; }

# ── The cache follows the stub ───────────────────────────────────────────
CACHE="${WORK}/cache"
pack lib/target/shapes.iron-stub result.iron
cold="$(check --borrow-cache-dir="${CACHE}")"
warm="$(check --borrow-cache-dir="${CACHE}")"
[ "${cold}" = "${warm}" ] || fail "cache: cold and warm differ"
grep -q 'E0376' <<< "${warm}" || fail "cache: the error is not replayed"
# The library changes what `stronger` returns: its summary in the stub
# changes, and the consumer's stored result must not be used.
( cd lib && lib_source a && iron build > build.log 2>&1 ) || { cat lib/build.log; fail "library rebuild"; }
grep -qx '//iron:summary a>result' lib/target/shapes.iron-stub || { cat lib/target/shapes.iron-stub; fail "the stub did not follow the library"; }
pack lib/target/shapes.iron-stub result.iron
fresh="$(check --no-borrow-cache)" || { echo "${fresh}"; fail "the consumer is still rejected after the library changed"; }
cached="$(check --borrow-cache-dir="${CACHE}")" || { echo "${cached}"; fail "cache: a stale result was replayed"; }
[ "${fresh}" = "${cached}" ] || fail "cache: differs from an uncached run after the library changed"

# ── A handle a library keeps in a global ─────────────────────────────────
# The rule that follows a `shared` object one local alone holds reads from the
# stub whether an `init` puts a second handle somewhere. A global the
# library reaches through a guard (a `Mutex`, an atomic) is stated as
# `globals(guarded)`. A library build does not prepend the standard
# library (src/cli/build.c, `emit_archive`), so a library cannot hold a
# `Mutex` itself yet: the stub of one that keeps the handle in a plain
# global is rewritten to the item a guarded one would state.
mkdir -p "${WORK}/keeper/src"
cd "${WORK}/keeper"
cat > iron.toml <<'TOML'
[package]
name = "keeper"
version = "0.1.0"
type = "lib"
TOML
cat > src/lib.iron <<'IRON'
pub object Q {
    pub var hp: Int
    pub init(hp: Int) {
        self.hp = hp
    }
}

pub object Wrap {
    pub var inner: Q
    pub init(inner: Q) {
        self.inner = inner
    }
}

var registry: [shared Wrap] = []

-- Keeps a second handle to what it is built from.
pub object Leaky {
    pub var r: shared Wrap
    pub init(r: shared Wrap) {
        self.r = r
        registry.push(r)
    }
}

pub object Sole {
    pub var r: shared Wrap
    pub init(r: shared Wrap) {
        self.r = r
    }
}

pub func kept() -> Int {
    return registry.len()
}
IRON
iron build > build.log 2>&1 || { cat build.log; fail "keeper library build"; }
KEEPER=target/keeper.iron-stub
STATED='//iron:summary hands-part(r>self.r), restructures-shared(shared Wrap), globals(r: registry), globals(w: registry)'
grep -qxF "    ${STATED}" "${KEEPER}" || { cat "${KEEPER}"; fail "keeper: the stub does not state what \`Leaky.init\` keeps"; }
cd "${WORK}"
keeper_app() {   # $1: the type that holds the handle
cat > keeper_app.iron <<IRON
object Holder {
    val p: *Q
}

//iron:borrow
func main() {
    var h = $1(shared Wrap(Q(3)))
    val v = Holder(h.r.inner)
    h.r = shared Wrap(Q(9))
    println("{v.p.hp} {kept()}")
}
IRON
}
released='error[E0376]: `v` is used after the `shared` object it points into was released: `h.r` held the only handle to it'
# No second handle: the object is gone when the field is assigned.
keeper_app Sole
pack keeper/target/keeper.iron-stub keeper_app.iron
out="$(check)" && { echo "${out}"; fail "keeper: a sole handle from a library type is not followed"; }
grep -qF "${released}" <<< "${out}" || { echo "${out}"; fail "keeper: no E0376 for a sole handle"; }
# The stub says the `init` writes a global: another handle may exist.
keeper_app Leaky
pack keeper/target/keeper.iron-stub keeper_app.iron
out="$(check)" || { echo "${out}"; fail "keeper: an object a library global may hold is reported"; }
# The same, kept behind a guard.
sed "s|${STATED}|//iron:summary restructures-shared(shared Wrap), globals(guarded)|" keeper/target/keeper.iron-stub > guarded.stub
grep -q 'globals(guarded)' guarded.stub || fail "keeper: the stub was not rewritten"
pack guarded.stub keeper_app.iron
out="$(check)" || { echo "${out}"; fail "keeper: \`globals(guarded)\` in a stub is not read"; }
grep -q 'W0617\|E0382' <<< "${out}" && { echo "${out}"; fail "keeper: \`globals(guarded)\` is not accepted in a stub"; }
# The item is what is read: without it the same program is reported.
grep -vxF "    ${STATED}" keeper/target/keeper.iron-stub > silent.stub
pack silent.stub keeper_app.iron
out="$(check)" && { echo "${out}"; fail "keeper: accepted with nothing stated about the global"; }
grep -qF "${released}" <<< "${out}" || { echo "${out}"; fail "keeper: no E0376 with nothing stated"; }

# ── A pointer to a type whose blocks are not verified (#1445) ─────────────
# A value that holds a pointer does not run the blocks of what it points
# to: neither the library's stamps and capabilities nor a strict consumer
# count them. Reading the pointee's value out, or owning one, still does.
mkdir -p "${WORK}/links/src"
cd "${WORK}/links"
printf '[package]\nname = "links"\nversion = "0.1.0"\ntype = "lib"\n' > iron.toml
cat > src/lib.iron <<'IRON'
pub object Buf {
    pub val id: Int
}
pub func broken() -> Int {
    val b = heap Buf(7)
    free b
    return b.id
}
pub object Loud {
    pub val n: Int
    drop {
        println("{broken()}")
    }
}
pub object Echo {
    pub val n: Int
    copy {
        println("{broken()}")
    }
}
pub object Link {
    val to: ?*Loud
    val from: ?*Echo
    pub init() {
        self.to = null
        self.from = null
    }
}
pub object Owner {
    val loud: Loud
    pub init() {
        self.loud = Loud(1)
    }
}
IRON
iron build > build.log 2>&1 || { cat build.log; fail "links library build"; }
STUB=target/links.iron-stub
above() {   # the hint lines directly above the line that holds $1
    awk -v sig="$1" '{ if (index($0, sig)) { printf "%s", held; exit }
                       if ($0 ~ /^ *\/\/iron:/) held = held $0 "\n"; else held = "" }' "${STUB}"
}
[ -z "$(above 'pub object Link ')" ] || { above 'pub object Link '; fail "links: a pointer field gives its holder block stamps or capabilities"; }
grep -q '//iron:caps blocks io' <<< "$(above 'pub object Owner ')" || fail "links: a field held by value gives its holder no block capability"
link_init="$(sed -n '/^pub object Link /,/^}/p' "${STUB}")"
grep -qF '//iron:stamp verified full' <<< "${link_init}" || { echo "${link_init}"; fail "links: \`Link.init\` is not fully verified"; }
grep -qF '//iron:caps none' <<< "${link_init}" || { echo "${link_init}"; fail "links: \`Link.init\` has a capability"; }
cd "${WORK}"
cat > link_app.iron <<'IRON'
//iron:caps none
func made() -> Int {
    val x = Link()
    return 1
}
func peek(e: ?*Echo) -> Int {
    if e != null {
        val same = e
        return same.n
    }
    return 0
}
func main() {
    val x = Link()
    println("live {made()} {peek(null)}")
}
IRON
for format in 2 3 5 6 7; do
    sed "s/^-- iron-stub-borrow: 22\$/-- iron-stub-borrow: ${format}/" links/target/links.iron-stub > links.stub
    # Before format 6 a stub states no capabilities: the bound is left out.
    grep -v '^//iron:caps none$' link_app.iron > link_unbound.iron
    pack links.stub link_unbound.iron links.iron-stub
    out="$(check --borrow-check=strict)" || { echo "${out}"; fail "links, format ${format}: a holder of a null pointer is rejected"; }
    grep -q 'E0381' <<< "${out}" && { echo "${out}"; fail "links, format ${format}: E0381 for a pointer"; }
done
pack links/target/links.iron-stub link_app.iron links.iron-stub
out="$(check --borrow-check=strict)" || { echo "${out}"; fail "links: a function bound to no capability that holds a pointer is rejected"; }
json="$(check --borrow-check=strict --report-borrow=json)"
for name in main made peek; do
    grep "\"name\": \"${name}\"" <<< "${json}" | grep '"fully_verified": true' > /dev/null \
        || { grep "\"name\": \"${name}\"" <<< "${json}"; fail "links: ${name} is not fully verified"; }
done
"${IRONC}" build --borrow-check=strict --packed-source package.iron -Llinks/target -llinks -o link_app > link_app.log 2>&1 \
    || { cat link_app.log; fail "links: linking the checked consumer to its library"; }
[ "$(./link_app)" = "live 1 0" ] || { ./link_app; fail "links: the consumer ran a block of the pointee"; }
# A value of the pointee's type runs its block, and a holder by value too.
link_reject() {   # $1: body of main, $2: the block reported
    printf 'func main() {\n%s\n    println("live")\n}\n' "$1" > link_bad.iron
    pack links/target/links.iron-stub link_bad.iron links.iron-stub
    out="$(check --borrow-check=strict)" && { echo "${out}"; fail "links: accepted under strict: $1"; }
    grep -qF "error[E0381]: the compiler runs \`$2\` of a library type for a value used here, and it can reach code that is not verified" <<< "${out}" \
        || { echo "${out}"; fail "links: wrong message for: $1"; }
}
link_reject '    val l = Loud(1)' 'Loud.drop'
link_reject '    val o = Owner()' 'Loud.drop'
link_reject '    val e = Echo(1)
    val p: *Echo = e
    val c = p.copy()' 'Echo.copy'
# A capability of the block is not one of a function that holds a pointer.
printf '//iron:caps none\nfunc held() -> Int {\n    val o = Owner()\n    return 1\n}\nfunc main() {\n    println("{held()}")\n}\n' > link_caps.iron
pack links/target/links.iron-stub link_caps.iron links.iron-stub
out="$(check)" && { echo "${out}"; fail "links: a holder by value has no capability of its block"; }
grep -q 'error\[E0384\]: `held` may use `io`' <<< "${out}" || { echo "${out}"; fail "links: no E0384 for a holder by value"; }

# ── A type with many fields, and a long chain of them ────────────────────
# The stamp of a public type's `drop` covers the blocks of every private
# type its fields reach: the 70th field's, and the 20th link's.
mkdir -p "${WORK}/wide/src"
cd "${WORK}/wide"
printf '[package]\nname = "wide"\nversion = "0.1.0"\ntype = "lib"\n' > iron.toml
{
    bad() {
        printf 'object %s {\n    val id: Int\n    drop {\n        val b = heap Buf(1)\n        free b\n        println("{b.id}")\n    }\n}\n' "$1"
    }
    printf 'pub object Buf {\n    pub val id: Int\n}\n'
    for i in $(seq 0 68); do printf 'object Part%d {\n    val id: Int\n}\n' "$i"; done
    bad Part69
    printf 'pub object Wide {\n'
    for i in $(seq 0 69); do printf '    val f%d: Part%d\n' "$i" "$i"; done
    printf '    drop {\n        println("wide")\n    }\n}\n'
    bad Link20
    for i in $(seq 19 -1 1); do printf 'object Link%d {\n    val next: Link%d\n}\n' "$i" "$((i + 1))"; done
    printf 'pub object Deep {\n    val next: Link1\n    drop {\n        println("deep")\n    }\n}\n'
    printf 'pub object Plain {\n    val id: Int\n    drop {\n        println("plain")\n    }\n}\n'
    printf 'pub object Far {\n    val next: ?*Link20\n    val part: ?*Part69\n    val n: Int\n}\n'
} > src/lib.iron
iron build > build.log 2>&1 || { cat build.log; fail "wide library build"; }
STUB=target/wide.iron-stub
expect_above "pub object Wide " "//iron:stamp drop unverified"
expect_above "pub object Deep " "//iron:stamp drop unverified"
expect_above "pub object Plain " "//iron:stamp drop verified full"
# A pointer to a private type is not a holder of it (#1445).
[ -z "$(above 'pub object Far ')" ] || { above 'pub object Far '; fail "wide: a pointer to a private type gives its holder block stamps or capabilities"; }

# Both declared promises and inferred task facts survive a library boundary.
cd "${WORK}"
mkdir -p tasks/src
cd tasks
printf '[package]\nname = "tasks"\nversion = "0.1.0"\ntype = "lib"\n' > iron.toml
cat > src/lib.iron <<'IRON'
pub threadsafe interface Job { readonly func run() -> Int }
pub threadsafe object Count impl Job {
    pub val n: Int
    pub readonly func run() -> Int { return self.n }
}
pub object Queue { val cb: func() -> Int }
pub func run_field(q: Queue) -> Int {
    val t = spawn("field") { return q.cb() }
    return await t
}
pub func run_job(j: Job) -> Int {
    val t = spawn("interface") { return j.run() }
    return await t
}
pub threadsafe object Holder[T: ThreadSafe] {
    pub val item: T
    pub readonly func get() -> T { return self.item }
}
pub func pinned(cb: threadsafe func() -> Int) -> Int { return cb() }
pub func start(cb: func() -> Int) -> Int {
    val t = spawn("work") { return cb() }
    return await t
}
pub func use_type[T](make: func() -> T) -> Int {
    val value: T = make()
    val t = spawn("work") {
        val item = value
        return 0
    }
    return await t
}
IRON
iron build > build.log 2>&1 || { cat build.log; fail "task library build"; }
STUB=target/tasks.iron-stub
for text in 'task-field(Queue.cb)' 'task-interface(Job)' 'pub threadsafe object Holder[T: ThreadSafe]' 'task(cb)' 'task(T)' 'pub threadsafe interface Job' 'pub threadsafe object Count impl Job' \
            'pub func pinned(cb: threadsafe func() -> Int)'; do
    grep -qF "${text}" "${STUB}" || fail "task stub missing ${text}"
done
cat > app.iron <<'IRON'
object Data { val n: Int }
//iron:borrow
func main() {
    var n = 1
    val holder = Holder(1)
    val item = holder.get()
    val r = start(func() -> Int { return n })
    val data = Data(1)
    val p: *Data = data
    val s = use_type[*Data](func() -> *Data { return p })
    println("{r} {s}")
}
IRON
pack "${STUB}" app.iron
out="$(check)" && fail "consumer accepted a mutable capture and pointer type argument"
if grep '^error' <<< "${out}" | grep -vF 'error[E0379]' >unexpected.log; then
    cat unexpected.log
    fail "unrelated error reading a task summary"
fi
for text in 'error[E0379]: `cb` is given to a task by `start`' \
            'error[E0379]: `T` is given to a task by `use_type`'; do
    grep -qF "${text}" <<< "${out}" || { echo "${out}"; fail "missing task diagnostic"; }
done

echo "borrow_stub OK"
