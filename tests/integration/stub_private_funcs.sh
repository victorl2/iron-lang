#!/usr/bin/env bash
# Private globals, functions and methods a library stub names (#1614): the stub
# prints the whole source of a public generic function and of the methods
# of a public generic object, since the consumer instantiates them. What
# those bodies call is declared in the stub without `pub`: a private
# function, a private generic function (whole), an `extern func`, a private
# method of an object that is not generic. A consumer cannot name them
# itself (E0320, as between two files of a package). Each program is run
# and compared with the same program built with the library's source in it.
# Usage: stub_private_funcs.sh IRON_BIN
set -uo pipefail
export IRON_BORROW_CACHE_MIN_FUNCS=0
IRON="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
BIN="$(dirname "${IRON}")"
IRONC="${BIN}/ironc"
export PATH="${BIN}:${PATH}"
WORK="$(mktemp -d -t iron-stub-funcs-XXXXXX)"
trap 'rm -rf "${WORK}"' EXIT
fail() { echo "FAIL: $*"; exit 1; }
mkdir -p "${WORK}/lib/src"
cd "${WORK}/lib"

cat > iron.toml <<'TOML'
[package]
name = "gen"
version = "0.1.0"
type = "lib"
TOML

cat > src/lib.iron <<'IRON'
extern func toupper(c: Int32) -> Int32
-- Declared `pub`, named by nothing the stub prints.
pub extern func tolower(c: Int32) -> Int32
-- Named by a generic body and directly by the consumer.
pub extern func isdigit(c: Int32) -> Int32
extern func islower(c: Int32) -> Int32
pub func digit[T](x: T) -> Bool { return isdigit(Int32(49)) != Int32(0) }

func helper(n: Int) -> Int { return n * 2 }
-- Named only by `mid` and `pgen`, whose bodies differ in where they are.
func deep(n: Int) -> Int { return n + 1 }
func mid(n: Int) -> Int { return deep(n) }
-- Named by nothing the stub prints.
func unseen(n: Int) -> Int { return n }
//iron:inline
func tiny(n: Int) -> Int { return n + 1 }
func cb(n: Int) -> Int { return n * 3 }

-- A private type named only by the signature of a private function.
object Leaf { val n: Int }
func leafy(l: Leaf) -> Int { return l.n }

-- A private generic function: the consumer instantiates it too.
func pgen[U](u: U) -> Int { return deep(40) }
-- One that calls a private method.
func via_method[U](var a: Acc, u: U) -> Int { return a.secret(1) }

-- Named like a parameter of `named`: declared, which is harmless.
func count(n: Int) -> Int { return n }

val table: [Int] = [1, 2, 3]
var tally: Int = 7
var bare: Int
val (tag, unused_part) = ("abc", 100)
val stride = 4
val untouched = 17
val shadow = 33
val local_number = 66
val width = 2
pub func use_width[T](shadow: T, xs: [Int; width]) -> String {
    val local_number = xs[0]
    return "untouched {shadow} {local_number}"
}
object Datum { pub val n: Int }
val record = Datum(8)
pub func twice[T](x: T) -> Int { return helper(2) + table[1] }
func advance[U](u: U) -> Int {
    bare = bare + 1
    tally = tally + stride
    return tally + bare
}
pub func next[T](x: T) -> Int { return advance(x) }
pub func current_total() -> Int { return tally }
pub func describe[T](x: T) -> String { return "{tag}" }
pub func viafn[T](x: T) -> Int { return mid(2) + pgen(x) + leafy(Leaf(5)) }
pub func values[T](x: T) -> Int {
    val f = cb
    val g = func(n: Int) -> Int { return tiny(n) }
    return f(2) + g(1)
}
pub func text[T](x: T) -> String { return "{tiny(5)}" }
pub func named[T](count: T) -> Int { return 1 }
pub func upper[T](x: T) -> Int { return Int(toupper(Int32(97))) }

