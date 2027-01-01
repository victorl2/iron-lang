#!/usr/bin/env bash
# Run the raylib binding's tests: programs that are built, run and compared
# with their expected output, where the rest of the suite only compiles
# programs that import raylib.
#
#   run.sh IRONC nowindow   tests/raylib/nowindow/*.iron: parts of the binding
#                           that need no window (math, colours, images, text
#                           helpers, calls made before a window exists).
#   run.sh IRONC window     tests/raylib/window/*.iron under a headless X
#                           display (Xvfb) with software OpenGL (llvmpipe):
#                           window, input, drawing, text, textures, shaders,
#                           timing, resource lifetimes.
#   run.sh IRONC examples   every example listed in tests/raylib/examples.txt,
#                           run for one frame under the same display (or
#                           for the frames a line gives, with the input it
#                           gives); its
#                           screenshot is compared with the stored
#                           docs/site/public/raylib/examples/screenshots/
#                           <name>.png, the picture the guide shows.
#
# A test is `<name>.iron` with `<name>.expected` beside it (standard output;
# raylib's own log lines are dropped before the comparison). Lines of the
# form `-- key: value` in the first comment block of a test set:
#   -- requires-file: PATH   skip the test when PATH does not exist
#   -- inject: ACTION...     run tests/raylib/xinject with these actions
#                            while the program runs (keyboard, mouse). Its
#                            standard input ends when xinject finishes.
#   -- exit: N               the exit status the program must end with
#   -- stderr: TEXT          text the program's standard error must contain
#   -- memory: N             run with N KB of address space and no more, on
#                            Linux (skipped elsewhere)
#   -- audio: null           play to a device that discards the sound
#                            (IRON_RAYLIB_AUDIO=null), so that the test runs
#                            on a machine without a sound card
#   -- cases: A B C ...      run the program once per word, with
#                            IRON_RAYLIB_CASE set to it; the expected file is
#                            then the transcript of all runs: `== A`, the
#                            output, the `iron: ...` line of a panic if any,
#                            and `exit N`
#
# The C prototypes the compiler emitted for each program built here are also
# compared with src/stdlib/iron_raylib.h (check_shim_abi.py --emitted).
#
# UPDATE_SCREENSHOTS=1 rewrites the stored screenshots, and
# UPDATE_EXPECTED=1 the .expected files, from the current run.
# A third argument restricts the run to tests whose name contains it.
# Exit status: 0 passed, 1 failed, 77 skipped (no Xvfb).
set -uo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "${HERE}/../.." && pwd)"
IRONC="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
# shellcheck source=tests/support/borrow_mode.sh
. "$(dirname "$0")/../support/borrow_mode.sh"
MODE="${2:?mode: nowindow, window or examples}"
FILTER="${3:-}"
SHOTS="${ROOT}/docs/site/public/raylib/examples/screenshots"
# -noreset: without it the server starts over when its last client leaves and
# signals xvfb-run a second time. On a busy machine the signal arrives while
# xvfb-run cleans up, and xvfb-run then exits with 5 instead of the program's
# status (7 of 16 runs of a program that panics, with 16 busy loops on 4
# processors; 0 of 32 with -noreset, #1825). A program that closes its window
# and opens another is such a last client too: the second window found no
# server in 286 of 300 runs without it (#2055).
SCREEN="-screen 0 1280x800x24 -noreset"
# Ends a program that hangs (exit status 124). The longest takes about
# 15 s on an idle machine; a busy one must not fail the test (#1825).
TIMEOUT_S=900

WORK="$(mktemp -d -t iron-raylib-XXXXXX)"
trap 'rm -rf "${WORK}"' EXIT
# Where a test program writes its files.
export IRON_RAYLIB_WORK="${WORK}"
# Where it keeps the number of frames it has drawn, for xinject's by-frames.
export IRON_RAYLIB_FRAME_COUNT="${WORK}/frame-count"
PASS=0; FAIL=0; SKIP=0

hung_note() {  # what exit status 124 of `timeout` means
    if [ "$1" = "124" ]; then echo " (hung: ended after ${TIMEOUT_S} s)"; fi
}

