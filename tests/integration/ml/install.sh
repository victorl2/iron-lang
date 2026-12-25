#!/bin/sh
# install.sh IRONC IRON SRC_DIR -- the ml backend is installed on first use
# (issue #1168), here from a local mirror of fakes: a LibTorch archive and
# bridge tarballs with the layout and manifests of the real ones, served
# by file:// URLs, a libtorch.pin naming them, and a build_backend.sh that
# stands in for the CMake build. Builds stop after the C (--emit-c), so
# nothing is linked against the fake bridge.
#
# Covers: first use installs; the second use downloads nothing; a checksum
# mismatch fails and leaves nothing behind; parallel builds install once;
# a package of another ABI is reinstalled; offline mode fails with the
# command to run; no prebuilt bridge, or one with other operators, builds
# from source; `auto` with a new driver, an old one and none (a stub
# libcuda); `[ml] backend` of iron.toml; `iron ml status/install/remove`;
# the cuDNN a CUDA package installs from NVIDIA's wheel (#2811):
# downloaded with it and announced, its libraries beside LibTorch's, a
# checksum mismatch, a wheel without cuDNN's parts, a package without it
# reinstalled, status and remove; NVRTC's builtins the same way
# (#2835): downloaded with it and announced, only libnvrtc-builtins taken
# and put beside LibTorch's libraries, a checksum mismatch, a wheel of
# another CUDA version, a package without them reinstalled, and status
# saying whether the operators compiled on the device are available.
set -u
IRONC=$1
IRON=$2
SRC=$3
if ! command -v python3 >/dev/null 2>&1; then
    echo "ml_install SKIP: python3 makes the fake archives"
    exit 77
fi
WORK=$(mktemp -d "${TMPDIR:-/tmp}/iron-ml-install-XXXXXX")
trap 'rm -rf "$WORK"' EXIT
fails=0
fail() { echo "FAIL $*"; fails=$((fails + 1)); }

# The toolchain stays where it is; HOME, the caches and the lib directory
# are the test's own.
TC=$("$IRONC" toolchain path 2>/dev/null) || { echo "ml_install SKIP: no toolchain"; exit 77; }
IRON_TOOLCHAIN=$TC
HOME="$WORK/home"
IRON_CACHE_DIR="$WORK/cache"
export IRON_TOOLCHAIN HOME IRON_CACHE_DIR
unset IRON_ML_BACKEND IRON_OFFLINE IRON_ML_URL
mkdir -p "$HOME"
host=$("$IRONC" toolchain info | sed -n 's/^host //p')
version=$("$IRONC" --version | sed -n '1s/^ironc \([^ ]*\).*/\1/p')
abi=$(sed -n 's/^#define IRON_ML_ABI_VERSION \([0-9]*\).*/\1/p' "$SRC/src/stdlib/iron_ml_abi.h")
ops=$(sed -n 's/^#define IRON_ML_OPS_DIGEST "\(.*\)".*/\1/p' "$SRC/src/stdlib/iron_ml_ops_abi.h")
sha() { if command -v sha256sum >/dev/null 2>&1; then sha256sum "$1" | awk '{print $1}'; else shasum -a 256 "$1" | awk '{print $1}'; fi; }

