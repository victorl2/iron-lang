#!/usr/bin/env bash
# Integration-corpus tree-sitter parse gate. Runs every valid Iron program
# in the repo through `tree-sitter parse` and fails when any file produces
# ERROR or MISSING nodes:
#
#   tests/integration/**/*.iron   except the negative suites (v4-fail,
#                                 diagnostics), which hold invalid code
#   tests/conventional/**/*.iron  the corpus of conventional programs; its
#                                 rejected programs are valid syntax
#   src/stdlib/**/*.iron
#   examples/**/*.iron
#
# This is the structural-parity fence between the Iron parser
# (src/parser/parser.c) and the tree-sitter grammar that Neovim and Zed
# highlight with: a program using a construct the grammar does not cover
# turns this test red, prompting the developer to either (a) add the rule
# to grammar.js.in + grammar.js and regenerate, or (b) add an explicit
# known-skip entry below with a reason.
#
# Exit codes:
#   0   every file parses with zero ERROR/MISSING nodes
#   1   at least one file failed; stderr lists the offenders
#   77  tree-sitter-cli not available (CTest SKIP code)
#
# Environment:
#   TREE_SITTER  optional override for the tree-sitter executable.
#                Otherwise resolved from PATH, then from the grammar
#                directory's node_modules/.bin.
set -euo pipefail

REPO=$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)
GRAMMAR_DIR="$REPO/grammars/tree-sitter/iron"
# tree-sitter caches the compiled parser by language name in one directory
# for every checkout and rebuilds it only when src/parser.c is newer than
# the cached library, so with several checkouts of the grammar on one
# machine it would run another checkout's parser. Keep this checkout's
# library in a directory of its own (.cache/ is ignored by git).
export TREE_SITTER_LIBDIR="${TREE_SITTER_LIBDIR:-$GRAMMAR_DIR/.cache/tree-sitter-lib}"
mkdir -p "$TREE_SITTER_LIBDIR"
# tree-sitter also takes a lock under the user's cache directory
# (~/.cache/tree-sitter/lock) while it loads the parser. On a machine that
# runs several jobs as one user that directory is shared, and a job that
# clears it while this one starts makes the load fail (#1726). The lock
# goes with this checkout's library.
export XDG_CACHE_HOME="$TREE_SITTER_LIBDIR/cache"
mkdir -p "$XDG_CACHE_HOME"

# Tooling discovery: global install, then local node_modules, then skip.
if [ -n "${TREE_SITTER:-}" ]; then
    TS="$TREE_SITTER"
elif command -v tree-sitter >/dev/null 2>&1; then
    TS=$(command -v tree-sitter)
elif [ -x "$GRAMMAR_DIR/node_modules/.bin/tree-sitter" ]; then
    TS="$GRAMMAR_DIR/node_modules/.bin/tree-sitter"
else
    echo "iron-lsp: tree-sitter-cli not found. Run 'npm install' in $GRAMMAR_DIR." >&2
    exit 77  # CTest SKIP
fi

KNOWN_SKIPS=(
    # Backslash-escaped quotes inside an interpolation
    # (`"{Url.default_port(\"http\")}"`). Iron's lexer re-lexes the
    # interpolation text; tree-sitter would need an external scanner.
    url_parse_basic.iron
    string_interpolation_lexing.iron
    # Deliberately invalid source used by the vendor test.
    broken_test.iron
)

contains_skip() {
    local name="$1"
    local s
    for s in "${KNOWN_SKIPS[@]}"; do
        if [ "$s" = "$name" ]; then return 0; fi
    done
    return 1
}

cd "$GRAMMAR_DIR"
if [ ! -f "src/parser.c" ]; then
    "$TS" generate >/dev/null
fi

list=$(mktemp)
probe=$(mktemp -d)
trap 'rm -rf "$list" "$probe"' EXIT

# A file counts as clean when the parser prints no ERROR or MISSING node
# for it, which is also what a parser that never ran prints (#1372: a
# tree-sitter binary that cannot start, `GLIBC_2.39' not found). Parse a
# known-good program first and require its tree.
printf 'func main() {\n    println("ok")\n}\n' > "$probe/probe.iron"
if ! probe_out=$("$TS" parse "$probe/probe.iron" 2>&1) ||
   ! grep -q '(source_file' <<< "$probe_out" ||
   grep -qE '\((ERROR|MISSING)' <<< "$probe_out"; then
    echo "$probe_out" | head -20 >&2
    echo "iron-lsp: $TS did not parse a known-good program; the parse gate cannot run" >&2
    exit 1
fi
total=0
skipped=0
while IFS= read -r f; do
    total=$((total+1))
    if contains_skip "$(basename "$f")"; then
        skipped=$((skipped+1))
        continue
    fi
    echo "$f" >> "$list"
done < <(find "$REPO/tests/integration" "$REPO/tests/conventional" "$REPO/tests/raylib" "$REPO/src/stdlib" "$REPO/examples" \
              -name '*.iron' \
              -not -path '*/v4-fail/*' \
              -not -path '*/diagnostics/*' | sort)

# One process for the whole list; --quiet prints only the files that hold
# ERROR or MISSING nodes.
status=0
out=$("$TS" parse --quiet --paths "$list" 2>&1) || status=$?
bad=$(echo "$out" | grep -E '\((ERROR|MISSING)' || true)
# tree-sitter exits non-zero when a file holds an error node; a non-zero
# exit with none listed means the parse itself failed.
if [ "$status" -ne 0 ] && [ -z "$bad" ]; then
    echo "$out" | head -20 >&2
    echo "iron-lsp: tree-sitter parse exited with $status without reporting a parse error" >&2
    exit 1
fi

if [ -n "$bad" ]; then
    fail=$(echo "$bad" | wc -l | tr -d ' ')
    echo "$bad" | head -40 >&2
    echo "iron-lsp: $fail / $total Iron programs failed the tree-sitter parse gate (skipped=$skipped)" >&2
    exit 1
fi
if [ "$total" -lt 100 ]; then
    echo "iron-lsp: only $total Iron programs found; the corpus paths look wrong" >&2
    exit 1
fi

echo "iron-lsp: all $((total - skipped)) / $total Iron programs parsed cleanly (skipped=$skipped)"
