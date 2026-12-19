#!/bin/bash
# mysql_server.sh - a MySQL server of one CI job's own, without disk syncs.
#
#   scripts/ci/mysql_server.sh start DIR     initialise and start a server in DIR
#   scripts/ci/mysql_server.sh stop DIR      stop it and remove DIR
#   scripts/ci/mysql_server.sh command DIR   print the mysqld arguments, start nothing
#
# `start` prints exactly two lines on stdout, in the form of $GITHUB_ENV:
#   IRON_MYSQL_URL=mysql://root:ironci@127.0.0.1:<port>/iron_test
#   IRON_MYSQL_CA=DIR/data/ca.pem
# Everything else goes to stderr. The port is a free one, so two jobs on one
# host never meet on a server, a database or a user name.
#
# Disk syncs are off (#1726): on the shared server one fdatasync takes about
# half a second, the commits of test_inventory_service then hold row locks
# past its 2 s statement limit and the service answers 503. A CI database is
# thrown away after the job, so durability buys nothing. `nosync` (which
# MySQL calls a testing setting) also leaves out the syncs of the data files
# that DDL makes; O_DIRECT_NO_FSYNC kept them, and the service's schema setup
# then ran past its readiness wait. When `eatmydata` is installed it removes
# the syncs that are left (the redo log at DDL, initialisation).
#
# environment:
#   IRON_MYSQLD             the mysqld binary (default: mysqld on PATH, then
#                           /usr/sbin/mysqld). None found: exit 77.
#   IRON_MYSQLD_EXTRA_ARGS  more mysqld arguments, word-split, given last
#                           (for example --lc-messages-dir= for an unpacked
#                           package)
#   IRON_MYSQL_START_TIMEOUT  seconds to wait for the server (default 180)
set -euo pipefail

usage() { sed -n '2,25p' "$0" | sed 's/^# \{0,1\}//' >&2; exit 2; }
[ $# -eq 2 ] || usage
action=$1
dir=$2
case $action in start|stop|command) ;; *) usage ;; esac
case $dir in /*) ;; *) dir="$PWD/$dir" ;; esac

find_mysqld() {
    if [ -n "${IRON_MYSQLD:-}" ]; then
        [ -x "$IRON_MYSQLD" ] && { echo "$IRON_MYSQLD"; return 0; }
        echo "mysql_server.sh: IRON_MYSQLD=$IRON_MYSQLD is not an executable" >&2
        return 1
    fi
    if command -v mysqld >/dev/null 2>&1; then command -v mysqld; return 0; fi
    [ -x /usr/sbin/mysqld ] && { echo /usr/sbin/mysqld; return 0; }
    return 1
}

# The arguments both the initialisation and the server take.
common_args() {
    local mysqld=$1 version
    printf '%s\n' --no-defaults "--datadir=$dir/data" "--log-error=$dir/error.log" \
        --secure-file-priv=NULL \
        --innodb-flush-log-at-trx-commit=0 --sync-binlog=0 --skip-log-bin \
        --innodb-doublewrite=OFF --innodb-flush-method=nosync
    if [ "$(id -u)" = 0 ]; then echo --user=root; fi
    # 8.4 turns mysql_native_password off; the tests' accounts use it.
    version=$("$mysqld" --version 2>/dev/null | sed -n 's/.*Ver \([0-9][0-9]*\)\.\([0-9][0-9]*\).*/\1 \2/p' | head -n 1)
    if [ -n "$version" ]; then
        set -- $version
        if [ "$1" -gt 8 ] || { [ "$1" -eq 8 ] && [ "$2" -ge 4 ]; }; then
            echo --mysql-native-password=ON
        fi
    fi
}

extra_args() {
    local a
    # Word-split on purpose: the variable holds several arguments.
    for a in ${IRON_MYSQLD_EXTRA_ARGS:-}; do echo "$a"; done
}

run_args() {
    local port=$1
    printf '%s\n' --bind-address=127.0.0.1 "--port=$port" --mysqlx=OFF \
        "--socket=$dir/s.sock" "--pid-file=$dir/mysqld.pid" \
        --max-allowed-packet=67108864 --daemonize "--init-file=$dir/setup.sql"
}

free_port() {
    python3 -c 'import socket
s = socket.socket()
s.bind(("127.0.0.1", 0))
print(s.getsockname()[1])'
}

port_open() {
    (exec 3<>"/dev/tcp/127.0.0.1/$1") 2>/dev/null
}