LIB="$WORK/lib"
mkdir -p "$LIB/ml"
for e in "$SRC/src"/*; do
    [ "$(basename "$e")" = ml ] || ln -s "$e" "$LIB/$(basename "$e")"
done
IRON_LIB_DIR=$LIB
export IRON_LIB_DIR

MIRROR="$WORK/mirror"
mkdir -p "$MIRROR/torch" "$MIRROR/bridges" "$WORK/empty"
# torch FLAVOR [EXTRA]: a LibTorch archive (EXTRA changes its bytes).
torch() {
    rm -rf "$WORK/t" && mkdir -p "$WORK/t/libtorch/lib" "$WORK/t/libtorch/include"
    echo "2.15.0+$1" > "$WORK/t/libtorch/build-version"
    echo "fake libtorch $1 ${2:-}" > "$WORK/t/libtorch/lib/libtorch_fake.so"
    # A CUDA archive holds libnvrtc and not its builtins (#2835).
    case "$1" in cu*) echo "the archive's libnvrtc" > "$WORK/t/libtorch/lib/libnvrtc.so.13" ;; esac
    rm -f "$MIRROR/torch/libtorch-$1.zip"
    (cd "$WORK/t" && python3 -m zipfile -c "$MIRROR/torch/libtorch-$1.zip" libtorch)
}
manifest() {  # manifest FLAVOR OPS
    printf 'iron-ml-backend 1\nbridge-abi %s\nops-digest %s\nlibtorch 2.15.0+%s\nbackend cpu\nflavor %s\nhost %s\nbridge lib/libiron_ml_bridge.so\nlibtorch-lib libtorch/lib\n' \
        "$abi" "$2" "$1" "$1" "$host"
}
# bridge FLAVOR [OPS]: the release asset and its .sha256.
bridge() {
    name="iron-ml-bridge-$version-$host-$1-abi$abi"
    rm -rf "$WORK/b" && mkdir -p "$WORK/b/$name/lib"
    manifest "$1" "${2:-$ops}" > "$WORK/b/$name/manifest.txt"
    echo "fake bridge $1" > "$WORK/b/$name/lib/libiron_ml_bridge.so"
    tar -czf "$MIRROR/bridges/$name.tar.gz" -C "$WORK/b" "$name"
    sha "$MIRROR/bridges/$name.tar.gz" > "$MIRROR/bridges/$name.tar.gz.sha256"
}
# cudnn_wheel [EXTRA [GRAPH]]: a wheel with the layout of NVIDIA's
# nvidia-cudnn-cu13 (EXTRA changes its bytes; GRAPH is the name of the part
# the front library loads first, libcudnn_graph.so.9 unless given).
cudnn_wheel() {
    rm -rf "$WORK/w" && mkdir -p "$WORK/w/nvidia/cudnn/lib" "$WORK/w/nvidia_cudnn_cu13-9.26.0.51.dist-info/licenses"
    for l in libcudnn.so.9 "${2:-libcudnn_graph.so.9}" libcudnn_ops.so.9; do
        echo "fake $l ${1:-}" > "$WORK/w/nvidia/cudnn/lib/$l"
    done
    echo "fake licence" > "$WORK/w/nvidia_cudnn_cu13-9.26.0.51.dist-info/licenses/License.txt"
    mkdir -p "$MIRROR/cudnn"
    rm -f "$MIRROR/cudnn/cudnn.whl"
    (cd "$WORK/w" && python3 -m zipfile -c "$MIRROR/cudnn/cudnn.whl" nvidia nvidia_cudnn_cu13-9.26.0.51.dist-info)
}
# nvrtc_wheel [EXTRA [BUILTINS]]: a wheel with the layout of NVIDIA's
# nvidia-cuda-nvrtc (EXTRA changes its bytes; BUILTINS is the name of its
# builtins library, libnvrtc-builtins.so.13.2 unless given).
nvrtc_wheel() {
    rm -rf "$WORK/n" && mkdir -p "$WORK/n/nvidia/cu13/lib" "$WORK/n/nvidia/cu13/include" "$WORK/n/nvidia_cuda_nvrtc-13.2.86.dist-info/licenses"
    echo "fake builtins ${1:-}" > "$WORK/n/nvidia/cu13/lib/${2:-libnvrtc-builtins.so.13.2}"
    echo "the wheel's libnvrtc" > "$WORK/n/nvidia/cu13/lib/libnvrtc.so.13"
    echo "header" > "$WORK/n/nvidia/cu13/include/nvrtc.h"
    echo "fake CUDA licence" > "$WORK/n/nvidia_cuda_nvrtc-13.2.86.dist-info/licenses/License.txt"
    mkdir -p "$MIRROR/nvrtc"
    rm -f "$MIRROR/nvrtc/nvrtc.whl"
    (cd "$WORK/n" && python3 -m zipfile -c "$MIRROR/nvrtc/nvrtc.whl" nvidia nvidia_cuda_nvrtc-13.2.86.dist-info)
}
torch cpu
torch cu132
cudnn_wheel
nvrtc_wheel
bridge cpu
bridge cu132 0000000000000000
for f in cpu cu132; do
    z="$MIRROR/torch/libtorch-$f.zip"
    echo "$host $f 2.15.0 file://$z $(sha "$z") $(wc -c < "$z" | tr -d ' ')"
done > "$LIB/ml/libtorch.pin"
wh="$MIRROR/cudnn/cudnn.whl"
echo "cudnn $host cu132 9.26.0.51 file://$wh $(sha "$wh") $(wc -c < "$wh" | tr -d ' ')" >> "$LIB/ml/libtorch.pin"
nw="$MIRROR/nvrtc/nvrtc.whl"
echo "nvrtc $host cu132 13.2.86 file://$nw $(sha "$nw") $(wc -c < "$nw" | tr -d ' ')" >> "$LIB/ml/libtorch.pin"
cat > "$LIB/ml/build_backend.sh" <<EOF
#!/bin/sh
# Stands in for the CMake build: a package from the archive and a manifest.
echo "\$*" >> "$WORK/source-builds.log"
while [ \$# -gt 0 ]; do
    case "\$1" in --flavor) f=\$2; shift 2 ;; --archive) a=\$2; shift 2 ;; --prefix) p=\$2; shift 2 ;; *) shift ;; esac
done
mkdir -p "\$p/lib" && (cd "\$p" && python3 -m zipfile -e "\$a" .) || exit 1
printf 'iron-ml-backend 1\nbridge-abi $abi\nops-digest $ops\nlibtorch 2.15.0+%s\nflavor %s\nhost $host\nbridge lib/libiron_ml_bridge.so\n' "\$f" "\$f" > "\$p/manifest.txt"
echo built > "\$p/lib/libiron_ml_bridge.so"
EOF
IRON_ML_URL="file://$MIRROR/bridges/"
export IRON_ML_URL

mkdir -p "$WORK/prog"
printf 'import ml\n\nfunc main() {\n    println("ml")\n}\n' > "$WORK/prog/p.iron"
build() {  # build LOG [ironc flags]: --emit-c of the program
    log=$1
    shift
    (cd "$WORK/prog" && "$IRONC" build --emit-c "$@" p.iron) > "$WORK/$log" 2>&1
}
PKG="$HOME/.iron/ml/libtorch-2.15.0-cpu-abi$abi"
CU="$HOME/.iron/ml/libtorch-2.15.0-cu132-abi$abi"
leftovers() {  # nothing half-done: staging, stale packages, partial downloads
    ls -a "$HOME/.iron/ml" "$IRON_CACHE_DIR/downloads" 2>/dev/null | grep -E '^\.staging-|\.stale-|\.part$|\.sha256-'
}

# 1. First use installs: the bridge and LibTorch are downloaded, verified,
#    unpacked, and the package says where it came from.
IRON_ML_BACKEND=cpu
export IRON_ML_BACKEND
if build first.log; then
    grep -q "downloading the ml bridge" "$WORK/first.log" || fail "first use: no bridge download"
    grep -q "downloading LibTorch 2.15.0 cpu" "$WORK/first.log" || fail "first use: no LibTorch download"
    grep -q "installed in $PKG (prebuilt bridge)" "$WORK/first.log" || fail "first use: no install line"
    grep -q "^installed prebuilt file://" "$PKG/manifest.txt" || fail "first use: manifest has no source"
    [ -f "$PKG/libtorch/lib/libtorch_fake.so" ] || fail "first use: LibTorch not unpacked"
    [ -f "$PKG/lib/libiron_ml_bridge.so" ] || fail "first use: bridge not unpacked"
    [ -f "$WORK/prog/.iron-build/p.c" ] || fail "first use: the build did not go on"
else
    fail "first use: build"
fi
[ -z "$(leftovers)" ] || fail "first use left $(leftovers)"
cat "$WORK/first.log"

# 2. The second use downloads nothing: the mirror is gone.
mv "$MIRROR" "$MIRROR.off"
build second.log || fail "second use: build"
grep -q "downloading\|install" "$WORK/second.log" && fail "second use: $(cat "$WORK/second.log")"
mv "$MIRROR.off" "$MIRROR"
# Reinstalling a removed package takes the archives from the cache.
rm -rf "$PKG"
build cached.log && grep -q "installed in $PKG (prebuilt bridge)" "$WORK/cached.log" &&
    ! grep -q "iron: downloading" "$WORK/cached.log" || { fail "cached archives"; cat "$WORK/cached.log"; }

# 3. Checksum mismatch: the bridge (wrong sidecar), then LibTorch (other
#    bytes than the pin): the build fails and nothing is left behind.
IRON_ML_BACKEND=cu132
cu_asset="$MIRROR/bridges/iron-ml-bridge-$version-$host-cu132-abi$abi.tar.gz"
cp "$cu_asset.sha256" "$WORK/cu.sha256"
echo 0000000000000000000000000000000000000000000000000000000000000000 > "$cu_asset.sha256"
if build badbridge.log; then fail "bridge checksum: build succeeded"; fi
grep -q "checksum mismatch for iron-ml-bridge" "$WORK/badbridge.log" || { fail "bridge checksum: message"; cat "$WORK/badbridge.log"; }
cp "$WORK/cu.sha256" "$cu_asset.sha256"
cp "$MIRROR/torch/libtorch-cu132.zip" "$WORK/cu132.zip"
torch cu132 tampered
if build badtorch.log; then fail "LibTorch checksum: build succeeded"; fi
grep -q "checksum mismatch for libtorch-cu132.zip" "$WORK/badtorch.log" || { fail "LibTorch checksum: message"; cat "$WORK/badtorch.log"; }
[ -e "$CU" ] && fail "checksum mismatch left $CU"
[ -e "$IRON_CACHE_DIR/downloads/libtorch-cu132.zip" ] && fail "checksum mismatch left the archive in the cache"
[ -z "$(leftovers)" ] || fail "checksum mismatch left $(leftovers)"
cp "$WORK/cu132.zip" "$MIRROR/torch/libtorch-cu132.zip"

# 3a. A cuDNN wheel of other bytes than the pin: the install fails and
#     nothing is left behind.
cp "$MIRROR/cudnn/cudnn.whl" "$WORK/cudnn.whl"
cudnn_wheel tampered
if build badcudnn.log; then fail "cuDNN checksum: build succeeded"; fi
grep -q "checksum mismatch for cudnn.whl" "$WORK/badcudnn.log" || { fail "cuDNN checksum: message"; cat "$WORK/badcudnn.log"; }
[ -e "$CU" ] && fail "cuDNN checksum mismatch left $CU"
[ -e "$IRON_CACHE_DIR/downloads/cudnn.whl" ] && fail "cuDNN checksum mismatch left the wheel in the cache"
[ -z "$(leftovers)" ] || fail "cuDNN checksum mismatch left $(leftovers)"
cp "$WORK/cudnn.whl" "$MIRROR/cudnn/cudnn.whl"

# 3b. An NVRTC wheel of other bytes than the pin: the install fails and
#     nothing is left behind.
cp "$MIRROR/nvrtc/nvrtc.whl" "$WORK/nvrtc.whl"
nvrtc_wheel tampered
if build badnvrtc.log; then fail "NVRTC checksum: build succeeded"; fi
grep -q "checksum mismatch for nvrtc.whl" "$WORK/badnvrtc.log" || { fail "NVRTC checksum: message"; cat "$WORK/badnvrtc.log"; }
[ -e "$CU" ] && fail "NVRTC checksum mismatch left $CU"
[ -e "$IRON_CACHE_DIR/downloads/nvrtc.whl" ] && fail "NVRTC checksum mismatch left the wheel in the cache"
[ -z "$(leftovers)" ] || fail "NVRTC checksum mismatch left $(leftovers)"
cp "$WORK/nvrtc.whl" "$MIRROR/nvrtc/nvrtc.whl"

# 3c. A wheel that fits the pin's checksum and holds the builtins of
#     another CUDA version than the pin names (libnvrtc asks for
#     libnvrtc-builtins.so.13.2 by name): refused, nothing left behind.
cp "$LIB/ml/libtorch.pin" "$WORK/libtorch.pin"
nvrtc_wheel "" libnvrtc-builtins.so.13.1
sed '/^nvrtc /d' "$WORK/libtorch.pin" > "$LIB/ml/libtorch.pin"
echo "nvrtc $host cu132 13.2.86 file://$nw $(sha "$nw") $(wc -c < "$nw" | tr -d ' ')" >> "$LIB/ml/libtorch.pin"
if build othernvrtc.log; then fail "NVRTC of another version: build succeeded"; fi
grep -q "holds no libnvrtc-builtins.so.13.2: it is not the NVRTC builtins this package needs" "$WORK/othernvrtc.log" ||
    { fail "NVRTC of another version: message"; cat "$WORK/othernvrtc.log"; }
[ -e "$CU" ] && fail "NVRTC of another version left $CU"
[ -z "$(leftovers)" ] || fail "NVRTC of another version left $(leftovers)"
rm -f "$IRON_CACHE_DIR/downloads/nvrtc.whl"
cp "$WORK/nvrtc.whl" "$MIRROR/nvrtc/nvrtc.whl"
cp "$WORK/libtorch.pin" "$LIB/ml/libtorch.pin"

# 3d. A wheel that fits the pin's checksum and lacks the part cuDNN's
#     front library loads first: refused, nothing left behind.
cudnn_wheel "" libcudnn_other.so.9
sed '/^cudnn /d' "$WORK/libtorch.pin" > "$LIB/ml/libtorch.pin"
echo "cudnn $host cu132 9.26.0.51 file://$wh $(sha "$wh") $(wc -c < "$wh" | tr -d ' ')" >> "$LIB/ml/libtorch.pin"
rm -f "$IRON_CACHE_DIR/downloads/cudnn.whl"
if build othercudnn.log; then fail "cuDNN without its parts: build succeeded"; fi
grep -q "holds no libcudnn_graph.so.9: it is not the cuDNN this package needs" "$WORK/othercudnn.log" ||
    { fail "cuDNN without its parts: message"; cat "$WORK/othercudnn.log"; }
[ -e "$CU" ] && fail "cuDNN without its parts left $CU"
[ -z "$(leftovers)" ] || fail "cuDNN without its parts left $(leftovers)"
rm -f "$IRON_CACHE_DIR/downloads/cudnn.whl"
cp "$WORK/cudnn.whl" "$MIRROR/cudnn/cudnn.whl"
cp "$WORK/libtorch.pin" "$LIB/ml/libtorch.pin"

# 4. A published bridge whose operators are not this compiler's (the
#    cu132 asset): built from source instead. The package installs cuDNN
#    and NVRTC's builtins with it, their sizes announced first: cuDNN's
#    libraries beside LibTorch's, and of NVRTC's wheel only the builtins
#    (the libnvrtc of LibTorch's archive is not replaced by the wheel's).
: > "$WORK/source-builds.log"
if build ops.log; then
    grep -q "other operator tables" "$WORK/ops.log" || fail "other operators: message"
    grep -q -- "--flavor cu132" "$WORK/source-builds.log" || fail "other operators: no source build"
    grep -q "^installed source" "$CU/manifest.txt" || fail "other operators: manifest"
    grep -q "needs the ml backend package (LibTorch 2.15.0 cu132, [0-9]* kB, cuDNN 9.26.0.51, [0-9]* kB, NVRTC builtins 13.2.86, [0-9]* kB, bridge ABI" "$WORK/ops.log" ||
        fail "cuDNN and NVRTC: sizes not announced"
    grep -q "the cu132 package installs cuDNN 9.26.0.51, NVIDIA's, under NVIDIA's cuDNN licence" "$WORK/ops.log" || fail "cuDNN: licence not named"
    grep -q "downloading cuDNN 9.26.0.51 for cu132" "$WORK/ops.log" || fail "cuDNN: no download"
    grep -q "cuDNN 9.26.0.51: 3 libraries beside LibTorch's" "$WORK/ops.log" || fail "cuDNN: not three libraries"
    grep -q "^cudnn 9.26.0.51\$" "$CU/manifest.txt" || fail "cuDNN: manifest"
    for l in libcudnn.so.9 libcudnn_graph.so.9 libcudnn_ops.so.9; do
        grep -q "fake $l" "$CU/libtorch/lib/$l" 2>/dev/null || fail "cuDNN: $l not beside LibTorch's"
    done
    grep -q "fake licence" "$CU/libtorch/cudnn-License.txt" || fail "cuDNN: licence not kept"
    [ -e "$CU/.cudnn" ] && fail "cuDNN: unpacked wheel left in the package"
    grep -q "the cu132 package installs NVRTC builtins 13.2.86, NVIDIA's, under NVIDIA's CUDA licence" "$WORK/ops.log" || fail "NVRTC: licence not named"
    grep -q "downloading NVRTC builtins 13.2.86 for cu132" "$WORK/ops.log" || fail "NVRTC: no download"
    grep -q "NVRTC builtins 13.2.86: 1 library beside LibTorch's" "$WORK/ops.log" || fail "NVRTC: not one library"
    grep -q "^nvrtc 13.2.86\$" "$CU/manifest.txt" || fail "NVRTC: manifest"
    grep -q "fake builtins" "$CU/libtorch/lib/libnvrtc-builtins.so.13.2" 2>/dev/null || fail "NVRTC: libnvrtc-builtins.so.13.2 not beside LibTorch's"
    grep -q "the archive's libnvrtc" "$CU/libtorch/lib/libnvrtc.so.13" 2>/dev/null || fail "NVRTC: the archive's libnvrtc.so.13 was replaced by the wheel's"
    grep -q "fake CUDA licence" "$CU/libtorch/nvrtc-License.txt" || fail "NVRTC: licence not kept"
    [ -e "$CU/.nvrtc" ] && fail "NVRTC: unpacked wheel left in the package"
else
    fail "other operators: build"
    cat "$WORK/ops.log"
fi

# 4a. A CUDA package installed without cuDNN (by a compiler before
#     #2811) is reinstalled with it.
sed '/^cudnn /d' "$CU/manifest.txt" > "$WORK/m" && cp "$WORK/m" "$CU/manifest.txt"
rm -f "$CU/libtorch/lib/libcudnn_graph.so.9"
if build nocudnn.log; then
    grep -q "has no cuDNN; this compiler installs cuDNN 9.26.0.51 with it" "$WORK/nocudnn.log" || fail "no cuDNN: message"
    grep -q "^cudnn 9.26.0.51\$" "$CU/manifest.txt" || fail "no cuDNN: not reinstalled"
    [ -e "$CU/libtorch/lib/libcudnn_graph.so.9" ] || fail "no cuDNN: library not installed"
else
    fail "no cuDNN: build"
    cat "$WORK/nocudnn.log"
fi

# 4b. A CUDA package installed without NVRTC's builtins (by a compiler
#     before #2835) is reinstalled with them.
sed '/^nvrtc /d' "$CU/manifest.txt" > "$WORK/m" && cp "$WORK/m" "$CU/manifest.txt"
rm -f "$CU/libtorch/lib/libnvrtc-builtins.so.13.2"
if build nonvrtc.log; then
    grep -q "has no NVRTC builtins; this compiler installs NVRTC builtins 13.2.86 with it" "$WORK/nonvrtc.log" || fail "no NVRTC: message"
    grep -q "^nvrtc 13.2.86\$" "$CU/manifest.txt" || fail "no NVRTC: not reinstalled"
    [ -e "$CU/libtorch/lib/libnvrtc-builtins.so.13.2" ] || fail "no NVRTC: library not installed"
else
    fail "no NVRTC: build"
    cat "$WORK/nonvrtc.log"
fi
# The package as installed fits: the next build installs and downloads
# nothing.
build fits.log || fail "NVRTC: build against the installed package"
grep -q "iron: downloading\|is installed now\|so it is installed now" "$WORK/fits.log" &&
    { fail "NVRTC: the installed package was installed again"; cat "$WORK/fits.log"; }

# 4c. A wheel whose libnvrtc-builtins.so.13.2 is not a file is refused.
cp "$LIB/ml/libtorch.pin" "$WORK/libtorch.pin"
rm -rf "$WORK/n" && mkdir -p "$WORK/n/nvidia/cu13/lib/libnvrtc-builtins.so.13.2"
echo x > "$WORK/n/nvidia/cu13/lib/libnvrtc-builtins.so.13.2/x"
rm -f "$MIRROR/nvrtc/nvrtc.whl"
(cd "$WORK/n" && python3 -m zipfile -c "$MIRROR/nvrtc/nvrtc.whl" nvidia)
sed '/^nvrtc /d' "$WORK/libtorch.pin" > "$LIB/ml/libtorch.pin"
echo "nvrtc $host cu132 13.2.86 file://$nw $(sha "$nw") $(wc -c < "$nw" | tr -d ' ')" >> "$LIB/ml/libtorch.pin"
rm -f "$IRON_CACHE_DIR/downloads/nvrtc.whl"
"$IRONC" ml install cu132 --force > "$WORK/dirnvrtc.log" 2>&1 && fail "NVRTC builtins that are a directory: installed"
grep -q "holds no libnvrtc-builtins.so.13.2" "$WORK/dirnvrtc.log" || { fail "NVRTC builtins that are a directory: message"; cat "$WORK/dirnvrtc.log"; }
grep -q "fake builtins" "$CU/libtorch/lib/libnvrtc-builtins.so.13.2" 2>/dev/null || fail "a failed --force install damaged the installed package"
[ -z "$(leftovers)" ] || fail "NVRTC builtins that are a directory left $(leftovers)"
rm -f "$IRON_CACHE_DIR/downloads/nvrtc.whl"
cp "$WORK/nvrtc.whl" "$MIRROR/nvrtc/nvrtc.whl"
cp "$WORK/libtorch.pin" "$LIB/ml/libtorch.pin"
# And --force reinstalls a package that fits, with the builtins.
"$IRONC" ml install cu132 --force > "$WORK/force.log" 2>&1 || { fail "ml install cu132 --force"; cat "$WORK/force.log"; }
grep -q "^nvrtc 13.2.86\$" "$CU/manifest.txt" && grep -q "fake builtins" "$CU/libtorch/lib/libnvrtc-builtins.so.13.2" ||
    fail "ml install cu132 --force: no NVRTC builtins"
grep -q "^cudnn 9.26.0.51\$" "$CU/manifest.txt" && grep -q "fake libcudnn_graph.so.9" "$CU/libtorch/lib/libcudnn_graph.so.9" ||
    fail "ml install cu132 --force: no cuDNN"

# 5. No prebuilt bridge (a development build): built from source.
IRON_ML_BACKEND=cpu
rm -rf "$PKG"
: > "$WORK/source-builds.log"
if (IRON_ML_URL="file://$WORK/empty/"; export IRON_ML_URL; build nobridge.log); then
    grep -q "no prebuilt ml bridge is published for iron $version" "$WORK/nobridge.log" || fail "no bridge: message"
    grep -q -- "--flavor cpu --archive $IRON_CACHE_DIR/downloads/libtorch-cpu.zip" "$WORK/source-builds.log" ||
        fail "no bridge: source build $(cat "$WORK/source-builds.log")"
else
    fail "no bridge: build"
    cat "$WORK/nobridge.log"
fi

# 6. Another ABI in the package's place is replaced.
sed "s/^bridge-abi .*/bridge-abi 999/" "$PKG/manifest.txt" > "$WORK/m" && cp "$WORK/m" "$PKG/manifest.txt"
if build abi.log; then
    grep -q "bridge ABI 999" "$WORK/abi.log" || fail "other ABI: message"
    grep -q "^bridge-abi $abi\$" "$PKG/manifest.txt" || fail "other ABI: not reinstalled"
