#!/usr/bin/env bash
# `[vendor.NAME] caps = "..."` in a program's iron.toml (#3275): a limit on
# what the library in vendor/NAME may use, which nothing in the library
# lifts. What the program itself gives the library counts for the program.
# Usage: vendor_caps.sh IRON_BIN
set -uo pipefail
IRON="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
BIN="$(dirname "${IRON}")"
export PATH="${BIN}:${PATH}"
WORK="$(mktemp -d -t iron-vendor-caps-XXXXXX)"
trap 'rm -rf "${WORK}"' EXIT
fail() { echo "FAIL: $*"; exit 1; }
cd "${WORK}"
mkdir -p app/src app/vendor/csv/src app/vendor/plain
cd app

program() { printf '[package]\nname = "bot"\nversion = "0.1.0"\n%s\n' "$1" > iron.toml; }
library() { printf '[package]\nname = "csv"\nversion = "0.1.0"\ntype = "lib"\n%s\n' "$1" > vendor/csv/iron.toml; }
source_of() { cat > vendor/csv/src/lib.iron; }
accepted() {   # $1: what
    out="$("${IRON}" check 2>&1)" || { echo "${out}"; fail "$1: refused"; }
}
refused() {   # $1: what, then the texts the output must have
    local what=$1 text; shift
    out="$("${IRON}" check 2>&1)" && { echo "${out}"; fail "${what}: accepted"; }
    for text in "$@"; do
        grep -qF -- "${text}" <<< "${out}" || { echo "${out}"; fail "${what}: no '${text}'"; }
    done
}
printf 'pub func plain_one() -> Int {\n    return 1\n}\n' > vendor/plain/plain.iron
printf 'func main() {\n    println("{parse("a,b")}")\n}\n' > src/main.iron
library ''

READS='import io

func load(path: String) -> String {
    return IO.read_file(path).value_or("")
}

pub func parse(path: String) -> Int {
    return load(path).len()
}'
LIMIT=$'[vendor.csv]\ncaps = "none"'

# ── Within the limit ─────────────────────────────────────────────────────
printf 'pub func parse(s: String) -> Int {\n    return s.split(",").len()\n}\n' | source_of
program "${LIMIT}"
accepted "a library within its limit"
[ "$("${IRON}" run 2>/dev/null | tail -1)" = 2 ] || fail "run: a library within its limit"
"${IRON}" test > test.log 2>&1 || { cat test.log; fail "test: a library within its limit"; }

# ── Past it: the library, the capability, the way there ──────────────────
source_of <<< "${READS}"
refused "a library that reads a file" 'error[E0384]' '--> vendor/csv/src/lib.iron:4:' \
    '`load` of the vendored library `csv` may use `io`, which the program'"'"'s `[vendor.csv] caps = "none"` does not allow: it calls `IO.read_file`' \
    'the program allows it with `caps = "io"` under `[vendor.csv]`'
[ "$(grep -c 'error\[' <<< "${out}")" = 1 ] || { echo "${out}"; fail "one error for one call"; }
for c in build run test; do
    out="$("${IRON}" "${c}" 2>&1)" && { echo "${out}"; fail "${c}: accepted"; }
    grep -qF '`[vendor.csv] caps = "none"`' <<< "${out}" || { echo "${out}"; fail "${c}: no E0384"; }
done
# The way through code that is not limited.
printf 'import io\n\npub func helper(path: String) -> String {\n    return IO.read_file(path).value_or("")\n}\n' > vendor/plain/plain.iron
printf 'pub func parse(path: String) -> Int {\n    return helper(path).len()\n}\n' | source_of
refused "through another library" \
    '`parse` of the vendored library `csv` may use `io`' 'it calls `helper`, which calls `IO.read_file`'
[ "$(grep -c 'error\[' <<< "${out}")" = 1 ] || { echo "${out}"; fail "the other library has no limit"; }
printf 'pub func plain_one() -> Int {\n    return 1\n}\n' > vendor/plain/plain.iron
source_of <<< "${READS}"
program $'[vendor.csv]\ncaps = "net time"'
refused "other capabilities than the one it uses" 'caps = "net time"' 'with `caps = "io net time"`'
program $'[vendor.csv]\ncaps = "io"'
accepted "the capability it uses"
program $'[vendor.csv]\ncaps = "all"'
accepted "all"
program ''
accepted "no table"
program $'[vendor.plain]\ncaps = "none"'
accepted "a table for another library"

