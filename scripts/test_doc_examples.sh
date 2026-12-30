#!/usr/bin/env bash
# Build and run every fenced ```iron block of a markdown file.
#
# For each ```iron block:
#   1. the body is written to a temp .iron file (blocks without a
#      `func main()` are wrapped in one, see MAIN_RE below);
#   2. the file is compiled with `iron build`;
#   3. the binary is run with a timeout; a non-zero exit fails the block;
#   4. if a ```output block follows the ```iron block (only blank lines
#      between them), the program's stdout must match it exactly.
#
# Directives on the line IMMEDIATELY before a ```iron fence:
#   <!-- doctest-skip: <reason> -->          skip the block (logged as SKIP)
#   <!-- doctest-expect-error: E0123 -->     the block must FAIL to compile
#                                            and the compiler output must
#                                            mention the given code
#   <!-- doctest-expect-warning: W0123 -->   the block must build and run,
#                                            and the compiler output must
#                                            mention the given code
#   <!-- doctest-expect-stop: <text> -->     the block must build, and the
#                                            program must stop with a
#                                            non-zero status and <text> on
#                                            its standard error
#   <!-- doctest-test -->                    the block holds `test` blocks:
#                                            run them with `IRON_BIN test`,
#                                            which must pass
#
# Every fenced code block in the file must carry a language tag; an
# untagged ``` fence fails the test so new examples cannot bypass it.
#
# Usage: test_doc_examples.sh [IRON_BIN]
#   IRON_BIN: path to the iron binary (default: ./build/iron).
#   MD_FILE=path/to/other.md overrides the markdown file
#   (default: docs/language_definition.md).
#   DOCTEST_TIMEOUT=seconds caps each program run (default: 60).
#   DOCTEST_BUILD_ONLY=1 compiles every block but runs none: for guides
#   whose programs need a network peer or a window (networking, raylib).
#
# Statement-block wrapping heuristic: a block that declares `func main()`
# is compiled verbatim; a block with top-level declarations but no main
# gets an empty `func main() {}` appended; any other block is wrapped in
# `func main() {\n<body>\n}` so a few bare statements can be shown.
#
# A file-level directive anywhere in the markdown,
#   <!-- doctest-imports: http websocket net io -->
# names modules every wrapped block imports (blocks that already import a
# module keep their own line), so a guide can show snippets without
# repeating its imports.
#
# A second one,
#   <!-- doctest-flags: --borrow-check=on -->
# gives every build and test of the file these compiler flags. A third,
#   <!-- doctest-check-only: <reason> -->
# type-checks every block (`iron check`) and builds none, for a guide whose
# programs need something this machine may not have (the ml backend).
#
# Final marker on success: `test_doc_examples OK`.

set -euo pipefail

IRON_BIN_ARG="${1:-./build/iron}"
IRON_BIN="$(cd "$(dirname "${IRON_BIN_ARG}")" && pwd)/$(basename "${IRON_BIN_ARG}")"

[ -x "${IRON_BIN}" ] || { echo "FAIL: iron not executable: ${IRON_BIN}" >&2; exit 1; }

MD_FILE="${MD_FILE:-docs/language_definition.md}"
[ -r "${MD_FILE}" ] || { echo "FAIL: cannot read MD_FILE: ${MD_FILE}" >&2; exit 1; }
DOCTEST_TIMEOUT="${DOCTEST_TIMEOUT:-60}"

WORK="$(mktemp -d -t iron-doctest-XXXXXX)"
DOC_IMPORTS="$(sed -nE 's/^<!--[[:space:]]*doctest-imports:[[:space:]]*(.*)-->[[:space:]]*$/\1/p' "${MD_FILE}" | head -1)"
DOC_FLAGS="$(sed -nE 's/^<!--[[:space:]]*doctest-flags:[[:space:]]*(.*)-->[[:space:]]*$/\1/p' "${MD_FILE}" | head -1)"
COMPILE="build"
if grep -Eq '^<!--[[:space:]]*doctest-check-only:[[:space:]].+-->[[:space:]]*$' "${MD_FILE}"; then
    COMPILE="check"
fi
trap 'rm -rf "${WORK}"' EXIT
mkdir -p "${WORK}/blocks"

