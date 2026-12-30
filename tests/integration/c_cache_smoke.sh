#!/usr/bin/env bash
# The C object cache of native builds (src/cli/cc_cache.h), through the
# real CLI: a second build reuses every object; --release, whose C flags are
# those of a default build, reuses them too; --debug and IRON_CFLAGS key
# their own entries; a changed runtime source or header is
# recompiled; IRON_NO_C_CACHE=1 and --no-c-cache compile everything from
# source and leave the cache alone; an unusable cache directory falls back
# to compiling; parallel builds on a cold cache all succeed. Every build
# must print the same program output.
#
# Usage: c_cache_smoke.sh IRONC_BIN SOURCE_DIR
set -euo pipefail
IRONC="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
SRC_DIR="$(cd "$2" && pwd)"
SANDBOX="$(mktemp -d)"
trap 'rm -rf "${SANDBOX}"' EXIT
cd "${SANDBOX}"
export IRON_CACHE_DIR="${SANDBOX}/cache"
unset IRON_NO_C_CACHE IRON_CFLAGS IRON_CC_FLAGS IRON_C_UNITS

cat > hello.iron <<'IRON'
func main() {
    val xs = [3, 1, 2]
    var total = 0
    for x in xs {
        total += x
    }
    println("hello {total}")
}
IRON
WANT="hello 6"

fail() { echo "FAIL: $*" >&2; exit 1; }

(
    # A commit that leaves the C and its inputs unchanged must leave the
    # object key unchanged too. Compile the cache twice under different Iron
    # version stamps, comparing the code before assembly and linking.
    cc="$("$IRONC" toolchain path)/bin/clang"
    if [[ "$(uname -s)" == Darwin && -z ${SDKROOT:-} ]]; then
        SDKROOT=$(xcrun --show-sdk-path)
        export SDKROOT
    fi
    for stamp in aaaaaaaa bbbbbbbb; do
        "$cc" -std=gnu17 -I"$SRC_DIR/src" -S -emit-llvm \
            "-DIRON_VERSION_STRING=\"10.0.0-alpha.dev.1+g$stamp\"" \
            "$SRC_DIR/src/cli/cc_cache.c" -o "cache-$stamp.ll"
    done
    cmp -s cache-aaaaaaaa.ll cache-bbbbbbbb.ll || fail "the C object cache depends on the Iron version stamp"
)

# build <label> [env...] -- [ironc build flags...]: builds hello, checks the
# output, and leaves the cache note ("<reused> <compiled>", or "none") in NOTE.
build() {
    local label=$1; shift
    local envs=()
    while [ "$1" != "--" ]; do envs+=("$1"); shift; done
    shift
    rm -f hello
    if ! env ${envs[@]+"${envs[@]}"} "${IRONC}" build --verbose "$@" hello.iron \
            >"${SANDBOX}/out.log" 2>"${SANDBOX}/err.log"; then
        cat "${SANDBOX}/err.log" >&2
        fail "${label}: build failed"
    fi
    [ "$(./hello)" = "${WANT}" ] || fail "${label}: wrong output: $(./hello)"
    NOTE=$(sed -nE 's/^note: C object cache: ([0-9]+) reused, ([0-9]+) compiled.*/\1 \2/p' "${SANDBOX}/err.log")
    [ -n "${NOTE}" ] || NOTE=none
    echo "${label}: ${NOTE}"
}
dirs() { find "${IRON_CACHE_DIR}/c" -mindepth 1 -maxdepth 1 -type d | wc -l | tr -d ' '; }

build cold --
read -r reused units <<< "${NOTE}"
[ "${reused}" = 0 ] && [ "${units}" -gt 10 ] || fail "cold build should compile every source: ${NOTE}"
build warm --
[ "${NOTE}" = "${units} 0" ] || fail "warm build should reuse all ${units} objects: ${NOTE}"
[ "$(dirs)" = 1 ] || fail "expected one cache directory, found $(dirs)"