server_pid() {
    local pid
    [ -f "$dir/mysqld.pid" ] || return 1
    pid=$(cat "$dir/mysqld.pid" 2>/dev/null) || return 1
    [ -n "$pid" ] && kill -0 "$pid" 2>/dev/null || return 1
    # A stopped server can stay behind as a zombie where PID 1 does not reap.
    case $(sed -n 's/^State:[[:space:]]*\([A-Z]\).*/\1/p' "/proc/$pid/status" 2>/dev/null) in
        Z|X) return 1 ;;
    esac
    echo "$pid"
}

wrapper=()
if command -v eatmydata >/dev/null 2>&1; then wrapper=(eatmydata); fi

case $action in
command)
    mysqld=$(find_mysqld) || { echo "mysql_server.sh: no mysqld found" >&2; exit 77; }
    { common_args "$mysqld"; run_args PORT; extra_args; } ;;
stop)
    if pid=$(server_pid); then
        kill "$pid" 2>/dev/null || true
        for _ in $(seq 1 600); do
            server_pid >/dev/null || break
            sleep 0.1
        done
        if pid=$(server_pid); then
            echo "mysql_server.sh: mysqld $pid did not stop in 60 s; killing it" >&2
            kill -9 "$pid" 2>/dev/null || true
            sleep 0.5
        fi
    fi
    rm -rf "$dir" ;;
start)
    mysqld=$(find_mysqld) || { echo "mysql_server.sh: no mysqld found" >&2; exit 77; }
    # A unix socket path holds at most 107 bytes.
    if [ ${#dir} -gt 90 ]; then
        echo "mysql_server.sh: $dir is too long for the server's socket (at most 90 bytes)" >&2
        exit 2
    fi
    if server_pid >/dev/null; then
        echo "mysql_server.sh: a server already runs in $dir; stop it first" >&2
        exit 1
    fi
    rm -rf "$dir"
    mkdir -p "$dir"
    mapfile -t common <<< "$(common_args "$mysqld")"
    extra=(); [ -z "${IRON_MYSQLD_EXTRA_ARGS:-}" ] || mapfile -t extra <<< "$(extra_args)"
    cat > "$dir/setup.sql" <<'SQL'
CREATE USER IF NOT EXISTS 'root'@'127.0.0.1' IDENTIFIED WITH mysql_native_password BY 'ironci';
GRANT ALL ON *.* TO 'root'@'127.0.0.1' WITH GRANT OPTION;
CREATE DATABASE IF NOT EXISTS iron_test;
SQL
    echo "mysql_server.sh: initialising $dir/data" >&2
    if ! "${wrapper[@]}" "$mysqld" "${common[@]}" --initialize-insecure "${extra[@]}" >&2; then
        echo "mysql_server.sh: initialisation failed:" >&2
        tail -n 30 "$dir/error.log" >&2 2>/dev/null || true
        exit 1
    fi
    timeout_s=${IRON_MYSQL_START_TIMEOUT:-180}
    ready=""
    for attempt in 1 2 3; do
        port=$(free_port)
        mapfile -t run <<< "$(run_args "$port")"
        : > "$dir/error.log"
        echo "mysql_server.sh: starting on port $port" >&2
        "${wrapper[@]}" "$mysqld" "${common[@]}" "${run[@]}" "${extra[@]}" >&2 || true
        deadline=$((SECONDS + timeout_s))
        while [ $SECONDS -lt $deadline ]; do
            if server_pid >/dev/null && port_open "$port"; then ready=1; break; fi
            # The port was taken between the choice and the bind: another one.
            if grep -q 'Do you already have another mysqld server running on port' "$dir/error.log" 2>/dev/null; then
                break
            fi
            if [ -f "$dir/mysqld.pid" ] && ! server_pid >/dev/null; then break; fi
            sleep 0.2
        done
        [ -n "$ready" ] && break
        grep -q 'Do you already have another mysqld server running on port' "$dir/error.log" 2>/dev/null || break
    done
    if [ -z "$ready" ]; then
        echo "mysql_server.sh: the server did not start:" >&2
        tail -n 30 "$dir/error.log" >&2 2>/dev/null || true
        if pid=$(server_pid); then kill -9 "$pid" 2>/dev/null || true; fi
        exit 1
    fi
    echo "IRON_MYSQL_URL=mysql://root:ironci@127.0.0.1:$port/iron_test"
    echo "IRON_MYSQL_CA=$dir/data/ca.pem" ;;
esac
