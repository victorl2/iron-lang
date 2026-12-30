#!/bin/bash
# build.sh - build the reading cells of Blood's bsqlite suite for SQLite and
# for Iron, and make their databases, in $SQLITE_CELLS_DIR (default
# ~/.cache/iron-sqlite-cells). The C program comes from Blood's benchmark
# repository and SQLite from sqlite.org, both pinned below.
#
#   IRONC   the Iron compiler (default: ironc on PATH)
#   CC      for SQLite (default: the clang of Iron's toolchain)
#   CPU     the processor both are built for (default: x86-64-v3 on x86-64,
#           the machine's own on arm64)
#
# usage: bench/blood/sqlite/build.sh
set -eu
here=$(cd "$(dirname "$0")" && pwd)
dir=${SQLITE_CELLS_DIR:-$HOME/.cache/iron-sqlite-cells}
IRONC=${IRONC:-ironc}
CC=${CC:-$("$IRONC" toolchain path)/bin/clang}
commit=0e90979cd3e180ba52350dc0aea21c9154237f90
sum=5592243caf28b2cdef41e6ab58d25d653dfc53deded8450eb66072c929f030c4
mkdir -p "$dir/bin"
dir=$(cd "$dir" && pwd) bin=$dir/bin
if [ ! -d "$dir/src" ]; then
    rm -rf "$dir/src.part"
    git init -q "$dir/src.part"
    git -C "$dir/src.part" fetch -q --depth 1 https://github.com/anomalyco/blood-benchmarks $commit
    git -C "$dir/src.part" checkout -q FETCH_HEAD
    mv "$dir/src.part" "$dir/src"
fi
if [ ! -f "$dir/sqlite.zip" ]; then
    curl -fsSL --retry 3 -o "$dir/sqlite.zip.part" https://www.sqlite.org/2024/sqlite-amalgamation-3450100.zip
    got=$( (sha256sum "$dir/sqlite.zip.part" 2>/dev/null || shasum -a 256 "$dir/sqlite.zip.part") | cut -d' ' -f1)
    if [ "$got" != $sum ]; then echo "build.sh: the archive of SQLite has the SHA-256 $got" >&2; exit 1; fi
    mv "$dir/sqlite.zip.part" "$dir/sqlite.zip"
fi
sq=$dir/sqlite-amalgamation-3450100
[ -d "$sq" ] || python3 -m zipfile -e "$dir/sqlite.zip" "$dir"

case $(uname -m) in
    x86_64) CPU=${CPU:-x86-64-v3} march=-march=$CPU ;;
    *) CPU=${CPU:-native} march=-mcpu=$CPU ;;
esac
sdk=
if [ "$(uname)" = Darwin ]; then sdk="-isysroot $(xcrun --show-sdk-path)"; fi

# SQLite with the options of Blood's run.sh, linked into the program.
# shellcheck disable=SC2086
"$CC" $sdk -O3 $march -DSQLITE_THREADSAFE=1 -DSQLITE_DEFAULT_WAL_SYNCHRONOUS=2 -DSQLITE_DEFAULT_SYNCHRONOUS=2 \
    -DSQLITE_ENABLE_FTS5 -DSQLITE_ENABLE_RTREE -DSQLITE_ENABLE_MATH_FUNCTIONS -DSQLITE_ENABLE_COLUMN_METADATA \
    -DSQLITE_DIRECT_OVERFLOW_READ -DMODE_SQLITE -I"$sq" \
    "$dir/src/benches/bsqlite/bench_cell.c" "$sq/sqlite3.c" -lm -lpthread -ldl -o "$bin/cells-sqlite"
"$IRONC" build --release --target-cpu="$CPU" "$here/sqlite_cells.iron" -o "$bin/cells-iron"
[ -f "$dir/fixtures/fix_100k_idx.db" ] || python3 "$here/fixtures.py" "$dir/fixtures"
echo "$dir"
