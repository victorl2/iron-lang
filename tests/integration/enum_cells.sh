#!/usr/bin/env bash
# The heap cells of a recursive enum come from the runtime's allocator of
# small cells (iron_cells_impl.h, #3375): the generated C says so, trees are
# built, copied, changed and dropped in several threads and passed between
# them, and the output is the same with every cell a block of the C library.
# With valgrind, no block is lost and no freed one is read.
#
# Usage: enum_cells.sh [IRONC_BIN]
set -euo pipefail
IRONC="${1:-./build/ironc}"
IRONC="$(cd "$(dirname "${IRONC}")" && pwd)/$(basename "${IRONC}")"
SANDBOX="$(mktemp -d)"
trap 'rm -rf "${SANDBOX}"' EXIT
cd "${SANDBOX}"
cat > cells.iron <<'IRON'
enum Tree {
    Empty,
    Node(Tree, Tree),
}
-- Cells of more than one size, and a payload with an owner of its own.
enum Chain {
    End,
    Link(String, Int, Chain),
    Wide([Int; 10], Chain),
}

func grow(depth: Int) -> Tree {
    if depth == 0 { return Tree.Node(Tree.Empty, Tree.Empty) }
    return Tree.Node(grow(depth - 1), grow(depth - 1))
}
func count(t: Tree) -> Int {
    match t {
        Tree.Empty -> return 0
        Tree.Node(a, b) -> return 1 + count(a) + count(b)
    }
    return 0
}
func link(n: Int) -> Chain {
    if n == 0 { return Chain.End }
    val i = n - 1
    if i % 5 == 4 { return Chain.Wide([i, 0, 0, 0, 0, 0, 0, 0, 0, i], link(i)) }
    return Chain.Link("a text that is longer than a short one {i}", i, link(i))
}
func total(c: Chain) -> Int {
    match c {
        Chain.End -> return 0
        Chain.Link(s, n, rest) -> return s.len() + n + total(rest)
        Chain.Wide(w, rest) -> return w[9] + total(rest)
    }
    return 0
}
func work(seed: Int) -> Int {
    var sum = 0
    for i in range(20) {
        val t = grow(6 + (seed + i) % 4)
        val twin = t
        sum += count(t) + count(twin)
        sum += total(link(50 + i))
    }
    return sum
}

func main() {
    println("{count(grow(12))} {total(link(200))}")
    var sum = 0
    for round in range(3) {
        val a = spawn("a") { return work(1) }
        val b = spawn("b") { return work(2) }
        val made = spawn("made") { return grow(11) }
        sum += work(3)
        sum += await a
        sum += await b
        val t = await made
        sum += count(t)
    }
    println("{sum}")
}
IRON
fail=0
note() { echo "enum_cells: FAIL: $*"; fail=1; }
"${IRONC}" build --release --emit-c cells.iron >/dev/null
c=.iron-build/cells.c
for t in Tree Chain; do
    grep -q "iron_small_alloc(sizeof(Iron_${t}))" "${c}" || note "the cells of ${t} are not small cells"
done
grep -q "iron_small_free(v, sizeof(\*v))" "${c}" || note "a cell is freed another way"
"${IRONC}" build --release cells.iron -o cells >/dev/null
IRON_CELLS=off ./cells > off.txt
IRON_CELLS=on ./cells > on.txt
./cells > plain.txt
head -1 on.txt | grep -qx "8191 26532" || note "first line: $(head -1 on.txt)"
cmp -s off.txt on.txt || note "the output differs without the allocator"
cmp -s off.txt plain.txt || note "the output differs by default"
"${IRONC}" build --check-overflow --debug cells.iron -o cells-debug >/dev/null
./cells-debug | cmp -s - off.txt || note "the output of a debug build differs"
if [ "$(uname)" = Linux ] && command -v valgrind >/dev/null; then
    # By itself the program asks the C library for each cell under valgrind.
    valgrind --error-exitcode=9 --leak-check=full --errors-for-leak-kinds=definite,indirect \
        ./cells > vg.txt 2> vg.log || { note "valgrind"; tail -30 vg.log; }
    cmp -s off.txt vg.txt || note "the output differs under valgrind"
    blocks=$(sed -n 's/.*total heap usage: \([0-9,]*\) allocs.*/\1/p' vg.log | tr -d ,)
    [ "${blocks:-0}" -gt 8191 ] || note "valgrind saw ${blocks:-no} blocks: the cells are hidden from it"
fi
[ "${fail}" -eq 0 ] && echo "enum_cells: PASS"
exit "${fail}"
