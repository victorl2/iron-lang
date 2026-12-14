# result_cache.sh -- skip a test whose inputs are unchanged since it last
# passed (#1560). Sourced by the test runners; POSIX sh.
#
# A test that builds a program and judges its run depends on two things:
# the binary, and what the runner does with it. `iron build` names the
# first with a build key (src/cli/cc_cache.h, "Build key"): the generated
# C, the runtime and every header by content, the C compiler, the flags and
# the libraries. The runner names the second with an inputs digest: its own
# script, the fixture and its expected output, the mode it runs in, the
# environment and the host. A pass is recorded as
#
#     <root>/<inputs digest>/<build key>.pass
#
# and a later build that reaches the same key in the same directory stops
# before compiling and linking; the runner then reports the test as
# unchanged instead of running it. Only passes are recorded: a failure
# always runs again. docs/dev/test-result-cache.md has the whole contract.
#
#   iron_rc_enabled                 0 when results may be reused and recorded
#   iron_rc_inputs LABEL ARG...     prints the inputs digest; ARG is
#                                   file:PATH (content), text:STRING
#   iron_rc_digest LABEL ARG...     the same without the environment
#   iron_rc_artifact DIGEST OUT COMMAND...  keeps a slow-to-build file
#   iron_rc_dir DIGEST              prints (and creates) the directory to
#                                   export as IRON_BUILD_KEY_DIR
#   iron_rc_unlinked KEY_FILE       0 when the build stopped at a recorded pass
#   iron_rc_key KEY_FILE            prints the build key, or nothing
#   iron_rc_record DIR KEY_FILE     records a pass (no-op without a key)
#   iron_rc_deterministic FIXTURE   0 when a pass of this .iron file may be
#                                   reused (see below)
#
# Switches: IRON_TEST_NO_RESULT_CACHE=1 runs everything and records nothing
# (the release run and the scheduled full run set it); IRON_TEST_RESULT_DIR
# moves the records (default $IRON_CACHE_DIR/test-results, else
# ~/.iron/cache/test-results).

iron_rc_root() {
    if [ -n "${IRON_TEST_RESULT_DIR:-}" ]; then
        printf '%s\n' "${IRON_TEST_RESULT_DIR}"
    elif [ -n "${IRON_CACHE_DIR:-}" ]; then
        printf '%s\n' "${IRON_CACHE_DIR}/test-results"
    elif [ -n "${HOME:-}" ]; then
        printf '%s\n' "${HOME}/.iron/cache/test-results"
    fi
}

iron_rc_sha256() {
    if command -v sha256sum >/dev/null 2>&1; then
        sha256sum | cut -c1-64
    elif command -v shasum >/dev/null 2>&1; then
        shasum -a 256 | cut -c1-64
    else
        return 1
    fi
}

# The switches are read on every call; whether the record directory can be
# used is found out once per process tree, and workers inherit the answer.
iron_rc_enabled() {
    case "${IRON_TEST_NO_RESULT_CACHE:-}" in ""|0) ;; *) return 1 ;; esac
    # The object cache supplies what each compilation read; without it a
    # build has no key.
    case "${IRON_NO_C_CACHE:-}" in ""|0) ;; *) return 1 ;; esac
    if [ -z "${IRON_RC_STATE:-}" ]; then
        IRON_RC_STATE=off
        _iron_rc_root=$(iron_rc_root)
        if [ -n "${_iron_rc_root}" ] && mkdir -p "${_iron_rc_root}" 2>/dev/null &&
                [ -w "${_iron_rc_root}" ] && printf x | iron_rc_sha256 >/dev/null 2>&1; then
            IRON_RC_STATE=on
            iron_rc_prune "${_iron_rc_root}"
        fi
        export IRON_RC_STATE
    fi
    [ "${IRON_RC_STATE}" = on ]
}

# Records unused for two weeks are removed, at most once a day.
iron_rc_prune() {
    if [ -z "$(find "$1/.last-prune" -mtime -1 2>/dev/null)" ]; then
        touch "$1/.last-prune" 2>/dev/null || return 0
        find "$1" -mindepth 2 -type f -mtime +14 -delete 2>/dev/null || true
        find "$1" -mindepth 1 -type d -empty -delete 2>/dev/null || true
    fi
    return 0
}