else
    fail "other ABI: build"
    cat "$WORK/abi.log"
fi

# 7. Parallel builds install once.
rm -rf "$PKG" "$IRON_CACHE_DIR/downloads"
for i in 1 2 3 4; do build "par$i.log" & done
wait
n=0
for i in 1 2 3 4; do
    n=$((n + $(grep -c "installed in $PKG" "$WORK/par$i.log")))
done
[ "$n" = 1 ] || { fail "parallel builds installed $n times"; cat "$WORK"/par*.log; }
[ -f "$PKG/manifest.txt" ] || fail "parallel builds: no package"
[ -z "$(leftovers)" ] || fail "parallel builds left $(leftovers)"
for i in 1 2 3 4; do
    grep -q "^error" "$WORK/par$i.log" && { fail "parallel build $i"; cat "$WORK/par$i.log"; }
done

# 8. Offline: no download, the command to run instead.
rm -rf "$PKG"
for how in env flag; do
    if [ $how = env ]; then (IRON_OFFLINE=1; export IRON_OFFLINE; build offline.log); else build offline.log --offline; fi &&
        fail "offline ($how): build succeeded"
    for want in "needs the ml backend package" "downloads are off" "iron ml install cpu"; do
        grep -qF "$want" "$WORK/offline.log" || { fail "offline ($how): no '$want'"; cat "$WORK/offline.log"; }
    done
    [ -e "$PKG" ] && fail "offline ($how) installed"
