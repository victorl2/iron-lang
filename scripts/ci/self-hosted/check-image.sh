#!/bin/bash
# Fails when a program or directory the Wine tests need is missing from the
# runner image, or Wine cannot run a Windows program there (#1797). The
# image build runs it as its last step, and the workflows run it before
# they set IRON_WINDOWS_TESTS_REQUIRED=1, so a runner without them fails at
# once instead of in the middle of a test.
#
#   IRON_WINSDK=DIR IRON_WINDOWS_BUILTINS=DIR scripts/ci/self-hosted/check-image.sh
#
# Wine is found the way the tests find it: by the names wine and wineserver
# on PATH. On Ubuntu they come from the package wine; wine64 alone puts
# only /usr/lib/wine/wine64 and /usr/lib/wine/wineserver64 on disk.
set -u

programs=(
    wine                    # tests/windows/*, scripts/rt/build_windows_bundle.sh
    wineserver              # the same: starts and stops Wine's server around each run
    x86_64-w64-mingw32-gcc  # tests/windows/broker and callbacks build their stand-in DLLs with it
    xvfb-run                # the VS Code e2e job runs the editor under a virtual display
    python3                 # the Wine tests are Python scripts
)

fail() {
    echo "check-image: $*" >&2
    exit 1
}

# 1. Programs. Only shell builtins up to the end of stage 2, so a PATH that
#    lacks anything still gets its report.
missing=()
for program in "${programs[@]}"; do
    command -v "$program" >/dev/null || missing+=("$program")
done
[ ${#missing[@]} -eq 0 ] || fail "not on PATH: ${missing[*]}"

# 2. The Windows SDK and the compiler builtins the bundle is built from.
[ -n "${IRON_WINSDK:-}" ] || fail "IRON_WINSDK is not set"
[ -n "${IRON_WINDOWS_BUILTINS:-}" ] || fail "IRON_WINDOWS_BUILTINS is not set"
[ -f "$IRON_WINSDK/iron-winsdk.txt" ] \
    || fail "$IRON_WINSDK/iron-winsdk.txt is missing: IRON_WINSDK was not filled by scripts/toolchain/install_winsdk.sh"
[ -f "$IRON_WINDOWS_BUILTINS/toolchain.txt" ] \
    || fail "$IRON_WINDOWS_BUILTINS/toolchain.txt is missing: IRON_WINDOWS_BUILTINS was not filled by scripts/toolchain/install_windows_builtins.sh"

# 3. Wine runs a program built with MinGW, as this user, with the settings
#    of build_windows_bundle.sh, in a prefix of its own that is removed
#    with everything else, also on failure.
work=$(mktemp -d) || fail "mktemp failed"
export WINEPREFIX="$work/prefix" WINEDEBUG=-all WINEDLLOVERRIDES="mscoree,mshtml="
unset DISPLAY
cleanup() {
    wineserver -k >/dev/null 2>&1
    wineserver -w >/dev/null 2>&1
    rm -rf "$work"
}
trap cleanup EXIT

# Shows Wine's own messages for a command that failed with them hidden.
explain() {
    echo "check-image: the same again with Wine's messages:" >&2
    WINEDEBUG= timeout 300 "$@" </dev/null >&2 2>&1
}

cat >"$work/h.c" <<'EOF'
#include <stdio.h>
int main(void) { puts("check-image: a Windows program ran"); return 7; }
EOF
x86_64-w64-mingw32-gcc -O1 -o "$work/h.exe" "$work/h.c" || fail "x86_64-w64-mingw32-gcc cannot build a program"

wineserver -p </dev/null >/dev/null 2>&1 || true
if ! timeout 300 wine wineboot --init </dev/null >/dev/null 2>&1; then
    explain wine wineboot --init
    fail "wine wineboot --init failed: Wine cannot set up a prefix"
fi
said=$(timeout 120 wine "$work/h.exe" </dev/null 2>&1)
status=$?
if [ "$status" -ne 7 ] || [[ "$said" != *"check-image: a Windows program ran"* ]]; then
    echo "$said" >&2
    explain wine "$work/h.exe"
    fail "wine did not run a Windows program: exit status $status, expected 7"
fi

# 4. Done.
echo "check-image OK: $(wine --version 2>/dev/null)"