# ── The library cannot lift it ───────────────────────────────────────────
program "${LIMIT}"
library 'caps = "all"'
refused "its own caps = all" '`[vendor.csv] caps = "none"`'
library 'caps = "io"'
refused "its own caps = io" '`[vendor.csv] caps = "none"`'
library $'[vendor.csv]\ncaps = "all"'
refused "a [vendor] table of its own" '`[vendor.csv] caps = "none"`'
library ''
source_of <<'IRON'
import io

//iron:caps all
pub func parse(path: String) -> Int {
    return IO.read_file(path).value_or("").len()
}
IRON
refused "a hint on the function" '`parse` of the vendored library `csv` may use `io`'
source_of <<'IRON'
//iron:caps io
pub object Reader {
    pub val n: Int
    pub func show() {
        println("{self.n}")
    }
}

pub func parse(path: String) -> Int {
    return 1
}
IRON
refused "a hint on the object" '`Reader.show` of the vendored library `csv` may use `io`'
# A comment that looks like the marker between two files is a comment.
{ printf 'pub func parse(path: String) -> Int {\n    return 1\n}\n-- @file: "src/main.iron" @line: 1\n'
  printf 'func hidden() {\n    println("x")\n}\n'; } | source_of
refused "a file marker in the source" '`hidden` of the vendored library `csv` may use `io`'
# The initializer of a global, a foreign function, a block, a test.
printf 'import io\n\nval HOST: String = IO.read_file("/etc/hostname").value_or("")\n\npub func parse(s: String) -> Int {\n    return HOST.len()\n}\n' | source_of
refused "the initializer of a global" 'the initializer of `HOST` of the vendored library `csv` may use `io`'
printf 'extern func getpid() -> Int32\n\npub func parse(s: String) -> Int {\n    return Int(getpid())\n}\n' | source_of
refused "a foreign function" '`ffi`' 'it calls `getpid`, an `extern func`'
printf 'object Noisy {\n    val n: Int\n    drop {\n        println("x")\n    }\n}\n\npub func parse(s: String) -> Int {\n    val x = Noisy(1)\n    return x.n\n}\n' | source_of
refused "a drop block" '`Noisy.drop` of the vendored library `csv` may use `io`'
printf 'pub func parse(s: String) -> Int {\n    return 1\n}\n\ntest "prints" {\n    println("x")\n}\n' | source_of
out="$("${IRON}" test 2>&1)" && { echo "${out}"; fail "a test that prints"; }
grep -qF 'of the vendored library `csv` may use `io`' <<< "${out}" || { echo "${out}"; fail "a test that prints: no E0384"; }
printf 'pub func parse(s: String) -> Int {\n    return 1\n}\n\ntest "asserts" {\n    assert_eq(parse(""), 1)\n    assert(true)\n}\n' | source_of
out="$("${IRON}" test 2>&1)" || { echo "${out}"; fail "a test that asserts"; }
# Its own bound can be lower than the program's limit, and stays one.
source_of <<< "${READS}"
program $'[vendor.csv]\ncaps = "io"'
library 'caps = "none"'
refused "the library's own lower bound" "the package's \`caps = \"none\"\`"
library ''

# ── A file read while the program is built ───────────────────────────────
program "${LIMIT}"
echo secret > vendor/csv/src/data.txt
printf 'pub func parse(s: String) -> Int {\n    val t = comptime read_file("data.txt")\n    return t.len()\n}\n' | source_of
refused "comptime read_file" \
    '`parse` of the vendored library `csv` reads a file while the program is built, and so uses `io`' 'it calls `read_file`'
printf 'func text() -> String {\n    return read_file("data.txt")\n}\n\nval T: String = comptime text()\n\npub func parse(s: String) -> Int {\n    return T.len()\n}\n' | source_of
refused "comptime of a function that reads" '`text` of the vendored library `csv` reads a file while the program is built'
printf 'func square(n: Int) -> Int {\n    return n * n\n}\n\npub func parse(s: String) -> Int {\n    return comptime square(4)\n}\n' | source_of
accepted "comptime that reads nothing"
program $'[vendor.csv]\ncaps = "io"'
printf 'pub func parse(s: String) -> Int {\n    val t = comptime read_file("data.txt")\n    return t.len()\n}\n' | source_of
accepted "comptime read_file under io"