done

# 9. The commands: install, status, remove.
"$IRONC" ml install cpu > "$WORK/install.log" 2>&1 && [ -f "$PKG/manifest.txt" ] || { fail "ml install"; cat "$WORK/install.log"; }
"$IRONC" ml install cpu > "$WORK/again.log" 2>&1 && grep -q "already installed" "$WORK/again.log" || fail "ml install again"
"$IRONC" ml status > "$WORK/status.log" 2>&1 || fail "ml status"
for want in "bridge ABI $abi" "selected: cpu (IRON_ML_BACKEND), installed" "cpu    $PKG (LibTorch 2.15.0+cpu, prebuilt bridge)" \
            "cu132  $CU (LibTorch 2.15.0+cu132, cuDNN 9.26.0.51, NVRTC builtins 13.2.86, bridge built from source)"; do
    grep -qF "$want" "$WORK/status.log" || { fail "ml status: no '$want'"; cat "$WORK/status.log"; }
done
grep -q "^cudnn" "$WORK/status.log" && fail "ml status: a cudnn line for the cpu package"
grep -q "^nvrtc" "$WORK/status.log" && fail "ml status: an nvrtc line for the cpu package"
IRON_ML_BACKEND=cu132 "$IRONC" ml status > "$WORK/status-cu.log" 2>&1
grep -qF "cudnn: 9.26.0.51, installed with the package (on)" "$WORK/status-cu.log" || { fail "ml status: cuDNN of cu132"; cat "$WORK/status-cu.log"; }
grep -qF "nvrtc: builtins 13.2.86, installed with the package (operators compiled on the device are available)" "$WORK/status-cu.log" ||
    { fail "ml status: NVRTC of cu132"; cat "$WORK/status-cu.log"; }
