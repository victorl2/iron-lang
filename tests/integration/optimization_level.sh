#!/usr/bin/env bash
# The C compiler optimizes a --release build no less than a default build,
# and a --debug build not at all. The compiler is run with a toolchain whose
# clang writes down its arguments; the last -O of a command is the one that
# counts. Scalar code is packed into vectors of 128 bits at most (#3561).
# Usage: optimization_level.sh IRONC_BIN
set -uo pipefail
IRONC="$1"
fail() { echo "FAIL: $*"; exit 1; }
work="$(mktemp -d)"
trap 'rm -rf "${work}"' EXIT
real="$("${IRONC}" toolchain path)" || fail "no toolchain"
mkdir -p "${work}/tc/bin"
for entry in "${real}"/* "${real}"/.[!.]*; do
    [ -e "${entry}" ] || continue
    [ "$(basename "${entry}")" = bin ] || ln -s "${entry}" "${work}/tc/"
done
for tool in "${real}"/bin/*; do ln -s "${tool}" "${work}/tc/bin/"; done
rm "${work}/tc/bin/clang"
cat > "${work}/tc/bin/clang" <<WRAP
#!/usr/bin/env bash
echo "\$*" >> "${work}/commands"
exec "${real}/bin/clang" "\$@"
WRAP
chmod +x "${work}/tc/bin/clang"
printf 'func main() {\n    println("hello")\n}\n' > "${work}/hello.iron"

level() {
    : > "${work}/commands"
    (cd "${work}" && IRON_TOOLCHAIN="${work}/tc" "${IRONC}" build --no-c-cache "$@" hello.iron -o hello > build.log 2>&1) ||
        { cat "${work}/build.log"; fail "build $*"; }
    [ "$("${work}/hello")" = hello ] || fail "the program built with '$*' does not run"
    grep 'iron_.*\.c' "${work}/commands" | tail -1 | tr ' ' '\n' | grep -E '^-O' | tail -1
}
[ "$(level)" = -O3 ] || fail "a default build is compiled at '$(level)'"
[ "$(level --release)" = -O3 ] || fail "a release build is compiled at '$(level --release)'"
[ "$(level --debug)" = -O0 ] || fail "a debug build is compiled at '$(level --debug)'"
level --release --target-cpu="$([ "$(uname -m)" = x86_64 ] && echo x86-64-v3 || echo native)" > /dev/null
grep 'iron_.*\.c' "${work}/commands" | tail -1 | grep -q -- '-mllvm -slp-max-reg-size=128' ||
    fail "a release build does not limit the vectors made of scalar code"
echo "optimization_level OK"
