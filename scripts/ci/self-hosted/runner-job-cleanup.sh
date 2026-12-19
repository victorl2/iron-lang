#!/bin/bash
# Runs after every job: nothing from one job is left for the next, except the tool cache.
# A job's MySQL server (scripts/ci/mysql_server.sh): one job per container,
# so any mysqld here is the finished job's.
pkill -x mysqld 2>/dev/null || true
rm -rf /runner/_work/* /runner/_work/.[!.]* /tmp/* /tmp/.[!.]* 2>/dev/null || true
exit 0
