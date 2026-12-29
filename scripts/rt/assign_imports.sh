#!/bin/bash
# assign_imports.sh - decide which system DLL the Windows runtime imports
# each symbol from (called by build_windows_bundle.sh).
#
# usage: scripts/rt/assign_imports.sh <work-dir> <dll>...
#   Reads  <work-dir>/needed.txt         the symbols to import, one a line
#          <work-dir>/<dll>.exports      what each DLL exports, one a line
#   Writes <work-dir>/<dll>.syms         the symbols taken from that DLL
#          <work-dir>/unresolved.txt     the symbols no listed DLL exports
#
# A symbol comes from the first DLL of the list that exports it, with
# kernel32 after all the others wherever it is listed. The kernel32.dll of a
# newer Windows also exports functions that belong to another DLL
# (timeBeginPeriod and timeEndPeriod of winmm, the registry functions of
# advapi32). Taken from there, a program does not run where kernel32 has
# only its own functions: Wine, or an older Windows (#1813). The DLL that
# documents such a function exports it on all of them. Looking at kernel32
# last takes nothing from it that is its own: of Wine's DLLs, every name that
# both kernel32 and another of the list export belongs to the other.
set -euo pipefail
export LC_ALL=C
if [ $# -lt 2 ]; then
    sed -n '2,19p' "$0" | sed 's/^# \{0,1\}//' >&2
    exit 2
fi
work=$1
shift

order=() kernel32=
for d in "$@"; do
    if [ "$d" = kernel32 ]; then kernel32=1; else order+=("$d"); fi
done
[ -z "$kernel32" ] || order+=(kernel32)

left="$work/unresolved.txt"
sort -u "$work/needed.txt" > "$left"
for d in "${order[@]}"; do
    sort -u "$work/$d.exports" > "$work/exports.sorted"
    comm -12 "$left" "$work/exports.sorted" > "$work/$d.syms"
    comm -23 "$left" "$work/exports.sorted" > "$left.next"
    mv "$left.next" "$left"
    # Printed so that a build log says where the choice mattered.
    if [ -n "$kernel32" ] && [ "$d" != kernel32 ]; then
        sort -u "$work/kernel32.exports" | comm -12 - "$work/$d.syms" \
            | sed "s/.*/   & from $d.dll (kernel32.dll exports it too)/"
    fi
done
rm -f "$work/exports.sorted"
