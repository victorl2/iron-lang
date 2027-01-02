#!/usr/bin/env bash
# stress.iron under a sanitizer: tasks free the boxes other tasks have pinned
# places in, at any moment of the checks that read the pins (#4373).
#   stress.sh IRONC address|thread [PROGRAM WHAT_IT_PRINTS]
set -u
ironc="$1" kind="$2"
here="$(cd "$(dirname "$0")" && pwd)"
work="$(mktemp -d)"
trap 'rm -rf "${work}"' EXIT
cp "${3:-${here}/stress.iron}" "${work}/stress.iron"
cd "${work}" || exit 1
printf 'func main() { println("hello") }\n' > hello.iron
if ! IRON_CFLAGS="-fsanitize=${kind} -g -O1" "${ironc}" build hello.iron -o hello > build.log 2>&1 ||
   [ "$(./hello 2>> build.log)" != "hello" ]; then
    echo "stress SKIP: no program with the ${kind} sanitizer runs here"
    exit 0
fi
if ! IRON_CFLAGS="-fsanitize=${kind} -g -O1" "${ironc}" build --borrow-check=off stress.iron -o stress > build.log 2>&1; then
    cat build.log
    echo "FAIL the program does not build"
    exit 1
fi
want="${4:-1125254 1125254 159995}"
for run in 1 2 3; do
    got="$(ASAN_OPTIONS=detect_leaks=0 ./stress 2> err.log)"
    rc=$?
    if [ "${rc}" -ne 0 ] || [ "${got}" != "${want}" ]; then
        head -60 err.log
        echo "FAIL run ${run}: exit code ${rc}, printed '${got}', wanted '${want}'"
        exit 1
    fi
done
echo "stress OK (${kind})"
