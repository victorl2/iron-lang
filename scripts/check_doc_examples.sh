#!/usr/bin/env bash
# Check every Iron fence in the user-facing Markdown documentation, with the
# compiler given (a build of this tree), and then what the site publishes
# with the compiler of the latest release (scripts/check_site_release.py):
# the site describes the release, so its samples must be true for it.
# IRON_SKIP_RELEASED_CHECK=1 leaves the second part out (no network).
#
# A document may opt into compile-only checking with a file-level marker:
#   <!-- doctest-build-only: <reason> -->
# Individual fences that cannot be compiled use the existing immediately
# preceding `doctest-skip` marker understood by test_doc_examples.sh.

set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
IRON_BIN_ARG="${1:-${ROOT}/build/iron}"
IRON_BIN="$(cd "$(dirname "${IRON_BIN_ARG}")" && pwd)/$(basename "${IRON_BIN_ARG}")"

cd "${ROOT}"

files=(README.md docs/*.md docs/guide/*.md docs/diagnostics/*.md docs/llms/*.md)
checked_files=0
checked_blocks=0

for file in "${files[@]}"; do
    [ -f "${file}" ] || continue
    blocks="$(grep -Ec '^```iron[[:space:]]*$' "${file}" || true)"
    [ "${blocks}" -gt 0 ] || continue

    build_only=0
    if grep -Eq '^<!--[[:space:]]*doctest-build-only:[[:space:]].+-->[[:space:]]*$' "${file}"; then
        build_only=1
    fi

    echo "=== ${file} (${blocks} Iron blocks) ==="
    DOCTEST_BUILD_ONLY="${build_only}" MD_FILE="${file}" \
        bash scripts/test_doc_examples.sh "${IRON_BIN}"
    checked_files=$((checked_files + 1))
    checked_blocks=$((checked_blocks + blocks))
done

# The raylib reference of the site: hundreds of fragments, type-checked
# (building each one links raylib; the guide's programs above are built).
python3 scripts/check_raylib_reference.py --blocks "${IRON_BIN}" --full | tail -1

# The samples and examples the site shows that are not in a Markdown file.
for sample in docs/site/content/samples/*.iron docs/examples/*.iron; do
    [ -f "${sample}" ] || continue
    out="$(mktemp -d -t iron-sample-XXXXXX)"
    if ! (cd "${out}" && "${IRON_BIN}" build "${ROOT}/${sample}" -o "${out}/sample") > "${out}/log" 2>&1; then
        echo "FAIL: ${sample} does not build"; cat "${out}/log"; rm -rf "${out}"; exit 1
    fi
    rm -rf "${out}"
    echo "PASS ${sample} (built)"
done

echo "check_doc_examples OK: files=${checked_files} blocks=${checked_blocks}"

if [ "${IRON_SKIP_RELEASED_CHECK:-0}" = 1 ]; then
    echo "check_site_release skipped (IRON_SKIP_RELEASED_CHECK=1)"
else
    echo "=== the site's sources with the compiler of the latest release ==="
    python3 scripts/check_site_release.py
fi