# The library removed from the package: status says what raises and how
# to repair it. A package directory made by hand that holds the library
# without a manifest line counts as having it.
mv "$CU/libtorch/lib/libnvrtc-builtins.so.13.2" "$WORK/builtins.keep"
IRON_ML_BACKEND=cu132 "$IRONC" ml status > "$WORK/status-gone.log" 2>&1
grep -qF "nvrtc: builtins not in the package any more, so the operators LibTorch compiles on the device (prod, det, lgamma, the special functions) raise on CUDA (reinstall with \`iron ml install cu132 --force\`)" "$WORK/status-gone.log" ||
    { fail "ml status: NVRTC builtins removed"; cat "$WORK/status-gone.log"; }
mv "$WORK/builtins.keep" "$CU/libtorch/lib/libnvrtc-builtins.so.13.2"
# The same for cuDNN's parts.
mv "$CU/libtorch/lib/libcudnn_graph.so.9" "$WORK/graph.keep"
IRON_ML_BACKEND=cu132 "$IRONC" ml status > "$WORK/status-nograph.log" 2>&1
grep -qF "cudnn: not in the package any more, so cuDNN is off (reinstall with \`iron ml install cu132 --force\`)" "$WORK/status-nograph.log" ||
    { fail "ml status: cuDNN's parts removed"; cat "$WORK/status-nograph.log"; }
