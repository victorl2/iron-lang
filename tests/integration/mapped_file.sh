#!/usr/bin/env bash
# MappedFile (#3610): the bytes of a file read where the system keeps them.
#
# Each program of mapped_file/ gives the same in every mode of the checker,
# with the sanitizers and under valgrind; a file that is cut while it is
# mapped stops the program with its name; the handler that does so leaves
# every other SIGBUS to who had it before; and a view cannot outlive the
# mapping (mapped_file/refused, in every mode).
# Usage: mapped_file.sh IRONC_BIN SOURCE_DIR
set -uo pipefail
IRONC="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
HERE="$(cd "$2" && pwd)/tests/integration/mapped_file"
work="$(mktemp -d)"
trap 'rm -rf "${work}"' EXIT
ulimit -c 0
cd "${work}" || exit 1
fail() { echo "FAIL: $*"; exit 1; }
runs=0

build() { "${IRONC}" build "$@" > build.log 2>&1 || { cat build.log; fail "building $*"; }; }

# What `$3...` prints and its status, against the file $1; $2 is its name.
expect() {
    local want="$1" name="$2"
    shift 2
    "$@" > out 2>&1
    echo "status $?" >> out
    # (valgrind and the sanitizers write lines of their own)
    grep -v '^==' out > said
    printf '%s\n' "${want}" > want
    diff want said || fail "${name}"
    runs=$((runs + 1))
}

basic='true mapped_basic.txt
3000
3000
line 0

the same
Changed
Changed
the same
Closed
0 0
NotFound
IsDirectory
Unsupported
Unsupported
InvalidPath
status 0'
[ -e /proc/self/status ] || basic="$(printf '%s' "${basic}" | awk '/^Unsupported$/ && ++n == 2 { print "NotFound"; next } { print }')"
cut='iron: a mapped file became shorter while it was read: mapped_cut.txt
  byte 4096 is past its end now: another program cut the file (MappedFile.snapshot
  maps a copy of its own where the file system can clone, and FileHandle
  reads give an error instead)
status 134'
page="$(getconf PAGESIZE)"
cut="${cut/4096/${page}}"
closed='115
iron: MappedFile.bytes() after close(): mapped_o.txt
status 134'
snapshot='40000 2100000 true
false
status 0'
tasks='10500000 525000
status 0'
replaced='115
status 0'

# A clone needs a file system that makes one; without it, only the error.
build "${HERE}/snapshot.iron" -o probe
if ./probe | grep -q '^no clone: Unsupported$'; then
    echo "mapped_file: this file system does not clone"
    snapshot='no clone: Unsupported
false
status 0'
fi

# macOS keeps the bytes of a mapping when the file is cut: all of them are read
# as they were, and there is nothing to stop for.
cut_stops=1
if [ "$(uname -s)" = Darwin ]; then
    build "${HERE}/cut.iron" -o probe
    if [ "$(./probe 2>&1)" = 'not reached 2100000' ]; then
        echo "mapped_file: this system keeps the bytes of a file that was cut"
        cut_stops=0
        cut='not reached 2100000
status 0'
    fi
fi

for name in basic cut closed snapshot tasks replaced; do
    for mode in off on strict; do
        # The checker refuses what replaces the file under the view.
        [ "${name}/${mode}" = replaced/on ] || [ "${name}/${mode}" = replaced/strict ] && {
            "${IRONC}" check --borrow-check="${mode}" "${HERE}/${name}.iron" > said 2>&1 && fail "${name} ${mode} accepted"
            grep -q 'E0377' said || { cat said; fail "${name} ${mode}"; }
            continue
        }
        build --borrow-check="${mode}" "${HERE}/${name}.iron" -o "${name}"
        expect "${!name}" "${name} ${mode}" "./${name}"
    done
    if [ "$(uname -s)" = Linux ]; then
        for kind in address,undefined thread; do
            IRON_CFLAGS="-fsanitize=${kind} -g -O1" build --borrow-check=off "${HERE}/${name}.iron" -o "${name}-san"
            expect "${!name}" "${name} ${kind}" "./${name}-san"
        done
        if command -v valgrind > /dev/null; then
            build --borrow-check=off "${HERE}/${name}.iron" -o "${name}"
            # (a program that stops frees nothing)
            leaks=no
            [ "${!name##*status }" = 0 ] && leaks=full
            expect "${!name}" "${name} valgrind" valgrind -q --error-exitcode=9 --leak-check="${leaks}" "./${name}"
        fi
    fi
done

for src in "${HERE}"/refused/*.iron; do
    for mode in off on strict; do
        "${IRONC}" check --borrow-check="${mode}" "${src}" > said 2>&1 && fail "$(basename "${src}") ${mode} accepted"
        grep -qE 'E0369|E0370|E0235' said || { cat said; fail "$(basename "${src}") ${mode}"; }
        runs=$((runs + 1))
    done
done

# The text of the panic for tools.
build "${HERE}/cut.iron" -o cut
if [ "${cut_stops}" -eq 1 ]; then
    expect "{\"panic\":\"mapped_file_read\",\"path\":\"mapped_cut.txt\",\"at\":${page},\"shorter\":true}
status 134" "cut as JSON" env IRON_PANIC_FORMAT=json ./cut
fi

if [ "$(uname -s)" = Linux ]; then
    tc="$("${IRONC}" toolchain path)/bin"
    "${tc}/clang" -std=gnu17 -O1 -D_GNU_SOURCE -c "${HERE}/handler.c" -o handler.o &&
        "${tc}/llvm-ar" rcs libhandler.a handler.o || fail "building handler.c"
    build "-L${work}" -lhandler "${HERE}/handler.iron" -o handler
    ours="${cut//mapped_cut/mapped_h}"
    theirs='the handler of the C code
status 7'
    system='status 135'
    expect "${ours}" "a cut file, a handler from before" ./handler before cut
    expect "${theirs}" "another fault, a handler from before" ./handler before elsewhere
    expect "${theirs}" "a signal that was sent, a handler from before" ./handler before sent
    expect "${theirs}" "a cut file, a handler from after" ./handler after cut
    expect "${ours}" "a cut file" ./handler none cut
    expect "${system}" "another fault" ./handler none elsewhere
    expect "${system}" "a signal that was sent" ./handler none sent
fi
echo "mapped_file OK (${runs} runs)"
