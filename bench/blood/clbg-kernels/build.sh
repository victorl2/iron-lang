#!/bin/bash
# build.sh - build the five kernels in Iron, C and Blood into
# $CLBG_DIR/bin (default ~/.cache/iron-clbg). The C and Blood sources come
# from Blood's benchmark repository, at the commit below.
#
#   IRONC   the Iron compiler (default: ironc on PATH)
#   BLOOD   the Blood compiler (default: blood on PATH); left out if missing
#   CC      for the C programs (default: the clang of Iron's toolchain)
#   CPU     the processor all sides are built for (default: x86-64-v3 on
#           x86-64, the machine's own on arm64)
#   IRON_FLAGS  more flags for ironc, such as --no-borrow-check
#
# usage: bench/blood/clbg-kernels/build.sh
set -eu
here=$(cd "$(dirname "$0")" && pwd)
dir=${CLBG_DIR:-$HOME/.cache/iron-clbg}
IRONC=${IRONC:-ironc} BLOOD=${BLOOD:-blood}
CC=${CC:-$("$IRONC" toolchain path)/bin/clang}
commit=0e90979cd3e180ba52350dc0aea21c9154237f90
mkdir -p "$dir/bin"
dir=$(cd "$dir" && pwd) bin=$dir/bin
if [ ! -d "$dir/src" ]; then
    rm -rf "$dir/src.part"
    git init -q "$dir/src.part"
    git -C "$dir/src.part" fetch -q --depth 1 https://github.com/anomalyco/blood-benchmarks $commit
    git -C "$dir/src.part" checkout -q FETCH_HEAD
    mv "$dir/src.part" "$dir/src"
fi
src=$dir/src/benches/clbg-kernels

case $(uname -m) in
    x86_64) CPU=${CPU:-x86-64-v3} march=-march=$CPU ;;
    *) CPU=${CPU:-native} march=-mcpu=$CPU ;;
esac
sdk=
if [ "$(uname)" = Darwin ]; then sdk="-isysroot $(xcrun --show-sdk-path)"; fi

for k in nbody spectral-norm mandelbrot fannkuch-redux binary-trees; do
    name=$(echo $k | tr - _)
    # shellcheck disable=SC2086
    "$IRONC" build --release --target-cpu="$CPU" ${IRON_FLAGS:-} "$here/$name.iron" -o "$bin/$k-iron"
    # The same program with the check Blood's builds have.
    # shellcheck disable=SC2086
    "$IRONC" build --release --check-overflow --target-cpu="$CPU" ${IRON_FLAGS:-} "$here/$name.iron" -o "$bin/$k-iron-checked"
    # Blood's flags: with fused multiply-add the bitmap differs.
    contract=
    if [ $k = mandelbrot ]; then contract=-ffp-contract=off; fi
    # shellcheck disable=SC2086
    "$CC" $sdk -O3 $march $contract "$src/$k/c/main.c" -lm -o "$bin/$k-c"
    if command -v "$BLOOD" >/dev/null; then
        (cd "$src/$k" && export BLOOD_CPU=$CPU && "$BLOOD" load . &&
            "$BLOOD" build --release $name.main -o "$bin/$k-blood" &&
            "$BLOOD" build --release --lto=thin $name.main -o "$bin/$k-blood-thin")
        # The same program with wrapping integers, as Iron has them. Blood has
        # no flag for it, only an attribute of each function.
        rm -rf "$dir/wrap/$k"
        mkdir -p "$dir/wrap"
        cp -R "$src/$k" "$dir/wrap/$k"
        awk '/^(pub )?fn /{print "@overflow(wrap)"} {print}' "$src/$k/main.blood" > "$dir/wrap/$k/main.blood"
        (cd "$dir/wrap/$k" && export BLOOD_CPU=$CPU && "$BLOOD" load . &&
            "$BLOOD" build --release $name.main -o "$bin/$k-blood-wrap" &&
            "$BLOOD" build --release --lto=thin $name.main -o "$bin/$k-blood-thin-wrap")
    fi
done
echo "$bin"
