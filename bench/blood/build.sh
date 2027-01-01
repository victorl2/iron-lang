#!/bin/bash
# build.sh - build the programs of bench/blood into $BLOOD_BENCH_DIR/bin, write
# the archives the decompression cases read, and note the versions and flags in
# build.json, which capture.py copies into the receipts.
#
#   IRONC   the Iron compiler (default: ironc on PATH)
#   BLOOD   the Blood compiler (default: blood on PATH); its programs are left
#           out when there is none, and then no receipt can be written
#   CC CXX  for the C and C++ references (default: the clang of Iron's
#           toolchain, which is the one that compiles the Iron programs)
#   GO CARGO  for the Go and Rust programs of the scheduler and connection suites (default: go
#           and cargo on PATH); each is left out when there is none
#   ONE_BILLION=1  also writes the one billion rows of the challenge, 13.8 GB
#   CPU     the processor every compiler is told to build for (default:
#           x86-64-v3 on x86-64, apple-m1 on a Mac: the defaults of Blood)
#   IRON_CPU  the same for Iron alone (default: CPU)
#
# usage: bench/blood/build.sh
set -eu
here=$(cd "$(dirname "$0")" && pwd)
dir=${BLOOD_BENCH_DIR:-$HOME/.cache/iron-blood-bench}
IRONC=${IRONC:-ironc} BLOOD=${BLOOD:-blood}
src=$dir/src/blood tests=$dir/src/blood-benchmarks/benches deps=$dir/deps ws=$dir/ws
rm -rf "$dir/bin" "$dir/archives" "$dir/lz4" "$dir/build.json"
mkdir -p "$dir/bin" "$dir/archives" "$dir/lz4"
bin=$(cd "$dir/bin" && pwd)

case $(uname -sm) in
    "Darwin arm64") CPU=${CPU:-apple-m1} march=-mcpu=$CPU lib_arch=arm extra="" ;;
    "Linux x86_64") CPU=${CPU:-x86-64-v3} march=-march=$CPU lib_arch=x86 extra=-mpclmul ;;
    *) echo "build.sh: only macOS on arm64 and Linux on x86-64" >&2; exit 1 ;;