build release -- --release
[ "${NOTE}" = "${units} 0" ] || fail "--release should reuse the default objects: ${NOTE}"
# --debug compiles the program in the link command; the rest is cached.
build debug -- --debug
[ "${NOTE}" = "0 $((units - 1))" ] || fail "--debug must not reuse default objects: ${NOTE}"
build debug-warm -- --debug
[ "${NOTE}" = "$((units - 1)) 0" ] || fail "--debug warm: ${NOTE}"
build cflags IRON_CFLAGS=-DIRON_C_CACHE_SMOKE=1 --
[ "${NOTE}" = "0 ${units}" ] || fail "IRON_CFLAGS must key its own objects: ${NOTE}"
[ "$(dirs)" = 3 ] || fail "expected three cache directories, found $(dirs)"

# Opting out: nothing read or written.
before=$(find "${IRON_CACHE_DIR}" -type f | wc -l)
build env-off IRON_NO_C_CACHE=1 --
[ "${NOTE}" = none ] || fail "IRON_NO_C_CACHE=1 still used the cache: ${NOTE}"
build flag-off -- --no-c-cache
[ "${NOTE}" = none ] || fail "--no-c-cache still used the cache: ${NOTE}"
[ "$(find "${IRON_CACHE_DIR}" -type f | wc -l)" = "${before}" ] || fail "an uncached build wrote to the cache"

# A cache directory that cannot be created: compile from source.
touch "${SANDBOX}/not-a-dir"
build unusable IRON_CACHE_DIR="${SANDBOX}/not-a-dir/cache" --
[ "${NOTE}" = none ] || fail "unusable cache directory: ${NOTE}"
grep -q "C object cache unavailable" "${SANDBOX}/err.log" || fail "no note about the unusable cache"

# A changed runtime source or header is recompiled. A copy of the library
# directory keys its own entries (its paths are in the flags). An object is
# not kept when a file it reads changed less than a clock tick before its
# compilation began (iron_cc_unchanged_since), so an edit is given a moment.
mkdir lib
cp -R "${SRC_DIR}/src/." lib/
sleep 0.2
build lib-cold IRON_LIB_DIR="${SANDBOX}/lib" --
[ "${NOTE}" = "0 ${units}" ] || fail "library copy cold: ${NOTE}"
build lib-warm IRON_LIB_DIR="${SANDBOX}/lib" --
[ "${NOTE}" = "${units} 0" ] || fail "library copy warm: ${NOTE}"
echo "/* changed */" >> lib/runtime/iron_fmt.c
sleep 0.2
build source-changed IRON_LIB_DIR="${SANDBOX}/lib" --
[ "${NOTE}" = "$((units - 1)) 1" ] || fail "a changed runtime source should recompile only itself: ${NOTE}"
echo "/* changed */" >> lib/runtime/iron_runtime.h
sleep 0.2
build header-changed IRON_LIB_DIR="${SANDBOX}/lib" --
read -r reused compiled <<< "${NOTE}"
[ "${compiled}" -gt 1 ] && [ "$((reused + compiled))" = "${units}" ] || fail "a changed header should recompile its includers: ${NOTE}"
build header-warm IRON_LIB_DIR="${SANDBOX}/lib" --
[ "${NOTE}" = "${units} 0" ] || fail "after the header change: ${NOTE}"

# Parallel builds on a cold cache.
export IRON_CACHE_DIR="${SANDBOX}/cache-parallel"
pids=()
for i in 1 2 3 4 5 6; do
    mkdir "p$i"
    (cd "p$i" && "${IRONC}" build ../hello.iron >/dev/null 2>"err.log" && [ "$(./hello)" = "${WANT}" ]) & pids+=($!)
done
for i in "${!pids[@]}"; do
    wait "${pids[$i]}" || { cat "p$((i + 1))/err.log" >&2; fail "parallel build $((i + 1))"; }
done
# Same source path as the parallel builds: the generated C names it.
(cd p1 && "${IRONC}" build --verbose ../hello.iron >/dev/null 2>err.log)
NOTE=$(sed -nE 's/^note: C object cache: ([0-9]+) reused, ([0-9]+) compiled.*/\1 \2/p' p1/err.log)
echo "parallel-warm: ${NOTE}"
[ "${NOTE}" = "${units} 0" ] || fail "after parallel builds: ${NOTE}"
[ -z "$(find "${IRON_CACHE_DIR}" -name 'tmp-*')" ] || fail "temporary files left in the cache"

echo "c_cache_smoke OK"