need_display() {
    if ! command -v xvfb-run >/dev/null 2>&1 || ! command -v Xvfb >/dev/null 2>&1; then
        echo "SKIP: Xvfb is not installed (apt-get install xvfb libgl1-mesa-dri)"
        exit 77
    fi
    # One frame of nothing: a display without a usable OpenGL is a skip too.
    export LIBGL_ALWAYS_SOFTWARE=1
    # Mesa draws in the calling thread. Its worker threads hold memory by
    # how they are scheduled, and resource_lifetimes read that as a leak in
    # 6 of 16 runs on a machine with a load of 65 (0 of 16 without them).
    export LP_NUM_THREADS=0
}

directive() {  # directive FILE KEY -> value(s), one per line
    sed -n "s/^-- $2: //p" "$1"
}

build() {  # build SOURCE NAME [FLAG] -> ${WORK}/NAME/NAME, prototypes checked
    local src="$1" name="$2" dir="${WORK}/$2" flag="${3:-}" borrow
    borrow="$(borrow_flag "${src}")"
    mkdir -p "${dir}"
    cp "${src}" "${dir}/${name}.iron"
    if ! (cd "${dir}" && "${IRONC}" build ${borrow} ${flag} "${name}.iron" >build.log 2>&1); then
        echo "FAIL ${name}: does not build"
        sed 's/^/    /' "${dir}/build.log" | head -40
        return 1
    fi
    if ! (cd "${dir}" && "${IRONC}" build ${borrow} --emit-c "${name}.iron" >emit.log 2>&1 &&
          python3 "${HERE}/check_shim_abi.py" "${ROOT}" --emitted ".iron-build/${name}.c" >abi.log 2>&1); then
        echo "FAIL ${name}: the compiler and iron_raylib.h disagree on a shim"
        sed 's/^/    /' "${dir}/abi.log" "${dir}/emit.log" | head -20
        return 1
    fi
    return 0
}

compare_output() {  # compare_output NAME EXPECTED ACTUAL
    local name="$1" expected="$2" actual="$3"
    grep -v -E '^(INFO|WARNING|DEBUG|TRACE): |^    > ' "${actual}" > "${actual}.clean" || true
    if [ "${UPDATE_EXPECTED:-0}" = "1" ]; then
        cp "${actual}.clean" "${expected}"
    fi
    if ! diff -u "${expected}" "${actual}.clean" > "${actual}.diff" 2>&1; then
        echo "FAIL ${name}: output differs from $(basename "${expected}")"
        sed 's/^/    /' "${actual}.diff" | head -60
        return 1
    fi
    return 0
}

