#!/usr/bin/env bash
set -eu
iron=$1
ironc=$2
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cat > "$work/main.iron" <<'IRON'
object Boxed { val shared: Int }
func shared(n: Int) -> Int { return n + 1 }
func call_it() -> Int { return shared(1) }
func read(shared: rc [Int]) -> Int { return shared[1] }
func main() {
    val shared: rc [Int] = rc [1, 2]
    val message = "{len(\"rc\")} {shared[1]}"
    val owner = rc Boxed(read(shared))
    val w: weak rc Boxed = owner.downgrade()
    val empty: weak rc Boxed = weak rc null
    val again = w.upgrade()
    if again != null { println("{again.shared}: rc {shared[1]}") }
    // rc .downgrade() and shared[1] stay in this comment
}
IRON
if "$iron" fmt --migrate-shared --check "$work"; then exit 1; fi
"$iron" fmt --migrate-shared "$work"
cat > "$work/expected" <<'IRON'
object Boxed { val shared_: Int }
func shared_(n: Int) -> Int { return n + 1 }
func call_it() -> Int { return shared_(1) }
func read(shared_: shared [Int]) -> Int { return shared_[1] }
func main() {
    val shared_: shared [Int] = shared [1, 2]
    val message = "{len(\"rc\")} {shared_[1]}"
    val owner = shared Boxed(read(shared_))
    val w: weak Boxed = owner.weak()
    val empty: weak Boxed = weak null
    val again = w.shared()
    if again != null { println("{again.shared_}: rc {shared_[1]}") }
    // rc .downgrade() and shared[1] stay in this comment
}
IRON
diff -u "$work/expected" "$work/main.iron"
"$iron" fmt --migrate-shared --check "$work"
test "$("$ironc" run "$work/main.iron")" = "2: rc 2"
cat > "$work/compat.iron" <<'IRON'
object P { val x: Int }
func main() {
    val p: rc P = rc P(42)
    val w: weak rc P = p.downgrade()
    val again = w.upgrade()
    if again != null { println("{again.x}") }
}
IRON
test "$("$ironc" run "$work/compat.iron")" = "42"
cd "$work"
"$ironc" build compat.iron --emit-c
cp .iron-build/compat.c old.c
"$iron" fmt "$work/compat.iron"
grep -Fq 'val p: shared P = shared P(42)' "$work/compat.iron"
grep -Fq 'val w: weak P = p.weak()' "$work/compat.iron"
grep -Fq 'val again = w.shared()' "$work/compat.iron"
test "$("$ironc" run "$work/compat.iron")" = "42"

"$ironc" build compat.iron --emit-c
cmp old.c .iron-build/compat.c

# Resolve uses in a different file, even if the caller is visited first.
mkdir "$work/pkg"
printf 'func read() -> Int { return shared[1] }\n' > "$work/pkg/a.iron"
printf 'pub val shared = rc [1, 2]\n' > "$work/pkg/z.iron"
"$iron" fmt --migrate-shared "$work/pkg"
grep -Fq 'return shared_[1]' "$work/pkg/a.iron"
grep -Fq 'val shared_ = shared [1, 2]' "$work/pkg/z.iron"
"$iron" fmt --migrate-shared --check "$work/pkg"

cat > "$work/tuple.iron" <<'IRON'
func main() {
    val (shared, n) = ([5, 8], 1)
    println("{shared[n]}")
}
IRON
"$iron" fmt --migrate-shared "$work/tuple.iron"
grep -Fq 'val (shared_, n)' "$work/tuple.iron"
grep -Fq '{shared_[n]}' "$work/tuple.iron"
