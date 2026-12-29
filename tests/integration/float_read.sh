#!/usr/bin/env bash
# float_read.sh: String.to_float and to_float_or, which are written in Iron
# (stdlib/float_text.iron, #3395).
#
#   reference.iron   the bits of each number against correctly rounded ones
#                    (gen_cases.py, a fixed seed): every length on both sides
#                    of the point, any exponent, Floats with their shortest
#                    and with more digits, and the middle of two Floats and
#                    its neighbours, in a debug and in a --release build
#   forms.iron       the form of a number, the reason and the position when a
#                    text has none, the ends of the range (forms.expected)
#
#   and what the prelude of a program that reads no Float holds.
#
# The programs are checked with the borrow checker on and strict; the debug
# builds also run under valgrind when it is installed.
#
# Usage: float_read.sh IRONC_BIN REPO_ROOT [SEED [COUNT]]
set -euo pipefail

IRONC="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
ROOT="$(cd "$2" && pwd)"
SEED="${3:-3395}"
COUNT="${4:-20000}"
SRC="${ROOT}/tests/integration/float_read"
WORK="$(mktemp -d -t iron-float-read-XXXXXX)"
trap 'rm -rf "${WORK}"' EXIT
cd "${WORK}"
ulimit -c 0

fail=0
note() { echo "FAIL: $*"; fail=1; }

python3 "${SRC}/gen_cases.py" "${SEED}" "${COUNT}" > cases.txt
awk 'NR % 40 == 0' cases.txt > cases_short.txt

for name in reference forms; do
    for mode in on strict; do
        if ! "${IRONC}" check "--borrow-check=${mode}" "${SRC}/${name}.iron" > check.log 2>&1 || [ -s check.log ]; then
            note "${name}: --borrow-check=${mode} reports"; head -20 check.log
        fi
    done
    for build in debug release; do
        flag=""; if [ "${build}" = "release" ]; then flag="--release"; fi
        if ! "${IRONC}" build ${flag} "${SRC}/${name}.iron" -o "${WORK}/${name}_${build}" > build.log 2>&1; then
            note "${name}: ${build} build"; head -20 build.log; continue
        fi
        if [ "${name}" = "reference" ]; then
            "./${name}_${build}" cases.txt > out.txt 2>&1 || note "${name}: ${build} run"
            if ! tail -1 out.txt | grep -qE '^[0-9]{6,} cases, 0 failed$'; then
                note "${name}: ${build}"; tail -25 out.txt
            fi
        else
            "./${name}_${build}" > out.txt 2>&1 || note "${name}: ${build} run"
            diff "${SRC}/${name}.expected" out.txt || note "${name}: ${build} output"
        fi
    done
done

if command -v valgrind > /dev/null && [ -x ./reference_debug ] && [ -x ./forms_debug ]; then
    for run in "./reference_debug cases_short.txt" "./forms_debug"; do
        valgrind --error-exitcode=9 --leak-check=full --errors-for-leak-kinds=definite ${run} > vg.log 2>&1 ||
            { note "valgrind: ${run}"; tail -30 vg.log; }
    done
fi

# The parser and its table are in the prelude of a program that reads a Float
# and in no other, one that declares a to_float of its own included (they
# would double what checking an empty program costs): their names are private
# in the first and unknown in the second. The two methods are known in both,
# so a misspelled name still gets its hint.
printf 'object P {\n    val a: Int\n    readonly func to_float() -> Int { return self.a }\n}\nfunc main() {\n    val a = __float_nearest\n    val b = __FLOAT_POW5\n}\n' > without.iron
printf 'func main() {\n    val a = __float_nearest\n    val b = __FLOAT_POW5\n    val x = "1.5"\n        . to_float_or(0.0)\n    println("{x}")\n}\n' > with.iron
"${IRONC}" check without.iron > without.log 2>&1 || true
"${IRONC}" check with.iron > with.log 2>&1 || true
if [ "$(grep -c '^error\[E0200\]' without.log)" != "2" ] || [ "$(grep -c '^error\[E0320\]' with.log)" != "2" ]; then
    note "the prelude of a program that reads no Float, or of one that does"; cat without.log with.log
fi
printf 'func main() {\n    println("{"1.5".to_floot()}")\n}\n' > hint.iron
"${IRONC}" check hint.iron > hint.log 2>&1 || true
grep -q "did you mean 'to_float'" hint.log || { note "no hint for a misspelled to_float"; cat hint.log; }

[ "${fail}" -eq 0 ] || exit 1
echo "float_read OK"
