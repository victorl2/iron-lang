#!/usr/bin/env bash
# Keep a single interpreter for the whole corpus (#1848).
set -eu
command -v python3 >/dev/null 2>&1 || { echo "borrow_cache_corpus OK (skipped: no python3)"; exit 0; }
exec python3 "$(dirname "$0")/borrow_cache_corpus.py" "$@"