pub object Acc {
    var n: Int
    pub init() { self.n = 1 }
    func secret(k: Int) -> Int { return self.n + k }
    -- Named by nothing the stub prints.
    func hidden() -> Int { return 0 }
    static func make_leaf() -> Leaf { return Leaf(9) }
    -- Named only by the body of a private generic method.
    func last() -> Int { return 6 }
    func pmeth[U](u: U) -> Int { return self.last() }
    pub func open[T](x: T) -> Int { return self.secret(10) + self.pmeth(x) }

    -- The program instantiates the generic body. The archive supplies
    -- the method that takes self by value (#1716).
    pub readonly func read(k: Int) -> Int { return self.n + k }
    pure func twice_n() -> Int { return self.n * 2 }
    pub func via_read[T](x: T) -> Int { return self.read(10) }
    pub func via_pure[T](x: T) -> Int { return self.twice_n() }
}

pub func peek[T](var a: Acc, x: T) -> Int { return a.secret(3) + Acc.make_leaf().n }
pub func chain[T](x: T) -> Int {
    var a = Acc()
    return via_method(a, x)
}

pub object Crate[T] {
    val v: T
    pub init(v: T) { self.v = v }
    func inner() -> Int { return helper(7) }
    pub func get() -> Int { return self.inner() }
    pub func lookup() -> Int { return record.n }
}
IRON
STUB=target/gen.iron-stub

# ── Writing ──────────────────────────────────────────────────────────────
iron build > build.log 2>&1 || { cat build.log; fail "library build"; }
[ -f "${STUB}" ] || fail "no stub written"
once() {
    [ "$(grep -cxF -- "$1" "${STUB}")" = "1" ] || { cat "${STUB}"; fail "stub does not have the line \`$1\` once"; }
}
for decl in 'pub extern func tolower(c: Int32) -> Int32' 'pub extern func isdigit(c: Int32) -> Int32' \
            'func helper(n: Int) -> Int {' 'func deep(n: Int) -> Int {' 'func mid(n: Int) -> Int {' \
            'func tiny(n: Int) -> Int {' 'func cb(n: Int) -> Int {' 'func leafy(l: Leaf) -> Int {' \
            'func pgen[U](u: U) -> Int {' 'func via_method[U](var a: Acc, u: U) -> Int {' \
            'func count(n: Int) -> Int {' 'extern func toupper(c: Int32) -> Int32' 'object Leaf {' \
            '    func secret(k: Int) -> Int {' '    static func make_leaf() -> Leaf {' \
            '    func last() -> Int {' '    func pmeth[U](u: U) -> Int {'; do
    once "${decl}"
done
for line in 'val table: [Int]' 'var tally: Int' 'var bare: Int' 'val stride: Int = 4' \
            'val width: Int = 2' 'val tag: String' 'val record: Datum' 'object Datum {'; do
    once "${line}"
done
syms="$(nm target/libgen.a)"
for name in table tally bare stride tag record width; do
    grep -qE " [BDRSC] _?Iron_g_${name}$" <<< "${syms}" || fail "missing global ${name}"
done
grep -qE ' [A-Z] _?Iron_g_(unused_part|untouched|shadow|local_number)$' <<< "${syms}" && fail "exported an unused private binding"
grep -qE '^(pub )?(val|var) (unused_part|untouched|shadow|local_number):' "${STUB}" && fail "unrelated private global"
grep -qE 'unseen|hidden|islower' "${STUB}" && { cat "${STUB}"; fail "a function nothing names is in the stub"; }
grep -qE '^ *pub (static )?func (helper|deep|mid|tiny|cb|leafy|pgen|via_method|count|secret|make_leaf|last|pmeth|inner)\b' "${STUB}" &&
    { cat "${STUB}"; fail "a private function is declared pub"; }
# A private function carries its stamp as a public one does.
grep -v '^//iron:\(caps\|summary\|changes\) ' "${STUB}" | grep -B1 -xF 'func helper(n: Int) -> Int {' | head -1 |
    grep -qxF '//iron:stamp verified full' || { cat "${STUB}"; fail "no stamp above the private helper"; }
cp "${STUB}" ../first.stub
rm -rf target
iron build > build.log 2>&1 || { cat build.log; fail "second library build"; }
cmp -s "${STUB}" ../first.stub || fail "the stub is not deterministic"
cd "${WORK}"

# ── Reading ──────────────────────────────────────────────────────────────
pack() {   # $1: app file
    {
        printf '%s\n' "-- @file: \"gen.iron-stub\" @line: 1 @lines: $(wc -l < lib/target/gen.iron-stub | tr -d ' ')"
        cat lib/target/gen.iron-stub
        printf '%s\n' '-- @file: "app.iron" @line: 1'
        cat "$1"
    } > package.iron
}
# The library's source as a second file of the program instead of a stub.
vendor() {   # $1: app file
    {
        printf '%s\n' "-- @file: \"lib.iron\" @line: 1 @lines: $(wc -l < lib/src/lib.iron | tr -d ' ')"
        cat lib/src/lib.iron
        printf '%s\n' '-- @file: "app.iron" @line: 1'
        cat "$1"
    } > package.iron
}
check() { "${IRONC}" check --packed-source package.iron "$@" 2>&1; }
# `uniq -c` pads its count differently on macOS: print it one way.
codes() { grep -o '^error\[E[0-9]*\]' | sort | uniq -c | awk '{ printf "%7d %s\n", $1, $2 }'; }

# The issue's consumer, then every other shape.
cat > issue.iron <<'IRON'
func main() {
    println("{twice(3)}")
}
IRON
cat > shapes.iron <<'IRON'
func main() {
    var a = Acc()
    var b = Crate[Int](1)
    println("{viafn(3)} {values(1)} {text(1)} {named(1)} {upper(1)}")
    println("{a.open(1)} {peek(a, 1)} {chain(1)} {b.get()}")
    println("{a.via_read(1)} {a.via_pure(true)}")
}
IRON
cat > foreign.iron <<'IRON'
//iron:noborrow
func main() {
    val lower = tolower(Int32(66))
    val no = isdigit(lower) == Int32(0)
    println("{lower} {no} {digit(0)}")
}
IRON
cat > globals.iron <<'IRON'
func main() {
    var c = Crate[Int](0)
    println(use_width(9, [6, 7]))
    println("{describe(0)} {c.lookup()}")
    println("{next(1)}")
    println("{current_total()}")
    println("{next(true)}")
    println("{current_total()}")
}
IRON
# Calling the declaration directly also keeps the ordinary extern rule.
cat > direct.iron <<'IRON'
func main() { println("{tolower(Int32(66))}") }
IRON
for how in pack vendor; do
    "${how}" direct.iron
    out="$(check --borrow-check=off)" || { echo "${out}"; fail "direct (${how}): rejected"; }
    out="$(check --borrow-check=on)" && fail "direct (${how}): accepted with checking on"
    [ "$(codes <<< "${out}")" = "      1 error[E0374]" ] || { echo "${out}"; fail "direct (${how}): wrong error"; }
done
for app in issue shapes globals foreign; do
    vendor "${app}.iron"
    # The library's source is part of the program here, and one of its
    # functions calls an extern function, which checked code may not.
    "${IRONC}" build --borrow-check=off --packed-source package.iron -o "${app}_src" > build.log 2>&1 ||
        { cat build.log; fail "${app}: building with the library's source"; }
    want="$(./"${app}_src")" || fail "${app}: running with the library's source"
    pack "${app}.iron"
    out="$(check)" || { echo "${out}"; fail "${app}: rejected"; }
    out="$(check --borrow-check=on)" || { echo "${out}"; fail "${app}: rejected under on"; }
    for mode in "" --release; do
        "${IRONC}" build ${mode} --packed-source package.iron -Llib/target -lgen -o "${app}" > build.log 2>&1 ||
            { cat build.log; fail "${app}: linking the consumer to its library ${mode}"; }
        got="$(./"${app}")" || fail "${app}: running ${mode}"
        [ "${got}" = "${want}" ] || fail "${app} ${mode}: expected ${want}, got ${got}"
    done
done
# An optimized library keeps its private functions as well: the archive
# defines every one the stub declares.
(cd lib && rm -rf target && iron build --release > build.log 2>&1) || { cat lib/build.log; fail "release library build"; }
cmp -s lib/target/gen.iron-stub first.stub || fail "the stub of a release build differs"
for app in issue shapes globals foreign; do
    pack "${app}.iron"
    "${IRONC}" build --release --packed-source package.iron -Llib/target -lgen -o "${app}_rel" > build.log 2>&1 ||
        { cat build.log; fail "${app}: linking the consumer to the release library"; }
    [ "$(./"${app}_rel")" = "$(./"${app}_src")" ] || fail "${app}: differs against the release library"
done
vendor issue.iron
[ "$(./issue_src)" = "6" ] || fail "issue: expected 6"
[ "$(./foreign_src)" = "98 true true" ] || fail "foreign: unexpected output $(./foreign_src)"
[ "$(./globals_src)" = "untouched 9 6
abc 8
12
11
17
15" ] || fail "globals: unexpected output $(./globals_src)"
[ "$(./shapes_src)" = "49 8 6 1 65
17 13 2 14
11 2" ] || fail "shapes: unexpected output $(./shapes_src)"

# Strict mode reads the stamps of the private functions: everything `issue`
# reaches is verified. (`shapes` calls an extern function, which strict
# mode reports with the library's source as well.)
pack issue.iron
out="$(check --borrow-check=strict)" || { echo "${out}"; fail "issue: rejected under strict"; }

# The private names stay private to the stub. Each case gives the same
# errors with the library's source vendored as another file.
expect() {   # $1: name, $2: body of main, $3: expected `codes` output
    printf 'func main() {\n%s\n}\n' "$2" > "$1.iron"
    for how in pack vendor; do
        "${how}" "$1.iron"
        out="$(check --borrow-check=off)"
        got="$(codes <<< "${out}")"
        [ "${got}" = "$3" ] || { echo "${out}"; fail "$1 (${how}): want \`$3\`, got \`${got}\`"; }
    done
}
expect global_read '    println("{table[0]}")' "      1 error[E0320]"
expect global_write '    tally = 100' "      1 error[E0320]"
expect func '    println("{helper(1)}")' "      1 error[E0320]"
expect generic '    println("{pgen(1)}")' "      1 error[E0320]"
expect extern '    println("{toupper(Int32(98))}")' "      1 error[E0320]"
expect method '    var a = Acc()
    println("{a.secret(1)}")' "      1 error[E0320]"
expect static '    val n = Acc.make_leaf()' "      1 error[E0320]"
expect of_generic '    var b = Crate[Int](1)
    println("{b.inner()}")' "      1 error[E0320]"

# A function of the consumer named like a private function of the library:
# one name in the program, as for a type (#1430). Before, the consumer's
# function was the one the library's generic body called, or the link
# failed with two definitions of one symbol.
cat > own.iron <<'IRON'
func helper(n: Int) -> Int { return 100 }
func main() {
    println("{twice(3)}")
}
IRON
for how in pack vendor; do
    "${how}" own.iron
    out="$(check)"
    [ "$(codes <<< "${out}")" = "      1 error[E0201]" ] || { echo "${out}"; fail "own (${how}): want one E0201"; }
done

# A consumer must never supply the storage a printed body uses.
cat > shadow.iron <<'IRON'
val table = [9, 9]
func main() { println("{twice(3)}") }
IRON
for how in pack vendor; do
    "${how}" shadow.iron
    out="$(check)"
    grep -q '^error\[E0201\]' <<< "${out}" || { echo "${out}"; fail "shadow (${how}): want E0201"; }
done

echo "stub_private_funcs OK"