mv "$WORK/graph.keep" "$CU/libtorch/lib/libcudnn_graph.so.9"
rm -rf "$WORK/byhand" && cp -R "$CU" "$WORK/byhand" && sed '/^nvrtc /d; /^cudnn /d' "$CU/manifest.txt" > "$WORK/byhand/manifest.txt"
IRON_ML_BACKEND="$WORK/byhand" "$IRONC" ml status > "$WORK/status-hand.log" 2>&1
grep -qF "nvrtc: libnvrtc-builtins.so.13.2 is in the package (operators compiled on the device are available)" "$WORK/status-hand.log" ||
    { fail "ml status: NVRTC of a package made by hand"; cat "$WORK/status-hand.log"; }
grep -qF "cudnn: libcudnn_graph.so.9 is in the package (on)" "$WORK/status-hand.log" ||
    { fail "ml status: cuDNN of a package made by hand"; cat "$WORK/status-hand.log"; }
rm -f "$WORK/byhand/libtorch/lib/libnvrtc-builtins.so.13.2" "$WORK/byhand/libtorch/lib/libcudnn_graph.so.9"
IRON_ML_BACKEND="$WORK/byhand" "$IRONC" ml status > "$WORK/status-hand2.log" 2>&1
grep -qF "nvrtc: builtins not installed with the package, so the operators" "$WORK/status-hand2.log" ||
    { fail "ml status: no NVRTC in a package made by hand"; cat "$WORK/status-hand2.log"; }