# What the host contributes to a run and is in no build key: the kernel,
# the machine, the C library programs load at run time (its version, and
# the size and time of the library files themselves, which a patched
# package changes), the processor and its features (the runtime picks SIMD
# code by them), and the stack limit.
iron_rc_host() {
    if [ -z "${IRON_RC_HOST:-}" ]; then
        _iron_rc_libc=$(ldd /bin/sh 2>/dev/null | sed -n 's/.*=> \(\/[^ ]*libc\.so[^ ]*\).*/\1/p' | head -1) || true
        _iron_rc_libs=
        if [ -n "${_iron_rc_libc}" ]; then
            _iron_rc_libs=$(ls -lnL "${_iron_rc_libc}" "$(dirname "${_iron_rc_libc}")/libm.so.6" 2>/dev/null |
                awk '{ print $5, $6, $7, $8, $9 }' | tr '\n' ';') || true
        fi
        IRON_RC_HOST="$(uname -srm 2>/dev/null) $(getconf GNU_LIBC_VERSION 2>/dev/null ||
            sw_vers -buildVersion 2>/dev/null || echo unknown-libc) ${_iron_rc_libs} $( (iron_rc_cpu || true) |
            iron_rc_sha256) stack $(ulimit -s 2>/dev/null || true)" || true
        export IRON_RC_HOST
    fi
    printf '%s\n' "${IRON_RC_HOST}"
}

# The environment a build or a run can see, without the variables that name
# this run's own scratch files and scheduling.
iron_rc_env() {
    env | LC_ALL=C awk '
        /^(IRON_RC_|IRON_BUILD_KEY_|IRON_TEST_ONE=|IRON_TEST_RESULTS=|IRON_TEST_SHARD=|IRON_TEST_SAMPLE=|IRON_TEST_SAMPLE_PINS=|IRON_TEST_JOBS=|IRON_TEST_BIN=|IRON_TEST_CATEGORY=|IRON_TEST_LIST_ONLY=|IRON_TEST_TIMEOUT_SCALE=|IRON_TEST_RESULT_DIR=|IRON_CACHE_DIR=)/ { next }
        /^(IRON_|ASAN_|UBSAN_|TSAN_|LSAN_|MSAN_|MALLOC_|Malloc|GLIBC_|VALGRIND_|LD_|DYLD_|OMP_|MKL_|KMP_|TZ=|LANG=|LC_|CC=|CXX=|CFLAGS=|CXXFLAGS=|LDFLAGS=)/' |
        LC_ALL=C sort
}

# iron_rc_digest LABEL ARG...: the host and the arguments (file:PATH by
# content, text:STRING), for something that does not see the environment.
iron_rc_digest() {
    {
        printf 'iron-test-result 1\n%s\n' "$1"
        shift
        iron_rc_host
        # The texts and a line per file in order; then the files' digests,
        # from one process.
        _iron_rc_n=$#
        while [ "${_iron_rc_n}" -gt 0 ]; do
            _iron_rc_arg=$1
            shift
            _iron_rc_n=$((_iron_rc_n - 1))
            case "${_iron_rc_arg}" in
                file:*)
                    if [ -f "${_iron_rc_arg#file:}" ]; then
                        printf 'file\n'
                        set -- "$@" "${_iron_rc_arg#file:}"
                    else
                        printf 'file (absent)\n'
                    fi ;;
                text:*) printf 'text %s\n' "${_iron_rc_arg#text:}" ;;
                *) echo "iron_rc_digest: bad argument ${_iron_rc_arg}" >&2; return 2 ;;
            esac
        done
        if [ $# -gt 0 ]; then
            if command -v sha256sum >/dev/null 2>&1; then
                sha256sum -- "$@" | cut -c1-64
            else
                shasum -a 256 -- "$@" | cut -c1-64
            fi
        fi
    } | iron_rc_sha256
}

# iron_rc_inputs LABEL ARG...: the same with the environment, for a test.
iron_rc_inputs() {
    iron_rc_digest "$@" "text:$(iron_rc_env)"
}

iron_rc_dir() {
    [ -n "$1" ] || return 1
    _iron_rc_dir="$(iron_rc_root)/$1"
    mkdir -p "${_iron_rc_dir}" 2>/dev/null || return 1
    printf '%s\n' "${_iron_rc_dir}"
}

iron_rc_key() {
    [ -f "$1" ] || return 0
    sed -n '1s/^\([0-9a-f]\{32\}\).*/\1/p' "$1"
}