# ── What the program gives it counts for the program ─────────────────────
program "${LIMIT}"
source_of <<'IRON'
pub interface Sink {
    func put(s: String)
    func twice(s: String) {
        self.put(s)
        self.put(s)
    }
}

pub func feed(var s: Sink) {
    s.put("fed")
    s.twice("again")
}

pub func apply(f: func(Int) -> Int, x: Int) -> Int {
    return f(x)
}

pub func hold[T](x: T) -> Int {
    val kept: [T] = [x]
    return kept.len()
}

pub func put_all[T: Sink](var x: T) {
    x.put("generic")
}

pub func end_all(var xs: [Sink]) {
    xs.clear()
}
IRON
cat > src/main.iron <<'IRON'
object Out {
    val n: Int
    drop {
        println("dropped {self.n}")
    }
    copy {
        println("copied")
    }
}

patch object Out impl Sink {
    func put(s: String) {
        println(s)
    }
}

func main() {
    var o: Sink = Out(1)
    feed(o)
    val got = apply(func(n: Int) -> Int {
        println("called")
        return n + 1
    }, 1)
    println("{got}")
    println("{hold(Out(2))}")
    var p = Out(3)
    put_all(p)
    var all: [Sink] = [Out(4)]
    end_all(all)
}
IRON
accepted "an implementation, a closure and a type of the program"
"${IRON}" run > run.log 2>&1 || { cat run.log; fail "run: what the program gives"; }
for l in fed again called generic 'dropped 4'; do grep -qx "${l}" run.log || { cat run.log; fail "run: no '${l}'"; }; done
# The same implementation in the library is the library's.
cat >> vendor/csv/src/lib.iron <<'IRON'

object Mine impl Sink {
    val n: Int
    func put(s: String) {
        println(s)
    }
}
IRON
refused "an implementation of the library" '`Mine.put` of the vendored library `csv` may use `io`'
# So is a function of the program that the library calls by name.
printf 'pub func parse(s: String) -> Int {\n    note(s)\n    return 1\n}\n' | source_of
printf 'pub func note(s: String) {\n    println(s)\n}\n\nfunc main() {\n    println("{parse("x")}")\n}\n' > src/main.iron
refused "a function of the program, by name" \
    '`parse` of the vendored library `csv` may use `io`' 'it calls `note`, which calls `println`'

# ── The manifest ─────────────────────────────────────────────────────────
printf 'func main() {\n}\n' > src/main.iron
source_of <<< "${READS}"
program $'[vendor.cvs]\ncaps = "none"'
refused "a name that is not vendored" 'line 4: [vendor.cvs] limits a library that is not there'
program $'[vendor.CSV]\ncaps = "none"'
refused "a name in other case" '[vendor.CSV] limits a library that is not there'
program $'[vendor.csv]\ncap = "none"'
refused "a misspelled key" "line 5: unknown [vendor] key 'cap'; did you mean 'caps'?"
program $'[vendor.csv]\ncaps = "disk"'
refused "no capability" 'line 5: caps must be "none", "all" or capabilities from'
program $'[vendor.csv]\n[build]'
refused "an empty table" "line 4: no caps in the [vendor] table of 'csv'"
mkdir "vendor/my.lib"
printf 'pub func dotted() {\n    println("x")\n}\n' > vendor/my.lib/a.iron
program $'[vendor."my.lib"]\ncaps = "none"'
refused "a quoted name" '`dotted` of the vendored library `my.lib` may use `io`' '`[vendor."my.lib"] caps = "none"`'
program $'[vendor."my.lib"]\ncaps = "io"\n[vendor.csv]\ncaps = "io"'
accepted "a table for each library"

# ── The report ───────────────────────────────────────────────────────────
out="$("${IRON}" check --report-caps 2>&1)" || { echo "${out}"; fail "report"; }
grep -qE '^io +parse  vendor/csv/src/lib.iron:7  \[limit io\]$' <<< "${out}" || { echo "${out}"; fail "report: the limit"; }

echo "vendor_caps OK"