grep -qF "cudnn: not installed with the package, so cuDNN is off" "$WORK/status-hand2.log" ||
    { fail "ml status: no cuDNN in a package made by hand"; cat "$WORK/status-hand2.log"; }
: > "$WORK/source-builds.log"
"$IRONC" ml install cpu --from-source > "$WORK/fs.log" 2>&1 && grep -q -- "--flavor cpu" "$WORK/source-builds.log" ||
    { fail "ml install --from-source"; cat "$WORK/fs.log"; }
"$IRONC" ml install cuda > "$WORK/bad.log" 2>&1 && fail "ml install of an unknown flavor"
"$IRONC" ml remove cu132 > "$WORK/rm.log" 2>&1 && [ ! -e "$CU" ] && [ -d "$PKG" ] &&
    [ ! -e "$IRON_CACHE_DIR/downloads/libtorch-cu132.zip" ] &&
    [ ! -e "$IRON_CACHE_DIR/downloads/cudnn.whl" ] &&
    [ ! -e "$IRON_CACHE_DIR/downloads/nvrtc.whl" ] || { fail "ml remove cu132"; cat "$WORK/rm.log"; }
"$IRONC" ml remove > "$WORK/rmall.log" 2>&1 && [ ! -e "$PKG" ] || { fail "ml remove"; cat "$WORK/rmall.log"; }

