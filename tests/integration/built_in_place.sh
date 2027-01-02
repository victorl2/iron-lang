#!/usr/bin/env bash
# built_in_place.sh IRONC FIXTURE_DIR OUT_DIR
#
# A value a function makes is written where it stays (#3666). The programs
# of tests/integration/built_in_place make objects, Results, optionals,
# tuples and interface values and keep them in a list or a variable, with
# and without `drop` blocks, with an early return in the middle, and with a
# place that the function making the value reads and writes itself. Each is
# built by default, with --no-optimize and with the borrow checker off and
# strict, and prints NAME.expected every time: the drops a program can see
# come in the same number and order. The default build also runs under
# valgrind, and a build with AddressSanitizer and its leak checker runs when
# the toolchain links one.
# The programs of stops/ end with a runtime error: every build prints the
# same and stops with the same error and exit status.
set -u
ironc="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
dir="$(cd "$2" && pwd)"
out=$3
rm -rf "$out"
mkdir -p "$out" || exit 1
out="$(cd "$out" && pwd)"
fail=0
bad() { echo "built_in_place: $*"; fail=1; }

vg=""
command -v valgrind > /dev/null 2>&1 && vg="valgrind -q --error-exitcode=97 --leak-check=full --errors-for-leak-kinds=definite,indirect"
asan=""
echo 'func main() { println("hello") }' > "$out/hello.iron"
if (cd "$out" && IRON_CFLAGS="-fsanitize=address -g" "$ironc" build hello.iron -o hello) > /dev/null 2>&1 &&
   [ "$("$out/hello" 2> /dev/null)" = hello ]; then
    asan=1
fi

# build SRC BINARY FLAGS...
build() {
    local src=$1 bin=$2
    shift 2
    (cd "$out" && "$ironc" build "$@" "$src" -o "$bin") > "$bin.log" 2>&1 && return 0
    cat "$bin.log"
    bad "$(basename "$src") does not build: $*"
    return 1
}

n=0
for src in "$dir"/*.iron; do
    name=$(basename "$src" .iron)
    n=$((n + 1))
    i=0
    for flags in "" "--no-optimize" "--borrow-check=off" "--borrow-check=strict"; do
        i=$((i + 1))
        bin="$out/$name.$i"
        # shellcheck disable=SC2086
        build "$src" "$bin" $flags || continue
        run=""
        [ -z "$flags" ] && run=$vg
        $run "$bin" > "$bin.out" 2>&1
        rc=$?
        { [ $rc -eq 0 ] && diff "$dir/$name.expected" "$bin.out"; } ||
            bad "$name ($flags): exit $rc, or the output is not $name.expected"
    done
    [ -n "$asan" ] || continue
    bin="$out/$name.asan"
    if IRON_CFLAGS="-fsanitize=address -g" build "$src" "$bin"; then
        ASAN_OPTIONS="detect_leaks=1:detect_stack_use_after_return=1" "$bin" > "$bin.out" 2> "$bin.err"
        rc=$?
        { [ $rc -eq 0 ] && diff "$dir/$name.expected" "$bin.out"; } ||
            { head -40 "$bin.err"; bad "$name with AddressSanitizer: exit $rc"; }
    fi
done

m=0
for src in "$dir"/stops/*.iron; do
    name=$(basename "$src" .iron)
    m=$((m + 1))
    i=0
    for flags in "" "--no-optimize" "--borrow-check=off" "--borrow-check=strict"; do
        i=$((i + 1))
        bin="$out/$name.$i"
        # shellcheck disable=SC2086
        build "$src" "$bin" $flags || continue
        ("$bin" 2>&1; echo "exit $?") 2> /dev/null | sed -e "s|[^ ]*/$name\.iron|$name.iron|" > "$bin.out"
        grep -q '^exit 0$' "$bin.out" && bad "stops/$name ($flags) runs to the end"
        diff "$dir/stops/$name.expected" "$bin.out" ||
            bad "stops/$name ($flags) does not stop as stops/$name.expected says"
    done
done
{ [ $n -gt 0 ] && [ $m -gt 0 ]; } || bad "no fixture in $dir"
[ -n "$vg" ] || echo "built_in_place: valgrind is not installed: not run with it"
[ -n "$asan" ] || echo "built_in_place: AddressSanitizer does not link: not run with it"
[ $fail -eq 0 ] && echo "built_in_place: $n programs print the same in every build, $m stop the same"
exit $fail