esac
IRON_CPU=${IRON_CPU:-$CPU}
toolchain=$(ls -d "$HOME"/.iron/toolchain/*/bin 2>/dev/null | sort -V | tail -1 || true)
[ -n "$toolchain" ] || [ -n "${CC:-}" ] || { echo "build.sh: no Iron toolchain (scripts/toolchain/install.sh); set CC and CXX" >&2; exit 1; }
CC=${CC:-$toolchain/clang}
CXX=${CXX:-$CC --driver-mode=g++}
if [ "$(uname -s)" = Darwin ]; then
    SDKROOT=$(xcrun --show-sdk-path)
    export SDKROOT
    "$CC" -O2 -Wall "$here/sampler_macos.c" -o "$bin/sampler_macos"
fi

# json_stream, floats and the others are what a program would be: a release
# build, for the processor the others are built for.
for p in log_search json_filter json_filter_modes json_stream json_stream_modes json_typed floats csv_fold csv_count zlib_files lz4_files image_files scheduler one_billion_rows; do
    "$IRONC" build --release --target-cpu="$IRON_CPU" "$here/$p.iron" -o "$bin/iron_$p"
done

# A workspace with a copy of the standard library: workspace NAME MEMBER...
workspace() {
    rm -rf "${ws:?}/$1"
    mkdir -p "$ws/$1"
    cp -R "$src/std" "$ws/$1/std"
    local name=$1 list='"std"' m
    shift
    for m in "$@"; do list="$list, \"$m\""; done
    printf 'Workspace {\n    members: [%s]\n}\n' "$list" > "$ws/$name/workspace.blood"
}
blood_build() {   # workspace module output [flag...]
    (cd "$ws/$1" && shift && "$BLOOD" build "$1" --release "${@:3}" -o "$bin/$2")
}
if command -v "$BLOOD" >/dev/null; then
    export BLOOD_CPU=$CPU
    # The flags are those of Blood's own runs: json and floats with
    # --lto=thin, zlib and the tools with --release.
    workspace json jsonbench bench_json
    mkdir -p "$ws/json/jsonbench" "$ws/json/bench_json"
    cp "$src/bench/jsonbench/schema.blood" "$src/bench/jsonbench/codecs.blood" "$ws/json/jsonbench/"
    printf 'Package {\n    name: "jsonbench"\n    src: "."\n}\n' > "$ws/json/jsonbench/package.blood"
    cp "$tests"/json/blood/*.blood "$ws/json/bench_json/"
    rm -rf "$ws/float" && mkdir -p "$ws/float" && cp "$tests"/float-url/float/blood/* "$ws/float/"
    workspace zlib bench
    mkdir -p "$ws/zlib/bench" && cp "$tests"/zlib/blood/*.blood "$ws/zlib/bench/"
    workspace lz4 pkg/lz4 bench
    mkdir -p "$ws/lz4/pkg" "$ws/lz4/bench"
    cp -R "$src/pkg/lz4" "$ws/lz4/pkg/lz4" && cp "$tests"/lz4/blood/*.blood "$ws/lz4/bench/"
    rm -rf "$ws/sched" && mkdir -p "$ws/sched" && cp "$tests"/scheduler/blood/*.blood "$ws/sched/"
    workspace rows brc
    cp -R "$src/bench/1brc" "$ws/rows/brc"
    workspace tools pkg/regex pkg/walk pkg/verify pkg/binfmt pkg/tar apps/bgrep apps/bjq apps/bdev apps/bbench
    mkdir -p "$ws/tools/pkg" "$ws/tools/apps"
    for p in regex walk verify binfmt tar; do cp -R "$src/pkg/$p" "$ws/tools/pkg/$p"; done
    for p in bgrep bjq bdev bbench; do cp -R "$src/apps/$p" "$ws/tools/apps/$p"; done
    # The drivers of the csv suite ask for things 0.0.25 has under other names,
    # and print their own times, which no two runs have alike.
    workspace csv pkg/csv apps/bcsv csvbench_fold
    mkdir -p "$ws/csv/pkg" "$ws/csv/apps" "$ws/csv/csvbench_fold"
    cp -R "$src/pkg/csv" "$ws/csv/pkg/csv" && cp -R "$src/apps/bcsv" "$ws/csv/apps/bcsv"
    cp "$tests"/csv/blood/csvbench_fold/*.blood "$ws/csv/csvbench_fold/"
    sed -i.orig -e 's/std\.sys\.SystemClock/std.sys.Clock.Live/' -e 's/ line=\${out_line} med_ns=.*passes=\${raw_str}//' \
        "$ws/csv/csvbench_fold/main.blood" && rm "$ws/csv/csvbench_fold/main.blood.orig"
    workspace controls controls
    cp -R "$here/blood" "$ws/controls/controls"
    workspace image 'pkg/**' bench
    mkdir -p "$ws/image/pkg" "$ws/image/bench"
    for p in image color abi verify; do cp -R "$src/pkg/$p" "$ws/image/pkg/$p"; done
    cp "$tests"/image/blood/*.blood "$ws/image/bench/"
    (cd "$ws/json" && "$BLOOD" load .)
    (cd "$ws/float" && "$BLOOD" load .)
    for w in zlib csv lz4 rows image tools controls; do (cd "$ws/$w" && "$BLOOD" load --stage-only .); done
    blood_build json bench_json.main blood-json-thin --lto=thin
    blood_build float float_bench.main float_blood_thin --lto=thin
    blood_build zlib zdriver.main zlib-blood
    blood_build csv csvbench_fold.main csv_blood_fold --lto=thin
    blood_build csv bcsv.main bcsv --lto=thin
    blood_build lz4 lz4bench.main lz4-blood
    blood_build image imgbench.main image-blood
    blood_build sched bench.sched.main sched-blood
    blood_build rows brc.main 1brc-blood --lto=thin
    blood_build tools bgrep.main bgrep
    blood_build tools bjq.main bjq
    blood_build tools bbench.main bbench
    blood_build controls controls.main blood_controls
else
    echo "build.sh: no Blood compiler ($BLOOD): its programs are not built" >&2
fi

lib=$deps/libdeflate-1.27
"$CC" -O3 -DNDEBUG $march -I"$lib" "$tests/zlib/c/main.c" "$lib"/lib/*.c "$lib/lib/$lib_arch"/*.c -o "$bin/zlib-libdeflate"
lz4=$deps/lz4-1.10.0/lib
"$CC" -O3 $march -DNDEBUG -I"$lz4" "$tests/lz4/c/main.c" "$lz4"/lz4.c "$lz4"/lz4frame.c "$lz4"/lz4hc.c "$lz4"/xxhash.c -o "$bin/lz4-c"
# The program for pictures has all of its libraries in it, built here for the
# same processor as the rest (libjpeg-turbo needs cmake, and nasm on x86-64).
pic=$deps/picture
if [ ! -f "$pic/lib/libwebp.a" ]; then
    (
        export CC CFLAGS="-O3 $march -DNDEBUG"
        # zlib 1.3 takes macOS for the system before it, which had no fdopen.
        [ "$(uname -s)" != Darwin ] || CFLAGS="$CFLAGS -Dfdopen=fdopen"
        cd "$deps/zlib-1.3" && ./configure --static --prefix="$pic" && make -j4 install &&
        cd "$deps/libpng-1.6.43" && CPPFLAGS=-I$pic/include LDFLAGS=-L$pic/lib ./configure --disable-shared --prefix="$pic" && make -j4 install &&
        cd "$deps/libjpeg-turbo-2.1.5.1" && cmake -S . -B out -DCMAKE_BUILD_TYPE=Release -DCMAKE_POLICY_VERSION_MINIMUM=3.5 -DENABLE_SHARED=OFF \
            -DWITH_JPEG8=ON -DREQUIRE_SIMD=ON -DCMAKE_INSTALL_PREFIX="$pic" -DCMAKE_INSTALL_LIBDIR="$pic/lib" && cmake --build out -j4 --target install &&
        cd "$deps/libwebp-1.3.2" && ./configure --disable-shared --prefix="$pic" && make -j4 install
    ) > "$deps/picture.log" 2>&1 || { tail -20 "$deps/picture.log" >&2; exit 1; }
fi
"$CC" -O3 -DNDEBUG $march -I"$pic/include" "$tests/image/c/main.c" "$pic"/lib/lib{png16,jpeg,webp,sharpyuv,z}.a -lm -lpthread -o "$bin/image-c"
$CXX -O3 -std=c++17 $march -DUSE_FAST_FLOAT -I"$deps" "$tests/float-url/float/cpp/main.cpp" -o "$bin/float_fast_float"
$CXX -O3 -std=c++17 $march $extra -flto=thin -fuse-ld=lld -DSIMDJSON_EXCEPTIONS=0 -I"$deps/simdjson" \
    "$tests/json/cpp/simdjson_bench.cpp" "$deps/simdjson/simdjson.cpp" -o "$bin/simdjson_bench"
"$CC" -O3 $march $extra -flto=thin -fuse-ld=lld -I"$deps/yyjson" \
    "$tests/json/c/yyjson_bench.c" "$deps/yyjson/yyjson.c" -o "$bin/yyjson_bench"
cp "$deps/tools/rg" "$deps/tools/jq" "$bin/"
# csv: the Rust programs of the suite, without their times too.
rm -rf "$ws/csv-rust" && mkdir -p "$ws" && cp -R "$tests/csv" "$ws/csv-rust"
sed -i.orig -e 's/ line={} med_ns={} min_ns={} max_ns={} passes={}"/"/' -e 's/, r\.hash, r\.line, med_ns.*$/, r.hash/' "$ws/csv-rust/common/src/lib.rs"
(cd "$ws/csv-rust" && export RUSTFLAGS="-C target-cpu=$CPU" &&
    cargo build -q --locked --release --bin rust_csv_core --bin rust_csv_cli)
cp "$ws/csv-rust/target/release/rust_csv_core" "$bin/csv_rust_core"
cp "$ws/csv-rust/target/release/rust_csv_cli" "$bin/csv_rust_cli"
# The scheduler programs, with the flags of Blood's run.sh of the suite.
if [ "$(uname -s)" = Linux ]; then
    GO=${GO:-go} CARGO=${CARGO:-cargo} sched=$tests/scheduler
    "$CC" -std=c11 -D_GNU_SOURCE -O3 $march -pthread "$sched"/c/common.c "$sched"/c/main.c "$sched"/c/workloads_[rs].c -o "$bin/sched-c"
    if command -v "$GO" >/dev/null; then
        (cd "$sched/go" && GOAMD64=${CPU#x86-64-} "$GO" build -trimpath -buildvcs=false -o "$bin/sched-go" .)
    fi
    if command -v "$CARGO" >/dev/null; then
        (cd "$sched/rust" && CARGO_TARGET_DIR="$ws/sched-rust" RUSTFLAGS="-C target-cpu=$CPU -C linker=$CC" "$CARGO" build --release --locked)
        cp "$ws/sched-rust/release/scheduler-bench" "$bin/sched-rust"
    fi
fi

# The one billion row challenge: Blood's C program and its generator, which
# writes the same rows every time, and the fastest C program, made to give its
# memory back before it ends, so that all of its work is counted.
if [ "$(uname -s)" = Linux ]; then
    brc=$src/bench/1brc fastest=$dir/src/1brc-austindonisan/1brc.c
    "$CC" -O3 $march -flto -fuse-ld=lld -pthread "$brc/c_1brc.c" -lm -o "$bin/1brc-c"
    grep -q '^#define UNMAP false$' "$fastest"
    sed 's/^#define UNMAP false$/#define UNMAP true/' "$fastest" > "$ws/1brc-fastest.c"
    "$CC" -std=c17 $march -Ofast "$ws/1brc-fastest.c" -o "$bin/1brc-c-fastest"
    "$CC" -O3 -pthread "$brc/gen_1brc.c" -lm -o "$bin/1brc-gen"
    rows() {   # count file sha256
        [ -f "$dir/data/$2" ] || { "$bin/1brc-gen" "$1" "$dir/data/$2.part" >&2 && mv "$dir/data/$2.part" "$dir/data/$2"; }
        [ -z "$3" ] || echo "$3  $dir/data/$2" | sha256sum -c --quiet
    }
    rows 10000000 1brc-10m.txt 0de3aa2d1b7db27e4e7fd0830474b0f7ed10a5b2c776fe82e9107b019d65d64e
    if [ "${ONE_BILLION:-0}" = 1 ]; then
        rows 1000000000 1brc-1b.txt ""
        "$bin/1brc-c" "$dir/data/1brc-1b.txt" | cmp - "$brc/expected_1b.out"
    fi
fi

# The connection suite, with the flags of its BUILD.md.
if [ "$(uname -s)" = Linux ]; then
    conns=$tests/http-c10k
    "$IRONC" build --release --target-cpu="$IRON_CPU" "$here/connections.iron" -o "$bin/conn-iron"
    "$CC" -std=c11 -O3 $march -flto=thin -pthread "$conns/c-epoll/main.c" -o "$bin/conn-c"
    if command -v "$BLOOD" >/dev/null; then
        (cd "$src/bench/concurrency-arena" && BLOOD=$BLOOD sh build.sh "$bin/conn-blood")
    fi
    if command -v "$GO" >/dev/null; then
        (cd "$conns/go" && GOAMD64=${CPU#x86-64-} "$GO" build -trimpath -ldflags="-s -w" -o "$bin/conn-go" .)
    fi
    if command -v "$CARGO" >/dev/null; then
        for m in mio tokio; do
            (cd "$conns/rust-$m" && CARGO_TARGET_DIR="$ws/conn-$m" CARGO_PROFILE_RELEASE_LTO=thin CARGO_PROFILE_RELEASE_CODEGEN_UNITS=1 \
                RUSTFLAGS="-C target-cpu=$CPU -C linker=$CC" "$CARGO" build --release --locked)
            cp "$(find "$ws/conn-$m/release" -maxdepth 1 -type f -perm -u+x | head -1)" "$bin/conn-$m"
        done
    fi
fi

# The archives, and the proof that every compressor's output is the input again:
# libdeflate and Python's zlib read what the others write.
check=$dir/roundtrip
for level in 1 6 9; do
    for p in "iron_zlib_files zc" "iron_zlib_files zcs" "zlib-blood zc"; do
        [ -x "$bin/${p% *}" ] || continue
        rm -rf "$check" && mkdir -p "$check"
        "$bin/${p% *}" "${p#* }" 1 $level "$check" "$dir"/data/silesia/* > "$check/log" 2>&1
        "$bin/zlib-libdeflate" vz 1 $level "$check" "$dir"/data/silesia/*
        python3 - "$check" "$dir"/data/silesia/* <<'PY'
import sys, zlib
for i, name in enumerate(sys.argv[2:]):
    if zlib.decompress(open(f"{sys.argv[1]}/b{i}.zz", "rb").read()) != open(name, "rb").read():
        sys.exit(f"build.sh: the stream of {name} is not the file")
PY
    done
done
# lz4: liblz4 writes the blocks and frames that are decompressed, and reads
# the ones the others write. Iron's have to be liblz4's, byte for byte.
"$bin/lz4-c" dump_c 1 "$dir/lz4" "$dir"/data/silesia/*
for p in iron_lz4_files lz4-blood; do
    [ -x "$bin/$p" ] || continue
    rm -rf "$check" && mkdir -p "$check"
    for mode in bc fc; do "$bin/$p" $mode 1 "$check" "$dir"/data/silesia/* > "$check/log" 2>&1; done
    "$bin/lz4-c" verify_b 1 "$check" "$dir"/data/silesia/*
    "$bin/lz4-c" verify_f 1 "$check" "$dir"/data/silesia/*
    [ $p = iron_lz4_files ] || continue
    for i in 0 1 2 3 4 5 6 7 8 9 10 11; do
        cmp "$check/b$i.lz4b" "$dir/lz4/cb$i.lz4b"
        cmp "$check/f$i.lz4" "$dir/lz4/cf$i.lz4"
    done
done
rm -rf "$check"
"$bin/zlib-libdeflate" zc 1 6 "$dir/archives" "$dir"/data/silesia/*

# The pictures, which Blood's C program draws and writes with the libraries.
mkdir -p "$dir/image"
"$bin/image-c" gen "$dir/image" 2> /dev/null
(cd "$dir/image" && if command -v sha256sum >/dev/null; then sha256sum -c --quiet "$here/IMAGE_SHA256SUMS"; else shasum -a 256 -c --quiet "$here/IMAGE_SHA256SUMS"; fi) ||
    { echo "build.sh: the pictures are not those of Blood's receipt" >&2; exit 1; }
# What each program writes as PNG is read by libpng, and has to be the picture.
for f in photo_4k ui_4k; do
    want=$("$bin/image-c" dec 1 - "$dir/image/$f.png")
    "$bin/iron_image_files" png-e 1 "$dir/image/$f.rgba" "$dir/image/iron.out" > /dev/null 2>&1
    [ ! -x "$bin/image-blood" ] || "$bin/image-blood" enc_png 1 "$dir/image/blood.out" "$dir/image/$f.rgba" > /dev/null 2>&1
    for p in iron blood; do
        [ -f "$dir/image/$p.out" ] || continue
        [ "$("$bin/image-c" dec 1 - "$dir/image/$p.out")" = "$want" ] || { echo "build.sh: the $f.png of $p is another picture" >&2; exit 1; }
        rm "$dir/image/$p.out"
    done
done
# JPEG: the pixels Iron reads are those of libjpeg-turbo, and so are the files
# it writes, byte for byte.
for s in 420 444; do
    f=$dir/image/photo_4k_${s}_q85.jpg
    "$bin/image-c" dec_lossy 1 "$dir/image/c.out" "$f" > /dev/null
    "$bin/iron_image_files" jpeg 1 "$f" "$dir/image/iron.out" > /dev/null
    cmp "$dir/image/c.out" "$dir/image/iron.out"
    [ $s = 420 ] && mode=enc_jpg420_85 || mode=enc_jpg85
    "$bin/image-c" $mode 1 "$dir/image/c.out" "$dir/image/photo_4k.rgba" > /dev/null 2>&1
    "$bin/iron_image_files" jpeg-e-$s 1 "$dir/image/photo_4k.rgba" "$dir/image/iron.out" > /dev/null 2>&1
    cmp "$dir/image/c.out" "$dir/image/iron.out"
    rm "$dir/image/c.out" "$dir/image/iron.out"
done
# WebP: the pixels are those of libwebp, and so are those of the lossless
# files, which are not the same for each program.
"$bin/image-c" dec_lossy 1 "$dir/image/c.out" "$dir/image/photo_4k_vp8_q80.webp" > /dev/null
"$bin/iron_image_files" webp 1 "$dir/image/photo_4k_vp8_q80.webp" "$dir/image/iron.out" > /dev/null
cmp "$dir/image/c.out" "$dir/image/iron.out"
want=$("$bin/image-c" dec 1 - "$dir/image/ui_4k_vp8l.webp")
[ "$("$bin/iron_image_files" webp-l 1 "$dir/image/ui_4k_vp8l.webp")" = "$want" ] || { echo "build.sh: Iron reads another picture from ui_4k_vp8l.webp" >&2; exit 1; }
"$bin/image-c" enc_webp 1 "$dir/image/c.out" "$dir/image/ui_4k.rgba" > /dev/null 2>&1
"$bin/iron_image_files" webp-e 1 "$dir/image/ui_4k.rgba" "$dir/image/iron.out" > /dev/null 2>&1
[ ! -x "$bin/image-blood" ] || "$bin/image-blood" enc_webp 1 "$dir/image/blood.out" "$dir/image/ui_4k.rgba" > /dev/null 2>&1
for p in c iron blood; do
    [ -f "$dir/image/$p.out" ] || continue
    [ "$("$bin/image-c" dec 1 - "$dir/image/$p.out")" = "$want" ] || { echo "build.sh: the lossless WebP of $p is another picture" >&2; exit 1; }
    echo "build.sh: the screenshot as lossless WebP of $p: $(wc -c < "$dir/image/$p.out") bytes"
    rm "$dir/image/$p.out"
done

iron_version=$("$IRONC" --version | sed -n '1s/^ironc //p')
IRON_VERSION=$iron_version C_VERSION=$("$CC" --version | sed -n 1p) MARCH=$march CPU=$CPU IRON_CPU=$IRON_CPU \
RUST_VERSION=$(rustc --version) BLOOD_VERSION=$("$BLOOD" --version 2>/dev/null || true) python3 - "$dir/build.json" <<'PY'
import json, os, re, sys
e = os.environ
c = re.search(r"version (\S+)", e["C_VERSION"])[1]
json.dump({"iron_version": e["IRON_VERSION"].split()[0], "cpu": e["CPU"], "iron_cpu": e["IRON_CPU"], "march": e["MARCH"],
           "versions": {"iron": e["IRON_VERSION"], "blood": e["BLOOD_VERSION"].removeprefix("blood "), "c": f"clang {c}",
                        "bbench": "bbench of Blood 0.0.25", "libdeflate": "1.27", "liblz4": "1.10.0", "libpng": "1.6.43 with zlib 1.3", "libjpeg-turbo": "2.1.5.1", "libwebp": "1.3.2", "fast_float": "9.0.1", "simdjson": "5.4.1", "yyjson": "0.13.0",
                        "ripgrep": "16.0.0", "jq": "1.8.2", "csv": "1.4.0", "csv-core": "0.1.13",
                        "rust": e["RUST_VERSION"]}}, open(sys.argv[1], "w"), indent=1)
PY
