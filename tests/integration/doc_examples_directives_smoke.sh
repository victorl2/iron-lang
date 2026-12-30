#!/usr/bin/env bash
# scripts/test_doc_examples.sh reads directives on the line before a
# ```iron fence. A misspelt one used to be ignored and the block compiled
# as an ordinary example: `<!-- doctest-skip -->` (no reason) above the
# E0384 example of the manual's capability section failed Doc Test with
# "iron build failed". An unknown doctest- directive now fails the run,
# and doctest-expect-error passes on the code the compiler reports.
# Usage: doc_examples_directives_smoke.sh IRON_BIN SOURCE_DIR
set -uo pipefail
IRON="$1"
SRC="$2"
work="$(mktemp -d)"
trap 'rm -rf "${work}"' EXIT
fail() { echo "FAIL: $*"; exit 1; }

caps_block='```iron
import io

func load(path: String) -> String {
    return IO.read_file(path).value_or("")
}

//iron:caps none
func parse(path: String) -> Int {
    return len(load(path))
}
```'

printf '# t\n\n<!-- doctest-skip -->\n%s\n' "${caps_block}" > "${work}/bad.md"
out="$(cd "${SRC}" && MD_FILE="${work}/bad.md" bash scripts/test_doc_examples.sh "${IRON}" 2>&1)" &&
    { echo "${out}"; fail "a doctest-skip without a reason was accepted"; }
grep -q 'UNKNOWN_DIRECTIVE 3' <<< "${out}" || { echo "${out}"; fail "the misspelt directive is not named"; }

printf '# t\n\n<!-- doctest-expect-error: E0384 -->\n%s\n' "${caps_block}" > "${work}/good.md"
out="$(cd "${SRC}" && MD_FILE="${work}/good.md" bash scripts/test_doc_examples.sh "${IRON}" 2>&1)" ||
    { echo "${out}"; fail "the E0384 example does not fail with E0384"; }

# expect-warning builds, runs and wants the code; expect-stop wants a program
# that builds and then stops with the text; doctest-flags reach the compiler.
run() { (cd "${SRC}" && MD_FILE="$1" bash scripts/test_doc_examples.sh "${IRON}" 2>&1); }
unused='```iron
func f() -> Result[Int, String] { return Result.Ok(1) }
func main() { f() }
```'
stops='```iron
func main() {
    val xs = [1, 2]
    println("{xs[xs.len()]}")
}
```'
quiet='```iron
func main() { println("x") }
```'
extern='```iron
extern func llabs(x: Int) -> Int
func main() { println("{llabs(-5)}") }
```'
printf '# t\n\n<!-- doctest-expect-warning: W0620 -->\n%s\n\n<!-- doctest-expect-stop: out of bounds -->\n%s\n' \
    "${unused}" "${stops}" > "${work}/run.md"
out="$(run "${work}/run.md")" || { echo "${out}"; fail "expect-warning or expect-stop fails on a right example"; }
printf '# t\n\n<!-- doctest-expect-warning: W0620 -->\n%s\n' "${quiet}" > "${work}/nowarn.md"
out="$(run "${work}/nowarn.md")" && { echo "${out}"; fail "expect-warning passed without the warning"; }
printf '# t\n\n<!-- doctest-expect-stop: out of bounds -->\n%s\n' "${quiet}" > "${work}/nostop.md"
out="$(run "${work}/nostop.md")" && { echo "${out}"; fail "expect-stop passed on a program that ends well"; }
printf '# t\n\n<!-- doctest-flags: --borrow-check=on -->\n\n<!-- doctest-expect-error: E0374 -->\n%s\n' \
    "${extern}" > "${work}/flags.md"
out="$(run "${work}/flags.md")" || { echo "${out}"; fail "doctest-flags did not reach the compiler"; }
printf '# t\n\n<!-- doctest-check-only: no build -->\n\n%s\n' "${stops}" > "${work}/check.md"
out="$(run "${work}/check.md")" || { echo "${out}"; fail "doctest-check-only ran the program"; }

# The manual keeps the old version of an example next to its replacement.
# Check the shared output against the current program.
pair='<!-- unreleased -->
```iron
func main() { println("x") }
```
<!-- /unreleased -->
<!-- released:
```released iron
func main() { println("old") }
```
-->'
printf '%s\n\n```output\nx\n```\n' "${pair}" > "${work}/pair.md"
out="$(run "${work}/pair.md")" || { echo "${out}"; fail "lost the output after a released example"; }
grep -q 'output matches' <<< "${out}" || fail "output was ignored"
printf '%s\n\n```output\nold\n```\n' "${pair}" > "${work}/old.md"
out="$(run "${work}/old.md")" && fail "accepted the released output"
grep -q 'stdout differs' <<< "${out}" || { echo "${out}"; fail "the output was not compared"; }
printf '%s\n\nA new paragraph.\n\n```output\nx\n```\n' "${pair}" > "${work}/stray.md"
out="$(run "${work}/stray.md")" && fail "accepted output after prose"
grep -q STRAY_OUTPUT <<< "${out}" || fail "missing stray output error"

echo "doc_examples_directives_smoke OK"