# One awk pass over MD_FILE. For every fence it emits:
#   block_<N>.body    the raw body of a ```iron block
#   block_<N>.meta    "<start> <end> <mode> <arg>" where mode is one of
#                     run | skip | error | warning | stop | test, and arg is
#                     the skip reason, the expected code or the expected text
#   block_<N>.out     the body of the ```output block that follows block N
#   _untagged         start lines of fences without a language tag
#   _error            UNCLOSED_FENCE <line>
awk -v workdir="${WORK}/blocks" '
    function flush_directive() { pending_mode = ""; pending_arg = "" }
    BEGIN {
        in_block = 0; block_num = 0; kind = ""
        pending_mode = ""; pending_arg = ""
        last_iron_block = 0; last_iron_end = 0
    }
    {
        line = $0
        trimmed = line
        sub(/[[:space:]]+$/, "", trimmed)

        if (in_block == 0) {
            # A replacement and its released version can share one output
            # block. Keep the current example through the hidden alternative.
            if (only_blank_since_iron && trimmed == "<!-- /unreleased -->") next
            if (only_blank_since_iron && trimmed == "<!-- released:") {
                alternative = 1
                next
            }
            if (alternative && trimmed == "```released iron") {
                kind = "released"
                in_block = 1
                next
            }
            if (alternative && trimmed == "-->") {
                alternative = 0
                next
            }
            alternative = 0
            if (trimmed ~ /^```/) {
                tag = trimmed
                sub(/^```/, "", tag)
                if (tag == "") {
                    print NR >> (workdir "/_untagged")
                    kind = "other"
                } else if (tag == "iron") {
                    kind = "iron"
                    block_num++
                    start_lineno = NR
                    body_path = workdir "/block_" block_num ".body"
                    printf "" > body_path
                    mode = (pending_mode == "") ? "run" : pending_mode
                    arg = pending_arg
                } else if (tag == "output") {
                    # An output block belongs to the iron block that ended
                    # just before it (apart from blank lines and release markers).
                    kind = "output"
                    if (last_iron_block > 0 && only_blank_since_iron) {
                        out_path = workdir "/block_" last_iron_block ".out"
                        printf "" > out_path
                    } else {
                        print "STRAY_OUTPUT " NR >> (workdir "/_error")
                        out_path = ""
                    }
                } else {
                    kind = "other"
                }
                in_block = 1
                flush_directive()
                next
            }
            if (trimmed == "") {
                # A blank line keeps a pending directive only if it is
                # directly followed by the fence; directives must be on the
                # line immediately before the fence, so drop it here.
                flush_directive()
                next
            }
            only_blank_since_iron = 0
            if (match(trimmed, /^<!--[[:space:]]*doctest-skip:[[:space:]]*.+-->[[:space:]]*$/)) {
                reason = trimmed
                sub(/^<!--[[:space:]]*doctest-skip:[[:space:]]*/, "", reason)
                sub(/[[:space:]]*-->[[:space:]]*$/, "", reason)
                pending_mode = "skip"; pending_arg = reason
            } else if (match(trimmed, /^<!--[[:space:]]*doctest-expect-error:[[:space:]]*[EW][0-9]+[[:space:]]*-->[[:space:]]*$/)) {
                code = trimmed
                sub(/^<!--[[:space:]]*doctest-expect-error:[[:space:]]*/, "", code)
                sub(/[[:space:]]*-->[[:space:]]*$/, "", code)
                pending_mode = "error"; pending_arg = code
            } else if (match(trimmed, /^<!--[[:space:]]*doctest-expect-warning:[[:space:]]*W[0-9]+[[:space:]]*-->[[:space:]]*$/)) {
                code = trimmed
                sub(/^<!--[[:space:]]*doctest-expect-warning:[[:space:]]*/, "", code)
                sub(/[[:space:]]*-->[[:space:]]*$/, "", code)
                pending_mode = "warning"; pending_arg = code
            } else if (match(trimmed, /^<!--[[:space:]]*doctest-expect-stop:[[:space:]]*.+-->[[:space:]]*$/)) {
                text = trimmed
                sub(/^<!--[[:space:]]*doctest-expect-stop:[[:space:]]*/, "", text)
                sub(/[[:space:]]*-->[[:space:]]*$/, "", text)
                pending_mode = "stop"; pending_arg = text
            } else if (match(trimmed, /^<!--[[:space:]]*doctest-test[[:space:]]*-->[[:space:]]*$/)) {
                pending_mode = "test"; pending_arg = ""
            } else {
                # A misspelt directive (`<!-- doctest-skip -->` without its
                # reason) would otherwise be ignored and the block run.
                if (match(trimmed, /^<!--[[:space:]]*doctest-/) &&
                    !match(trimmed, /^<!--[[:space:]]*doctest-(imports|flags|build-only|check-only):/))
                    print "UNKNOWN_DIRECTIVE " NR ": " trimmed >> (workdir "/_error")
                flush_directive()
            }
            next
        }

        # Inside a fence: close on a bare ``` line.
        if (trimmed == "```") {
            if (kind == "iron") {
                meta_path = workdir "/block_" block_num ".meta"
                print start_lineno " " NR " " mode " " arg > meta_path
                close(meta_path)
                close(body_path)
                last_iron_block = block_num
                only_blank_since_iron = 1
            } else if (kind == "output") {
                if (out_path != "") close(out_path)
                only_blank_since_iron = 0
            } else if (kind != "released") {
                only_blank_since_iron = 0
            }
            in_block = 0
            kind = ""
            next
        }
        if (kind == "iron") print line >> body_path
        else if (kind == "output" && out_path != "") print line >> out_path
    }
    END {
        if (in_block) print "UNCLOSED_FENCE " start_lineno >> (workdir "/_error")
        print block_num > (workdir "/_count")
    }
