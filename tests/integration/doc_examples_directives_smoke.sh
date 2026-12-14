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

echo "doc_examples_directives_smoke OK"