run_program() {  # run_program MODE SRC
    local mode="$1" src="$2"
    local name; name="$(basename "${src}" .iron)"
    local expected="${src%.iron}.expected"
    local need; need="$(directive "${src}" requires-file)"
    if [ -n "${need}" ] && [ ! -e "${need}" ]; then
        echo "SKIP ${name}: ${need} is not on this machine"
        SKIP=$((SKIP + 1)); return
    fi
    local memory; memory="$(directive "${src}" memory)"
    if [ -n "${memory}" ] && [ "$(uname -s)" != "Linux" ]; then
        echo "SKIP ${name}: only Linux limits the address space"
        SKIP=$((SKIP + 1)); return
    fi
    unset IRON_RAYLIB_AUDIO
    if [ "$(directive "${src}" audio)" = "null" ]; then
        export IRON_RAYLIB_AUDIO=null
    fi
    if ! build "${src}" "${name}"; then FAIL=$((FAIL + 1)); return; fi
    local bin="${WORK}/${name}/${name}" out="${WORK}/${name}/stdout" err="${WORK}/${name}/stderr"
    local want_exit; want_exit="$(directive "${src}" exit)"; want_exit="${want_exit:-0}"
    local inject; inject="$(directive "${src}" inject | tr '\n' ' ')"
    local status=0
    local cases; cases="$(directive "${src}" cases | tr '\n' ' ')"
    if [ -n "${cases}" ]; then
        local c
        : > "${out}"
        for c in ${cases}; do
            status=0
            if [ "${mode}" = "window" ]; then
                # Some versions of xvfb-run send the program's standard error
                # to its standard output and some do not: here it always goes.
                : > "${err}.case"
                (cd "${ROOT}" && IRON_RAYLIB_CASE="${c}" timeout "${TIMEOUT_S}" xvfb-run -a -s "${SCREEN}" \
                    "${bin}" >"${out}.case" 2>&1) 2>/dev/null || status=$?
            else
                (cd "${ROOT}" && IRON_RAYLIB_CASE="${c}" env -u DISPLAY -u WAYLAND_DISPLAY \
                    timeout "${TIMEOUT_S}" "${bin}" >"${out}.case" 2>"${err}.case") 2>/dev/null || status=$?
            fi
            {
                echo "== ${c}"
                # The hint of a panic and the shell's note about the abort are
                # not part of the transcript.
                grep -v -E '^(INFO|WARNING|DEBUG|TRACE): |^    > |^  hint: |^Aborted|^ALSA lib ' "${out}.case" || true
                grep -E '^iron: ' "${err}.case" || true
                echo "exit ${status}"
            } >> "${out}"
        done
        if ! compare_output "${name}" "${expected}" "${out}"; then FAIL=$((FAIL + 1)); return; fi
        echo "PASS ${name} ($(echo ${cases} | wc -w) cases)"
        PASS=$((PASS + 1))
        return
    fi
    if [ "${mode}" = "window" ]; then
        if [ -n "${inject}" ]; then
            cat > "${WORK}/${name}/with_input.sh" <<EOF
#!/bin/sh
"${WORK}/xinject" ${inject} | "\$@"
EOF
            chmod +x "${WORK}/${name}/with_input.sh"
            rm -f "${IRON_RAYLIB_FRAME_COUNT}"
            (cd "${ROOT}" && IRON_RAYLIB_EXIT_AFTER_FRAMES=3000 timeout "${TIMEOUT_S}" \
                xvfb-run -a -s "${SCREEN}" "${WORK}/${name}/with_input.sh" "${bin}" >"${out}" 2>"${err}") || status=$?
        else
            (cd "${ROOT}" && timeout "${TIMEOUT_S}" xvfb-run -a -s "${SCREEN}" "${bin}" >"${out}" 2>"${err}") || status=$?
        fi
    else
        (cd "${ROOT}" && { [ -z "${memory}" ] || ulimit -v "${memory}"; } && env -u DISPLAY -u WAYLAND_DISPLAY \
            timeout "${TIMEOUT_S}" "${bin}" >"${out}" 2>"${err}") 2>/dev/null || status=$?
    fi
    if [ "${status}" != "${want_exit}" ]; then
        echo "FAIL ${name}: exit status ${status}, expected ${want_exit}$(hung_note "${status}")"
        tail -15 "${out}" "${err}" | sed 's/^/    /'
        FAIL=$((FAIL + 1)); return
    fi
    local text
    while IFS= read -r text; do
        [ -z "${text}" ] && continue
        if ! grep -q -F -- "${text}" "${err}"; then
            echo "FAIL ${name}: standard error does not contain: ${text}"
            tail -15 "${err}" | sed 's/^/    /'
            FAIL=$((FAIL + 1)); return
        fi
    done <<< "$(directive "${src}" stderr)"
    if ! compare_output "${name}" "${expected}" "${out}"; then FAIL=$((FAIL + 1)); return; fi
    echo "PASS ${name}"
    PASS=$((PASS + 1))
}

