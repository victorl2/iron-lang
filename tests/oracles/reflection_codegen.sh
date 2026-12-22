#!/usr/bin/env bash
set -euo pipefail

IRONC=${1:?usage: reflection_codegen.sh /path/to/ironc /path/to/source.iron}
SOURCE=${2:?usage: reflection_codegen.sh /path/to/ironc /path/to/source.iron}
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT

cd "$WORK"
"$IRONC" build --emit-c "$SOURCE"
C_SOURCE="$WORK/.iron-build/reflection_fields.c"

test -f "$C_SOURCE"
# A field name is a short literal: static data, never built at run time (#2714).
grep -qF '.data = (char *)"id" "' "$C_SOURCE"
grep -qF '.data = (char *)"name" "' "$C_SOURCE"
grep -qE '\.id([;[:space:]=])' "$C_SOURCE"
grep -qE '\.count([;[:space:]=])' "$C_SOURCE"

if grep -qE 'fields\(|__iron_fields_|reflected_field|field_descriptor' "$C_SOURCE"; then
    echo "generated C contains a run-time reflection artifact" >&2
    exit 1
fi
