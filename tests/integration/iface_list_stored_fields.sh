#!/bin/bash
# iface_list_stored_fields.sh: which fields a list of interface values
# stores (#1692).
#
# A list of interface values may leave a field of an implementor out of
# its storage when nothing in the program can read it. Output tests show
# that a kept field reads back; they cannot show that an unread field is
# still left out, nor that every part of the generated C (the storage
# struct, push, the loops in every function) agrees on the same fields.
# This reads the generated C of a small program:
#   - a field nothing reads has no column and no member in the reduced
#     struct;
#   - a field read only after a type test, in another function, is stored;
#   - a function that receives the list rebuilds the element from the
#     same columns the function that built it filled.
#
# Usage: iface_list_stored_fields.sh path/to/ironc
set -u
ironc="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
work=$(mktemp -d "${TMPDIR:-/tmp}/iron_iface_stored_XXXXXX")
trap 'rm -rf "${work}"' EXIT
cat > "${work}/soa.iron" <<'IRON'
interface Body {
    readonly func ident() -> Int
}
object Ball impl Body {
    val id: Int
    val seen: Int
    val unread: Int
    readonly func ident() -> Int { return self.id }
}
object Cube impl Body {
    val id: Int
    val late: Int
    val unread: Int
    readonly func ident() -> Int { return self.id }
}
func late_of(b: Body) -> Int {
    match b {
        Ball(q) -> { return q.seen }
        Cube(c) -> { return c.late }
    }
    return 0
}
func ids(xs: [Body]) -> Int {
    var n = 0
    for b in xs { n = n + b.ident() + late_of(b) }
    return n
}
func main() {
    val xs: [Body, layout: soa] = [Ball(1, 2, 3), Cube(7, 8, 9)]
    println("{ids(xs)}")
}
IRON
sed 's/, layout: soa//' "${work}/soa.iron" > "${work}/aos.iron"
fail=0
for p in soa aos; do
    (cd "${work}" && "${ironc}" build ${p}.iron --emit-c > ${p}.log 2>&1) || { cat "${work}/${p}.log"; exit 1; }
    out=$(cd "${work}" && "${ironc}" run ${p}.iron 2>/dev/null)
    [ "${out}" = "18" ] || { echo "[FAIL] ${p}: printed '${out}', expected 18"; fail=1; }
done
need()  { grep -qE -- "$3" "${work}/.iron-build/$1.c" || { echo "[FAIL] $1: $2: no match for /$3/"; fail=1; }; }
none()  { ! grep -qE -- "$3" "${work}/.iron-build/$1.c" || { echo "[FAIL] $1: $2: unexpected match for /$3/"; fail=1; }; }
count() { n=$(grep -cE -- "$3" "${work}/.iron-build/$1.c"); [ "${n}" = "$4" ] || { echo "[FAIL] $1: $2: expected $4 matches of /$3/, got ${n}"; fail=1; }; }

# field by field
need  soa "a method's field has a column"            '^ +[a-z0-9_]+ \*ball_id;'
need  soa "a field read after a type test has one"   '^ +[a-z0-9_]+ \*cube_late;'
need  soa "the same for the other implementor"       '^ +[a-z0-9_]+ \*ball_seen;'
none  soa "a field nothing reads has no column"      '(ball|cube)_unread'
count soa "the receiving loop reads the late column" '_(el|tmp_cube)\.late = .*_v1\.cube_late\[' 1
count soa "and the id column"                        '_(el|tmp_cube)\.id = .*_v1\.cube_id\[' 1

# whole elements, reduced struct
need  aos "the reduced struct is declared"           '^\} Iron_Cube_Stor;'
need  aos "it keeps 2 of 3 fields"                   'Reduced storage for Cube \(2/3 fields\)'
none  aos "push copies no unread field"              '_items\[[^]]*\]\.unread = '
need  aos "push copies the late field"               'cube_items\[[^]]*\]\.late = '
[ "${fail}" -eq 0 ] && echo "iface list stored fields: ok"
exit "${fail}"