' "${MD_FILE}"

FAIL=0

if [ -f "${WORK}/blocks/_error" ]; then
    while read -r err; do
        echo "FAIL: ${MD_FILE}: ${err}" >&2
    done < "${WORK}/blocks/_error"
    FAIL=1
fi

if [ -f "${WORK}/blocks/_untagged" ]; then
    while read -r lineno; do
        echo "FAIL: ${MD_FILE}:${lineno}: code fence without a language tag (use iron, output, toml, sh, text or ebnf)" >&2
    done < "${WORK}/blocks/_untagged"
    FAIL=1
fi

TOTAL="$(cat "${WORK}/blocks/_count")"
PASS=0
SKIP=0

# A block that declares `func main()` is a complete program; anything else
# is wrapped in a main function.
MAIN_RE='^[[:space:]]*(pub[[:space:]]+)?func[[:space:]]+main[[:space:]]*\('

# Run a command with a timeout, portably (macOS has no `timeout`).
run_with_timeout() {
    local secs="$1"; shift
    "$@" &
    local pid=$!
    local waited=0
    while kill -0 "${pid}" 2>/dev/null; do
        if [ "${waited}" -ge "${secs}" ]; then
            kill -9 "${pid}" 2>/dev/null || true
            wait "${pid}" 2>/dev/null || true
            return 124
        fi
        sleep 1
        waited=$((waited + 1))
    done
    wait "${pid}"
}

