#!/usr/bin/env bash
# try (#2037): the positions the code generator does not order yet are a
# build error with its own code (E0347), reported once, never a wrong
# program. Each file in try_position/ must fail to build with exactly one
# error, E0347.
set -u
IRONC="$1"
# shellcheck source=tests/support/borrow_mode.sh
. "$(dirname "$0")/../support/borrow_mode.sh"
build_unchecked
DIR="$(cd "$(dirname "$0")" && pwd)/try_position"
WORK="$(mktemp -d)"
trap 'rm -rf "${WORK}"' EXIT
fail=0
for f in "${DIR}"/*.iron; do
    name="$(basename "${f}" .iron)"
    if "${IRONC}" build "${f}" -o "${WORK}/${name}" > "${WORK}/${name}.log" 2>&1; then
        echo "FAIL ${name}: built"; fail=1; continue
    fi
    errors=$(grep -c '^error' "${WORK}/${name}.log")
    if [ "${errors}" != "1" ] || ! grep -q '^error\[E0347\]' "${WORK}/${name}.log"; then
        echo "FAIL ${name}: expected one error, E0347"; cat "${WORK}/${name}.log"; fail=1; continue
    fi
    echo "ok   ${name}"
done
exit ${fail}
