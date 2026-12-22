#!/usr/bin/env bash
# The bytes of a String literal are static data whatever its length (#2714).
#
# A literal of 23 bytes or less used to be built inline in each copy of the
# value, so `"empty".bytes()` returned from a function was a view into a
# temporary of that function. A default build on Linux printed the text by
# luck; a build that inlines nothing does not. This test
#   - reads the generated C: a short literal and a short constant global
#     are constants that point at their bytes, never the inline form;
#   - builds tests/conventional/accept/strings/literal_bytes.iron with the
#     C optimizer off and compares what it prints with the expected text
#     (nine of its rows printed other bytes before the change).
#
# A String constant of a global keeps its zero bytes, as a literal in a
# function does (#2783): its length was taken up to the first one.
#
# Usage: literal_bytes_static.sh [IRONC_BIN] [SOURCE_DIR]
set -euo pipefail
IRONC="${1:-./build/ironc}"
IRONC="$(cd "$(dirname "${IRONC}")" && pwd)/$(basename "${IRONC}")"
SRC="$(cd "${2:-$(dirname "$0")/../..}" && pwd)"
FIXTURE="${SRC}/tests/conventional/accept/strings/literal_bytes"
SANDBOX="$(mktemp -d)"
trap 'rm -rf "${SANDBOX}"' EXIT
cd "${SANDBOX}"
cat > forms.iron <<'IRON'
val SHORT = "hello"
val NAMES = ["a", "a string longer than twenty three bytes"]
val ZERO = "a\0b"
val OCTAL = "\012"
val LONG_ZERO = "abcdefghijklmnopqrstuvwxyz\0tail"
val PARTS = ["x\0y", "z"]

func pick(s: String) -> Bytes {
    if s.len() == 0 { return "empty".bytes() }
    return s.bytes()
}

func main() {
    println("{pick("").to_string()} {pick(SHORT).to_string()} {NAMES[0]} {"héé".len()}")
    println("a literal that is long enough to be kept on the heap")
    val z = "a\0b"
    println("{ZERO.byte_len()} {z.byte_len()} {ZERO == z} {OCTAL.byte_len()} {LONG_ZERO.byte_len()} {PARTS[0].byte_len()} {PARTS[0] == "x\0y"}")
    println("{ZERO.byte_at(2)} {LONG_ZERO.byte_at(30)} {ZERO.len()}")
}
IRON
fail=0
want() { grep -qF -- "$1" .iron-build/forms.c || { echo "FAIL: missing in generated C: $1"; fail=1; }; }
lack() { ! grep -qF -- "$1" .iron-build/forms.c || { echo "FAIL: unexpected in generated C: $1"; fail=1; }; }
"${IRONC}" build --emit-c forms.iron >/dev/null 2>&1
want 'return (Iron_String){ .heap = { .data = (char *)"empty" "\0'
want '.byte_length = 5u, .codepoint_count = 5u, .flags = 0x03 } }'
want '.byte_length = 5u, .codepoint_count = 3u, .flags = 0x03 } }'
want 'static const Iron_String Iron_g_SHORT = { .heap = { .data = (char *)"hello" "\0'
want 'iron_string_from_literal("a literal that is long enough to be kept on the heap", 52)'
want 'static const Iron_String Iron_g_ZERO = { .heap = { .data = (char *)"a\000b" "\0'
want '.byte_length = 31u, .codepoint_count = 31u, .flags = 0x03 } }'
lack '.sso = '
lack 'iron_string_from_literal("empty"'
out="$("${IRONC}" run forms.iron)"
want_out="empty hello a 3
a literal that is long enough to be kept on the heap
3 3 true 3 31 3 true
98 108 3"
[ "${out}" = "${want_out}" ] || { echo "FAIL: forms.iron printed: ${out}"; fail=1; }

cp "${FIXTURE}.iron" literal_bytes.iron
IRON_CFLAGS="-O0" "${IRONC}" build literal_bytes.iron -o literal_bytes.bin >/dev/null 2>build.err ||
    { echo "FAIL: literal_bytes.iron does not build with -O0"; cat build.err; fail=1; }
if [ -x literal_bytes.bin ]; then
    ./literal_bytes.bin > got.txt 2>&1 || { echo "FAIL: literal_bytes.bin exited $?"; fail=1; }
    cmp -s got.txt "${FIXTURE}.expected" ||
        { echo "FAIL: an unoptimized build of literal_bytes.iron prints other text"; fail=1; }
fi
[ "${fail}" -eq 0 ] && echo "literal_bytes_static: PASS"
exit "${fail}"