i=0
while [ "$i" -lt "$TOTAL" ]; do
    i=$((i + 1))
    body_path="${WORK}/blocks/block_${i}.body"
    meta_path="${WORK}/blocks/block_${i}.meta"
    out_path="${WORK}/blocks/block_${i}.out"

    meta="$(cat "${meta_path}")"
    start_lineno="$(echo "${meta}" | awk '{print $1}')"
    end_lineno="$(echo "${meta}" | awk '{print $2}')"
    mode="$(echo "${meta}" | awk '{print $3}')"
    arg="$(echo "${meta}" | cut -d' ' -f4-)"
    where="lines ${start_lineno}-${end_lineno}"

    if [ "${mode}" = "skip" ]; then
        echo "SKIP ${where}: ${arg}"
        SKIP=$((SKIP + 1))
        continue
    fi

    src_path="${WORK}/blocks/block_${i}.iron"
    : > "${src_path}"
    for module in ${DOC_IMPORTS}; do
        grep -Eq "^import ${module}\b" "${body_path}" || echo "import ${module}" >> "${src_path}"
    done
    if grep -Eq "${MAIN_RE}" "${body_path}"; then
        cat "${body_path}" >> "${src_path}"
    elif grep -Eq '^((pub )?(func|object|enum|interface|extern) |test ")' "${body_path}"; then
        { cat "${body_path}"; echo; echo "func main() {}"; } >> "${src_path}"
    else
        # Bare statements: the block's own import lines go above main.
        grep -E '^import ' "${body_path}" >> "${src_path}" || true
        { echo "func main() {"; grep -Ev '^import ' "${body_path}"; echo "}"; } >> "${src_path}"
    fi

    if [ "${mode}" = "test" ]; then
        test_log="${WORK}/blocks/block_${i}.test"
        set +e
        (cd "${WORK}/blocks" && "${IRON_BIN}" test "${src_path}" ${DOC_FLAGS}) > "${test_log}" 2>&1
        rc=$?
        set -e
        if [ "${rc}" -eq 0 ]; then
            echo "PASS ${where} (tests pass)"
            PASS=$((PASS + 1))
        else
            echo "FAIL ${where}: its test blocks failed (exit ${rc})"
            echo "--- source ---"; cat "${src_path}"
            echo "--- test output ---"; cat "${test_log}"
            echo "--- end of failure ${where} ---"
            FAIL=$((FAIL + 1))
        fi
        continue
    fi

    bin_path="${WORK}/blocks/block_${i}.bin"
    build_log="${WORK}/blocks/block_${i}.build"
    set +e
    if [ "${COMPILE}" = "check" ]; then
        (cd "${WORK}/blocks" && "${IRON_BIN}" check "${src_path}" ${DOC_FLAGS}) > "${build_log}" 2>&1
    else
        (cd "${WORK}/blocks" && "${IRON_BIN}" build "${src_path}" -o "${bin_path}" ${DOC_FLAGS}) > "${build_log}" 2>&1
    fi
    rc=$?
    set -e

    if [ "${mode}" = "error" ]; then
        if [ "${rc}" -ne 0 ] && grep -Fq "${arg}" "${build_log}"; then
            echo "PASS ${where} (rejected with ${arg})"
            PASS=$((PASS + 1))
        else
            echo "FAIL ${where}: expected compile error ${arg}"
            echo "--- source ---"; cat "${src_path}"
            echo "--- iron build output (exit ${rc}) ---"; cat "${build_log}"
            echo "--- end of failure ${where} ---"
            FAIL=$((FAIL + 1))
        fi
        continue
    fi

    if [ "${rc}" -ne 0 ]; then
        echo "FAIL ${where}: iron build failed"
        echo "--- source ---"; cat "${src_path}"
        echo "--- iron build output ---"; cat "${build_log}"
        echo "--- end of failure ${where} ---"
        FAIL=$((FAIL + 1))
        continue
    fi

    if [ "${mode}" = "warning" ] && ! grep -Fq "${arg}" "${build_log}"; then
        echo "FAIL ${where}: expected warning ${arg}"
        echo "--- source ---"; cat "${src_path}"
        echo "--- iron build output ---"; cat "${build_log}"
        echo "--- end of failure ${where} ---"
        FAIL=$((FAIL + 1))
        continue
    fi

    if [ "${COMPILE}" = "check" ]; then
        echo "PASS ${where} (type-checked)"
        PASS=$((PASS + 1))
        continue
    fi

    if [ "${DOCTEST_BUILD_ONLY:-0}" = 1 ]; then
        echo "PASS ${where} (built)"
        PASS=$((PASS + 1))
        continue
    fi

    stdout_path="${WORK}/blocks/block_${i}.stdout"
    stderr_path="${WORK}/blocks/block_${i}.stderr"
    set +e
    (cd "${WORK}/blocks" && run_with_timeout "${DOCTEST_TIMEOUT}" "${bin_path}" > "${stdout_path}" 2> "${stderr_path}" < /dev/null)
    run_rc=$?
    set -e
    if [ "${mode}" = "stop" ]; then
        if [ "${run_rc}" -ne 0 ] && [ "${run_rc}" -ne 124 ] && grep -Fq -- "${arg}" "${stderr_path}"; then
            echo "PASS ${where} (stops with: ${arg})"
            PASS=$((PASS + 1))
        else
            echo "FAIL ${where}: expected the program to stop with: ${arg}"
            echo "--- source ---"; cat "${src_path}"
            echo "--- exit ${run_rc}, stderr ---"; cat "${stderr_path}"
            echo "--- end of failure ${where} ---"
            FAIL=$((FAIL + 1))
        fi
        continue
    fi
    if [ "${run_rc}" -ne 0 ]; then
        if [ "${run_rc}" -eq 124 ]; then
            echo "FAIL ${where}: program timed out after ${DOCTEST_TIMEOUT}s"
        else
            echo "FAIL ${where}: program exited with ${run_rc}"
        fi
        echo "--- source ---"; cat "${src_path}"
        echo "--- stdout ---"; cat "${stdout_path}"
        echo "--- stderr ---"; cat "${stderr_path}"
        echo "--- end of failure ${where} ---"
        FAIL=$((FAIL + 1))
        continue
    fi

    if [ -f "${out_path}" ]; then
        if cmp -s "${stdout_path}" "${out_path}"; then
            echo "PASS ${where} (output matches)"
            PASS=$((PASS + 1))
        else
            echo "FAIL ${where}: stdout differs from the output block"
            echo "--- source ---"; cat "${src_path}"
            echo "--- expected ---"; cat "${out_path}"
            echo "--- actual ---"; cat "${stdout_path}"
            echo "--- diff ---"; diff "${out_path}" "${stdout_path}" || true
            echo "--- end of failure ${where} ---"
            FAIL=$((FAIL + 1))
        fi
    else
        echo "PASS ${where}"
        PASS=$((PASS + 1))
    fi
done

echo ""
echo "Results: total=${TOTAL} pass=${PASS} skip=${SKIP} fail=${FAIL}"

if [ "${FAIL}" -gt 0 ]; then
    exit 1
fi

echo "test_doc_examples OK"