# 10. [ml] backend of iron.toml, under the environment and the flag.
unset IRON_ML_BACKEND
mkdir -p "$WORK/pkg/src"
printf '[package]\nname = "p"\nversion = "0.1.0"\n\n[ml]\nbackend = "cu132"\n' > "$WORK/pkg/iron.toml"
(cd "$WORK/pkg" && "$IRON" ml status) 2>&1 | grep -q "selected: cu132 (IRON_ML_BACKEND)" || fail "[ml] backend"
(cd "$WORK/pkg" && IRON_ML_BACKEND=cpu "$IRON" ml status) 2>&1 | grep -q "selected: cpu" || fail "environment over [ml] backend"
printf '[package]\nname = "p"\nversion = "0.1.0"\n\n[ml]\nbackend = "../x"\n' > "$WORK/pkg/iron.toml"
printf 'func main() {\n}\n' > "$WORK/pkg/src/main.iron"
(cd "$WORK/pkg" && "$IRON" build) > "$WORK/toml.log" 2>&1 && fail "[ml] backend with a path"
grep -q "\[ml\] backend must be" "$WORK/toml.log" || { fail "[ml] backend error"; cat "$WORK/toml.log"; }

# 11. auto, with a stub libcuda: a driver for CUDA 13.0 runs cu132, one
#     for 12.4 does not, and a library that answers with an error is no
#     driver. Linux only (no CUDA build for macOS).
CC_=${CC:-cc}
if [ "$(uname -s)" = Linux ] && command -v "$CC_" >/dev/null 2>&1; then
    for v in 13000 12040 -1; do
        mkdir -p "$WORK/cuda$v"
        printf 'int cuDriverGetVersion(int *v) { if (%s < 0) return 3; *v = %s; return 0; }\n' "$v" "$v" > "$WORK/cuda$v/c.c"
        "$CC_" -shared -fPIC -o "$WORK/cuda$v/libcuda.so.1" "$WORK/cuda$v/c.c"
    done
    LD_LIBRARY_PATH="$WORK/cuda13000" "$IRONC" ml status 2>&1 | grep -q "selected: cu132 (auto: the NVIDIA driver supports CUDA 13.0, which runs cu132)" ||
        fail "auto with a CUDA 13.0 driver"
    LD_LIBRARY_PATH="$WORK/cuda12040" "$IRONC" ml status 2>&1 | grep -q "selected: cpu (auto: the NVIDIA driver supports CUDA 12.4, older" ||
        fail "auto with a CUDA 12.4 driver"
    LD_LIBRARY_PATH="$WORK/cuda-1" "$IRONC" ml status 2>&1 | grep -q "selected: cpu (auto: no NVIDIA driver found)" ||
        fail "auto with a driver that fails"
    # First use under auto says what it chose and why.
    (LD_LIBRARY_PATH="$WORK/cuda12040"; export LD_LIBRARY_PATH; build auto.log)
    grep -q "ml backend cpu (auto: the NVIDIA driver supports CUDA 12.4" "$WORK/auto.log" || { fail "auto: choice not said"; cat "$WORK/auto.log"; }
else
    echo "skip auto (no Linux or C compiler)"
fi

[ $fails -eq 0 ] && echo "ml_install OK" || { echo "ml_install FAIL: $fails"; exit 1; }