run_example() {  # run_example EXAMPLE [PICTURE FRAMES ACTION...]
    local example="$1" src="${ROOT}/examples/$1/$1.iron"
    local name="${2:-$1}" frames="${3:-1}"
    local inject=""
    if [ "$#" -gt 3 ]; then shift 3; inject="$*"; fi
    local stored="${SHOTS}/${name}.png" shot="${WORK}/${name}.png"
    if [ ! -x "${WORK}/${example}/${example}" ]; then
        # An example is what people copy: it builds without a warning (#2120).
        if ! build "${src}" "${example}" --warnings-as-errors; then FAIL=$((FAIL + 1)); return; fi
    fi
    local status=0 runner="${WORK}/${example}/${example}"
    if [ -n "${inject}" ]; then
        cat > "${WORK}/${example}/with_input.sh" <<EOF
#!/bin/sh
"${WORK}/xinject" ${inject} | "\$@"
EOF
        chmod +x "${WORK}/${example}/with_input.sh"
        rm -f "${IRON_RAYLIB_FRAME_COUNT}"   # the frames of the program before
        runner="${WORK}/${example}/with_input.sh ${WORK}/${example}/${example}"
    fi
    (cd "${ROOT}" && IRON_RAYLIB_EXIT_AFTER_FRAMES="${frames}" IRON_RAYLIB_SCREENSHOT="${shot}" timeout "${TIMEOUT_S}" \
        xvfb-run -a -s "${SCREEN}" ${runner} >"${WORK}/${example}/stdout" 2>"${WORK}/${example}/stderr") || status=$?
    # What xinject could not send makes a picture of something else.
    if grep -h '^xinject: ' "${WORK}/${example}/stdout" "${WORK}/${example}/stderr"; then status=1; fi
    if [ "${status}" != "0" ] || [ ! -s "${shot}" ]; then
        echo "FAIL ${name}: exit status ${status}$(hung_note "${status}"), screenshot $([ -s "${shot}" ] && echo written || echo missing)"
        tail -15 "${WORK}/${example}/stdout" "${WORK}/${example}/stderr" | sed 's/^/    /'
        FAIL=$((FAIL + 1)); return
    fi
    if [ "${UPDATE_SCREENSHOTS:-0}" = "1" ]; then cp "${shot}" "${stored}"; fi
    if [ ! -f "${stored}" ]; then
        echo "FAIL ${name}: no stored screenshot (run with UPDATE_SCREENSHOTS=1 and look at the picture)"
        FAIL=$((FAIL + 1)); return
    fi
    local verdict
    if ! verdict="$(python3 "${HERE}/png_compare.py" "${stored}" "${shot}")"; then
        local kept="${IRON_RAYLIB_FAILED_DIR:-${TMPDIR:-/tmp}/iron-raylib-failed}"
        mkdir -p "${kept}" && cp "${shot}" "${kept}/${name}.png"
        echo "FAIL ${name}: ${verdict} (the new picture is ${kept}/${name}.png)"
        FAIL=$((FAIL + 1)); return
    fi
    echo "PASS ${name}: ${verdict}"
    PASS=$((PASS + 1))
}

build_xinject() {
    if ! ${CC:-cc} -O1 -o "${WORK}/xinject" "${HERE}/xinject.c" -lX11 >"${WORK}/xinject.log" 2>&1; then
        echo "FAIL xinject: does not build"; sed 's/^/    /' "${WORK}/xinject.log" | head -20
        FAIL=$((FAIL + 1))
    fi
}

case "${MODE}" in
    nowindow)
        for src in "${HERE}"/nowindow/*.iron; do
            case "$(basename "${src}")" in *"${FILTER}"*) run_program nowindow "${src}";; esac
        done ;;
    window)
        need_display
        build_xinject
        for src in "${HERE}"/window/*.iron; do
            case "$(basename "${src}")" in *"${FILTER}"*) run_program window "${src}";; esac
        done ;;
    examples)
        need_display
        build_xinject
        while read -r name rest; do
            case "${name}" in ''|'#'*) continue;; esac
            # shellcheck disable=SC2086
            case "${name} ${rest}" in *"${FILTER}"*) run_example "${name}" ${rest};; esac
        done < "${HERE}/examples.txt"
        # An example that imports raylib and is not listed is not covered.
        for src in "${ROOT}"/examples/*/*.iron; do
            name="$(basename "${src}" .iron)"
            if grep -q '^import raylib' "${src}" && ! grep -q -E "^${name}( |\$)" "${HERE}/examples.txt"; then
                echo "FAIL ${name}: imports raylib and is not listed in tests/raylib/examples.txt"
                FAIL=$((FAIL + 1))
            fi
        done ;;
    *) echo "unknown mode ${MODE}"; exit 2 ;;
esac

echo "raylib ${MODE}: ${PASS} passed, ${FAIL} failed, ${SKIP} skipped"
if [ "${FAIL}" -ne 0 ]; then exit 1; fi
if [ "${PASS}" -eq 0 ]; then echo "nothing ran"; exit 1; fi
echo "raylib ${MODE} OK"
