#!/bin/bash
# Runs after every job: nothing from one job is left for the next, except the tool cache.
rm -rf /runner/_work/* /runner/_work/.[!.]* /tmp/* /tmp/.[!.]* 2>/dev/null || true
exit 0
