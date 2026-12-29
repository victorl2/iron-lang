# borrow_mode.sh -- the borrow-checker mode of a test (#3252). Sourced.
#
# The checker is on by default, for a test as for a user. A program with a
# memory error on purpose, which shows what a build without the checker
# does, names that mode in one of two ways:
#
#   borrow_flag FILE     prints --borrow-check=off for a fixture that
#                        test_borrow_corpora lists as one the checker
#                        refuses, or that says `@unchecked` in its first
#                        lines (one refused for another reason that the
#                        checker would report first), and nothing for any
#                        other one: a harness that walks a directory of
#                        mixed fixtures.
#   build_unchecked      makes "${IRONC}" and "${IRON}" (set them first), and
#                        `ironc` and `iron` by name,
#                        pass --borrow-check=off to check, build, run and
#                        test: a harness whose programs are all of that
#                        kind. A mode in the command itself comes later on
#                        the line and wins.

IRON_BORROW_LISTS="$(cd "$(dirname "${BASH_SOURCE[0]}")/../integration/borrow_corpora" && pwd)"
export IRON_BORROW_LISTS

# Runs once per fixture, for thousands of them: one process at most, a grep.
borrow_flag() {
    local file="$1" tests="${IRON_BORROW_LISTS%/integration/borrow_corpora}" line n=0
    case "${file}" in
        *//*|*/./*|*/../*) file="$(cd "$(dirname "${file}")" && pwd)/${file##*/}" ;;
        "${tests}"/*) ;;
        *) file="$(cd "$(dirname "${file}")" && pwd)/${file##*/}" ;;
    esac
    while [ "${n}" -lt 10 ] && IFS= read -r line; do
        case "${line%$'\r'}" in '-- @unchecked'|'// @unchecked') echo --borrow-check=off; return ;; esac
        n=$((n + 1))
    done < "$1"
    if grep -qF -- "tests/${file#"${tests}/"} |" "${IRON_BORROW_LISTS}/rejections.txt" \
            "${IRON_BORROW_LISTS}/traps.txt"; then
        echo --borrow-check=off
    fi
}

unchecked_compiler() {
    local bin="$1" cmd="${2:-}"
    case "${cmd}" in
        check|build|run|test) shift 2; command "${bin}" "${cmd}" --borrow-check=off "$@" ;;
        *) shift; command "${bin}" "$@" ;;
    esac
}
unchecked_ironc() { unchecked_compiler "${UNCHECKED_IRONC}" "$@"; }
unchecked_iron() { unchecked_compiler "${UNCHECKED_IRON}" "$@"; }

build_unchecked() {
    if [ -n "${IRONC:-}" ]; then
        export UNCHECKED_IRONC="${IRONC}"; IRONC=unchecked_ironc
        ironc() { unchecked_ironc "$@"; }
    fi
    if [ -n "${IRON:-}" ]; then
        export UNCHECKED_IRON="${IRON}"; IRON=unchecked_iron
        iron() { unchecked_iron "$@"; }
    fi
    export -f unchecked_compiler unchecked_ironc unchecked_iron
}
