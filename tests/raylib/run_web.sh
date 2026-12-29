#!/usr/bin/env bash
# run_web.sh IRONC LIBRARY_DIR [FILTER]: what --target=web makes of a frame loop.
#
# A web build ends in a page, and what can go wrong in the compiler's part of
# it (#3161) is the split of `main` into the function that runs once and the
# one the browser calls for each frame. Here the C file of the web build is
# compiled for this machine, against the headless raylib of the unit tests
# (LIBRARY_DIR: libraylib_headless.a and the runtime) and a stand-in for the
# browser's loop that calls the frame function after `main` has returned.
# Each program of web/ has to print what its `.expected` says, and so does the
# C file of the native build, compiled the same way. Each program of web/bad/
# has to be refused with the texts of its `-- error:` lines.
#
# UPDATE_EXPECTED=1 writes the expected files from the native build.
# IRON_WEB_FLAGS: more flags for the web build; IRON_WEB_CFLAGS: for the C compiler.
set -uo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "${HERE}/../.." && pwd)"
IRONC="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
LIBS="$(cd "$2" && pwd)"
FILTER="${3:-}"
CC="${CC:-cc}"

# shellcheck source=tests/support/borrow_mode.sh
. "${ROOT}/tests/support/borrow_mode.sh"

WORK="$(mktemp -d -t iron-raylib-web-XXXXXX)"
trap 'rm -rf "${WORK}"' EXIT
export IRON_RAYLIB_EXIT_AFTER_FRAMES=5
PASS=0; FAIL=0

fail() {  # fail NAME WHAT [LOG]
    echo "FAIL $1: $2"
    if [ -n "${3:-}" ]; then sed 's/^/    /' "$3" | head -40; fi
    FAIL=$((FAIL + 1))
}

web_build() {  # web_build SOURCE_NAME C_FILE
    PATH="${HERE}/web/standin:${PATH}" IRON_WEB_C="$2" "${IRONC}" build --target=web ${BORROW_FLAG} ${IRON_WEB_FLAGS:-} "$1"
}

run_c() {  # run_c C_FILE OUTPUT -> compiled for this machine and run
    ${CC} -std=gnu17 -O1 -w ${IRON_WEB_CFLAGS:-} -I"${HERE}/web/standin" -I"${ROOT}/src" -I"${ROOT}/src/vendor" \
        -I"${ROOT}/src/stdlib" -I"${ROOT}/src/vendor/raylib" -o "$1.bin" "$1" -Wl,--gc-sections \
        -Wl,--start-group "${LIBS}/libraylib_headless.a" "${LIBS}/libiron_stdlib.a" "${LIBS}/libiron_runtime.a" \
        -Wl,--end-group -lm -lpthread -ldl >"$1.log" 2>&1 || return 1
    timeout 900 "./$1.bin" >"$2.all" 2>"$1.log" || return 1
    grep -v -E '^(INFO|WARNING|DEBUG|TRACE): |^    > ' "$2.all" > "$2" || true
}

for src in "${HERE}"/web/*.iron; do
    name="$(basename "${src}" .iron)"
    case "${name}" in *"${FILTER}"*) ;; *) continue ;; esac
    BORROW_FLAG="$(borrow_flag "${src}")"
    dir="${WORK}/${name}"; mkdir -p "${dir}"; cp "${src}" "${dir}/"
    cd "${dir}" || exit 1
    if ! "${IRONC}" build --emit-c ${BORROW_FLAG} "${name}.iron" >build.log 2>&1; then
        fail "${name}" "does not build" build.log; continue
    fi
    if ! web_build "${name}.iron" "${dir}/web.c" >web.log 2>&1 || [ ! -s web.c ]; then
        fail "${name}" "does not build with --target=web" web.log; continue
    fi
    cp ".iron-build/${name}.c" native.c
    if ! run_c native.c native.out; then fail "${name}" "the native build does not run" native.c.log; continue; fi
    if ! run_c web.c web.out; then fail "${name}" "the web build does not run" web.c.log; continue; fi
    if [ "${UPDATE_EXPECTED:-0}" = "1" ]; then cp native.out "${src%.iron}.expected"; fi
    if ! diff -u "${src%.iron}.expected" native.out >native.diff 2>&1; then
        fail "${name}" "the native build prints something else" native.diff; continue
    fi
    if ! diff -u "${src%.iron}.expected" web.out >web.diff 2>&1; then
        fail "${name}" "the web build prints something else" web.diff; continue
    fi
    echo "PASS ${name}"
    PASS=$((PASS + 1))
done

BORROW_FLAG=""
for src in "${HERE}"/web/bad/*.iron; do
    name="$(basename "${src}" .iron)"
    case "${name}" in *"${FILTER}"*) ;; *) continue ;; esac
    dir="${WORK}/${name}"; mkdir -p "${dir}"; cp "${src}" "${dir}/"
    cd "${dir}" || exit 1
    if ! "${IRONC}" check "${name}.iron" >check.log 2>&1; then
        fail "${name}" "is wrong without --target=web too" check.log; continue
    fi
    if web_build "${name}.iron" "${dir}/web.c" >web.log 2>&1; then
        fail "${name}" "is accepted"; continue
    fi
    missing=""
    while IFS= read -r text; do
        grep -q -F -- "${text}" web.log || missing="${text}"
    done <<< "$(sed -n 's/^-- error: //p' "${src}")"
    if [ -n "${missing}" ]; then fail "${name}" "the error does not say: ${missing}" web.log; continue; fi
    echo "PASS ${name}"
    PASS=$((PASS + 1))
done

echo "raylib web: ${PASS} passed, ${FAIL} failed"
[ "${FAIL}" = "0" ] && [ "${PASS}" != "0" ]
