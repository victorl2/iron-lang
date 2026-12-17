#!/usr/bin/env bash
# config_loader_example.sh: examples/config_loader tells every way a
# configuration file can be wrong apart (#1868).
#
# One case per failure, each with the exact message and exit status 1: a
# missing file, a directory, an empty file, a file of comments, a line
# that is not a setting, an unknown name, a number with a bad character
# (and where), a value left out, an Int that does not fit in 64 bits, a
# Float past the largest Float, a number outside what its setting accepts,
# and a setting that is not given. A valid file prints its settings and
# exits 0. Built in debug and with --release; both must agree.
#
# Usage: config_loader_example.sh IRONC_BIN REPO_ROOT
set -euo pipefail

IRONC="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
ROOT="$(cd "$2" && pwd)"
WORK="$(mktemp -d -t iron-config-loader-XXXXXX)"
trap 'rm -rf "${WORK}"' EXIT
cd "${WORK}"

"${IRONC}" build --warnings-as-errors "${ROOT}/examples/config_loader/config_loader.iron" -o "${WORK}/loader_debug" > build.log 2>&1 \
    || { cat build.log; echo "FAIL: debug build"; exit 1; }
"${IRONC}" build --release --warnings-as-errors "${ROOT}/examples/config_loader/config_loader.iron" -o "${WORK}/loader_release" > build.log 2>&1 \
    || { cat build.log; echo "FAIL: release build"; exit 1; }
if grep -E "^(warning|error)" build.log; then echo "FAIL: the example builds with a diagnostic"; exit 1; fi

fail=0
# expect NAME STATUS 'CONTENT' 'OUTPUT': write CONTENT to NAME.conf (unless
# CONTENT is `-`: NAME is then the path itself) and require OUTPUT and STATUS
# from both builds.
expect() {
    local name="$1" status="$2" content="$3" want="$4" path
    if [ "${content}" = "-" ]; then path="${name}"; else path="${name}.conf"; printf '%b' "${content}" > "${path}"; fi
    for build in debug release; do
        local got rc=0
        got="$("./loader_${build}" "${path}" 2>&1)" || rc=$?
        if [ "${got}" != "${want}" ] || [ "${rc}" != "${status}" ]; then
            echo "FAIL: ${name} (${build}): status ${rc}, wanted ${status}"
            echo "  got:    ${got}"
            echo "  wanted: ${want}"
            fail=1
        fi
    done
}

expect valid 0 'host = feed.example.net\n# a comment\n\nport = 9001\nmax_position = 250000\ntick_size = 0.25\n' \
'host feed.example.net
port 9001
max_position 250000
tick_size 0.25'
expect spaces 0 '  host=h  \n\tport =  1 \nmax_position= 0\ntick_size = 1e-2\n' \
'host h
port 1
max_position 0
tick_size 0.01'

expect missing.conf 1 - 'config error: cannot read missing.conf: no such file'
mkdir -p a_directory
expect a_directory 1 - 'config error: cannot read a_directory: is a directory'
expect valid.conf/inside 1 - 'config error: cannot read valid.conf/inside: a part of the path is not a directory'
expect empty 1 '' 'config error: empty.conf: no settings'
expect comments 1 '# nothing\n\n   \n' 'config error: comments.conf: no settings'
expect not_a_setting 1 'host = h\nwhat\n' "config error: line 2: expected name = value, found 'what'"
expect no_name 1 '= 4\n' "config error: line 1: expected name = value, found '= 4'"
expect unknown 1 'host = h\ncolour = red\n' "config error: line 2: unknown setting 'colour'"
expect malformed 1 'host = h\nport = 90x1\n' "config error: line 2: port = '90x1': not a number at character 3"
expect malformed_float 1 'tick_size = 0.2.5\n' "config error: line 1: tick_size = '0.2.5': not a number at character 4"
expect no_value 1 'host = h\nport =\n' "config error: line 2: port = '': no value"
expect overflow 1 'max_position = 9223372036854775808\n' "config error: line 1: max_position = '9223372036854775808': out of range"
expect overflow_float 1 'tick_size = 1e999\n' "config error: line 1: tick_size = '1e999': out of range"
expect largest 0 'host = h\nport = 65535\nmax_position = 9223372036854775807\ntick_size = 1\n' \
'host h
port 65535
max_position 9223372036854775807
tick_size 1'
expect not_accepted 1 'port = 70000\n' 'config error: line 1: port must be between 1 and 65535'
expect zero_port 1 'port = 0\n' 'config error: line 1: port must be between 1 and 65535'
expect negative 1 'max_position = -1\n' 'config error: line 1: max_position must be between 0 and 9223372036854775807'
expect zero_tick 1 'tick_size = 0\n' 'config error: line 1: tick_size must be a number greater than 0'
# to_float() reads the words the formatter writes; the loader refuses them.
expect nan_tick 1 'tick_size = NaN\n' 'config error: line 1: tick_size must be a number greater than 0'
expect inf_tick 1 'tick_size = inf\n' 'config error: line 1: tick_size must be a number greater than 0'
expect negative_inf_tick 1 'tick_size = -inf\n' 'config error: line 1: tick_size must be a number greater than 0'
expect other_spelling 1 'tick_size = nan\n' "config error: line 1: tick_size = 'nan': not a number at character 1"
expect not_given 1 'host = h\nport = 7000\n' "config error: missing setting 'max_position'"

got="$(./loader_debug 2>&1)" && rc=0 || rc=$?
if [ "${got}" != "usage: config_loader FILE" ] || [ "${rc}" != "2" ]; then
    echo "FAIL: no argument: status ${rc}: ${got}"; fail=1
fi

if [ "${fail}" != "0" ]; then exit 1; fi
echo "config_loader_example OK"