iron_rc_unlinked() {
    [ -f "$1" ] && grep -qE '^[0-9a-f]{32} unlinked$' "$1"
}

iron_rc_record() {
    _iron_rc_key=$(iron_rc_key "$2")
    [ -n "${_iron_rc_key}" ] && [ -d "$1" ] || return 0
    # touch, not a redirection on `:`: a failed one would end a POSIX shell.
    touch "$1/${_iron_rc_key}.pass" 2>/dev/null || true
    return 0
}

# Keeps a reused record from expiring.
iron_rc_touch() {
    _iron_rc_key=$(iron_rc_key "$2")
    if [ -n "${_iron_rc_key}" ]; then
        touch "$1/${_iron_rc_key}.pass" "$1"/*.deps 2>/dev/null || true
    fi
    return 0
}

# A pass may be reused only for a program whose run depends on nothing but
# its binary: no thread, task or pool, no clock, network, file, process,
# environment, random source, foreign code or library of the system.
# Decided from the source text, on the side of running the test:
#   - every `import` anywhere in the file must name a module on the list of
#     pure ones (crypto is not: it links the system's OpenSSL and draws
#     random salts);
#   - none of the words below may appear, comments included. A word ends
#     at anything that is not a letter, so `random_int`, `Time.now` and
#     `seed42` all count.
iron_rc_deterministic() {
    if LC_ALL=C grep -E '(^|[^A-Za-z_])import[[:space:]]' "$1" |
            LC_ALL=C grep -qvE '^[[:space:]]*import[[:space:]]+(math|json|encoding|url|simd|hint)[[:space:]]*$'; then
        return 1
    fi
    if LC_ALL=C grep -qiE '(^|[^A-Za-z])(spawn|await|parallel|pool|shared|threadsafe|thread|task|chan|channel|mutex|lock|atomic|extern|random|rand|seed|salt|nonce|uuid|time|clock|now|sleep|date|env|argv|args|stdin|read_line|file|path|socket|exit)([^A-Za-z]|$)' "$1"; then
        return 1
    fi
    return 0
}

# iron_rc_artifact DIGEST OUT COMMAND...: a file that takes long to build
# and depends on nothing but what DIGEST (from iron_rc_inputs) names, such
# as the native C++ side of an ml parity test. Copies the file kept under
# DIGEST to OUT when there is one; otherwise runs COMMAND, which must write
# OUT, and keeps the result. Returns COMMAND's status.
iron_rc_artifact() {
    _iron_rc_digest=$1
    _iron_rc_out=$2
    shift 2
    _iron_rc_kept=
    if iron_rc_enabled && [ -n "${_iron_rc_digest}" ]; then
        _iron_rc_kept="$(iron_rc_root)/artifacts/${_iron_rc_digest}"
        if [ -f "${_iron_rc_kept}" ] && cp -p "${_iron_rc_kept}" "${_iron_rc_out}" 2>/dev/null; then
            touch "${_iron_rc_kept}" 2>/dev/null || true
            return 0
        fi
    fi
    "$@" || return $?
    if [ -n "${_iron_rc_kept}" ] && [ -f "${_iron_rc_out}" ] &&
            mkdir -p "$(dirname "${_iron_rc_kept}")" 2>/dev/null; then
        cp -p "${_iron_rc_out}" "${_iron_rc_kept}.tmp.$$" 2>/dev/null &&
            mv -f "${_iron_rc_kept}.tmp.$$" "${_iron_rc_kept}" 2>/dev/null ||
            rm -f "${_iron_rc_kept}.tmp.$$"
    fi
    return 0
}

# The processor and what it supports, for tests whose result depends on it.
iron_rc_cpu() {
    grep -m4 -E '^(model name|flags|Features|CPU part)' /proc/cpuinfo 2>/dev/null || true
    sysctl -n machdep.cpu.brand_string hw.optional 2>/dev/null || true
}

# The C++ compiler as a test would call it: its path, what it says it is,
# and the variables that add to what it reads.
iron_rc_cxx() {
    printf '%s %s [%s] [%s] [%s] [%s]\n' "$(command -v "${CXX:-c++}")" \
        "$("${CXX:-c++}" --version 2>/dev/null | head -1)" \
        "${CPATH:-}" "${CPLUS_INCLUDE_PATH:-}" "${LIBRARY_PATH:-}" "${CCC_OVERRIDE_OPTIONS:-}"
}
