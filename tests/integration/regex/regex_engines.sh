#!/usr/bin/env bash
# The engine of the regex module written in Iron beside the one in C
# (regex_engines.iron, #3396): regex_engines.sh IRONC [COUNT [SEED [FLAG...]]]
set -euo pipefail
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ironc="$1"; count="${2:-20000}"; seed="${3:-1}"
shift; shift || true; shift || true
work="$(mktemp -d)"
trap 'rm -rf "${work}"' EXIT
export IRON_OFFLINE=1
"${ironc}" build --release --borrow-check=strict "$@" "${here}/regex_engines.iron" -o "${work}/engines"
"${work}/engines" "${count}" "${seed}"
