#!/usr/bin/env bash
# A pointer into the value of an interface place that a library made (#2278).
# The stub says where it leads (`into(self.a>result)`), and which of the
# pointers an object keeps a function reads and sets: a program is judged
# against the stub as it is with the source of the library in it.
# Not followed (#4195): `val p = get()`, `put(5)`, `p.v`, where both reach a
# global the stub does not declare.
# Usage: stub_payload_pointers.sh IRON_BIN
set -uo pipefail
IRON="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
IRONC="$(dirname "${IRON}")/ironc"
export PATH="$(dirname "${IRON}"):${PATH}"
WORK="$(mktemp -d -t iron-stub-payload-XXXXXX)"
trap 'rm -rf "${WORK}"' EXIT
fail() { echo "FAIL: $*"; exit 1; }
mkdir -p "${WORK}/lib/src"
cd "${WORK}/lib"
printf '[package]\nname = "held"\nversion = "0.1.0"\ntype = "lib"\n' > iron.toml
cat > src/lib.iron <<'IRON'
pub object Cell { pub val v: Int }
pub interface Shape { func cell() -> *Cell }
pub object Circle impl Shape {
    val c: Cell
    pub init(n: Int) { self.c = Cell(n) }
    pub func cell() -> *Cell { return self.c }
}
pub object Holder {
    pub var a: Shape
    var b: Shape
    pub init(n: Int) {
        self.a = Circle(n)
        self.b = Circle(n)
    }
    pub func get() -> *Cell { return self.a.cell() }
    pub func get_b() -> *Cell { return self.b.cell() }
    pub func turn(n: Int) { self.a = Circle(n) }
    pub func turn_b(n: Int) { self.b = Circle(n) }
}
pub object Book {
    var sh: Shape
    var p: ?*Cell
    pub init(n: Int) {
        self.sh = Circle(n)
        self.p = null
    }
    pub func mark() { self.p = self.sh.cell() }
    pub func turn(n: Int) { self.sh = Circle(n) }
    pub func clear() { self.p = null }
    pub func count() -> Int { return 1 }
    pub func read() -> Int {
        val q = self.p
        if q != null { return q.v }
        return 0
    }
}
var hidden: Shape = Circle(1)
pub func get() -> *Cell { return hidden.cell() }
pub func put(n: Int) { hidden = Circle(n) }
IRON
"${IRON}" build > build.log 2>&1 || { cat build.log; fail "the library does not build"; }
STUB="${WORK}/lib/target/held.iron-stub"
says() { grep -qF -- "$1" "${STUB}" || { cat "${STUB}"; fail "not in the stub: $1"; }; }
says '&self>result, into(self.a>result)'
says 'into(self.b>result)'
says 'into(self.sh>self.p), sets(self.p)'
says 'reads(self.p)'
says 'into(global hidden>result)'

cd "${WORK}"
# The program on stdin, checked against the stub and with the source.
judge() {   # $1: stale or good, $2: name
    local body how out want=0
    body="$(sed 's/; /\n/g')"
    [ "$1" = stale ] && want=1
    for how in stub source; do
        {
            local lib="${STUB}" name=held.iron-stub
            [ "${how}" = source ] && lib="${WORK}/lib/src/lib.iron" && name=lib.iron
            echo "-- @file: \"${name}\" @line: 1 @lines: $(wc -l < "${lib}" | tr -d ' ')"
            cat "${lib}"
            echo '-- @file: "app.iron" @line: 1'
            printf 'func main() {\n%s\n}\n' "${body}"
        } > package.iron
        out="$("${IRONC}" check --packed-source package.iron --borrow-check=on 2>&1)"
        local rc=$?
        [ "${rc}" = "${want}" ] || { echo "${out}"; echo "${body}"; fail "$2, with the ${how}: exit ${rc}"; }
        [ "${want}" = 0 ] || grep -q 'error\[E0376\]' <<< "${out}" || { echo "${out}"; fail "$2, with the ${how}: not E0376"; }
    done
}
H='var h = Holder(2)'
B='var b = Book(2)'
judge stale "a getter" <<< "${H}; val p = h.get(); h.turn(5); println(\"{p.v}\")"
judge stale "a getter, the field assigned" <<< "${H}; val p = h.get(); h.a = Circle(5); println(\"{p.v}\")"
judge good  "a getter, another field" <<< "${H}; val p = h.get(); h.turn_b(5); println(\"{p.v}\")"
judge stale "a getter of a private field" <<< "${H}; val p = h.get_b(); h.turn_b(5); println(\"{p.v}\")"
judge good  "a getter of a private field, another" <<< "${H}; val p = h.get_b(); h.turn(5); println(\"{p.v}\")"
judge good  "a private global, read before" <<< 'val p = get(); println("{p.v}"); put(5)'
judge stale "kept, turned, read" <<< "${B}; b.mark(); b.turn(5); println(\"{b.read()}\")"
judge good  "kept, turned, counted" <<< "${B}; b.mark(); b.turn(5); println(\"{b.count()}\")"
judge good  "kept, turned, cleared, read" <<< "${B}; b.mark(); b.turn(5); b.clear(); println(\"{b.read()}\")"
judge good  "kept, turned, kept again, read" <<< "${B}; b.mark(); b.turn(5); b.mark(); println(\"{b.read()}\")"
echo "stub_payload_pointers OK"
