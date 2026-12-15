#!/bin/sh
# Print the path of the `iron` binary of the latest release, downloading the
# release's own archive (and checking its SHA-256) when it is not there yet.
#
# The site describes the latest release, so its samples are checked with the
# compiler that release shipped, not with a build of main
# (scripts/check_site_release.sh, docs/dev/site-and-releases.md).
#
# Usage: released_compiler.sh [TAG]
#   TAG                 a release tag (default: the release HEAD descends from)
#   IRON_RELEASED_DIR   where releases are kept (default: build/released)
#
# The archive is unpacked as it is, without the installer: nothing in $HOME
# changes. The compiler uses the pinned C toolchain of ~/.iron/toolchain, as
# every Iron compiler does.
set -eu

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
REPO="victorl2/iron-lang"

TAG="${1:-$(python3 "$ROOT/scripts/released_docs.py" tag)}"
VERSION="${TAG#v}"
DIR="${IRON_RELEASED_DIR:-$ROOT/build/released}/$VERSION"

if [ -x "$DIR/bin/iron" ]; then
    echo "$DIR/bin/iron"
    exit 0
fi

case "$(uname -s)" in
    Linux)  PLATFORM="linux" ;;
    Darwin) PLATFORM="macos" ;;
    *)      echo "released_compiler: no release archive is unpacked on $(uname -s); pass the compiler with --compiler" >&2; exit 1 ;;
esac
case "$(uname -m)" in
    x86_64|amd64)  ARCH="x86_64" ;;
    arm64|aarch64) ARCH="arm64" ;;
    *)             echo "released_compiler: unsupported architecture $(uname -m)" >&2; exit 1 ;;
esac

ARCHIVE="iron-${VERSION}-${PLATFORM}-${ARCH}.tar.gz"
URL="https://github.com/${REPO}/releases/download/v${VERSION}/${ARCHIVE}"
STAGE="$(mktemp -d "${TMPDIR:-/tmp}/iron-released-XXXXXX")"
trap 'rm -rf "$STAGE"' EXIT

echo "released_compiler: downloading ${URL}" >&2
if ! curl -sSfL --retry 3 "$URL" -o "$STAGE/$ARCHIVE"; then
    echo "released_compiler: ${TAG} has no archive for ${PLATFORM}-${ARCH} (or the download failed)" >&2
    exit 1
fi
curl -sSfL --retry 3 "${URL}.sha256" -o "$STAGE/$ARCHIVE.sha256"
EXPECTED="$(tr -d ' \r\n' < "$STAGE/$ARCHIVE.sha256" | cut -c1-64)"
if command -v sha256sum > /dev/null 2>&1; then
    ACTUAL="$(sha256sum "$STAGE/$ARCHIVE" | awk '{print $1}')"
else
    ACTUAL="$(shasum -a 256 "$STAGE/$ARCHIVE" | awk '{print $1}')"
fi
if [ "$EXPECTED" != "$ACTUAL" ]; then
    echo "released_compiler: checksum mismatch for ${ARCHIVE}: expected ${EXPECTED}, got ${ACTUAL}" >&2
    exit 1
fi

mkdir -p "$STAGE/unpacked"
LC_ALL=C tar -xzf "$STAGE/$ARCHIVE" -C "$STAGE/unpacked"
[ -f "$STAGE/unpacked/bin/iron" ] || { echo "released_compiler: ${ARCHIVE} holds no bin/iron" >&2; exit 1; }
chmod +x "$STAGE/unpacked/bin/iron" "$STAGE/unpacked/bin/ironc"
mkdir -p "$(dirname "$DIR")"
rm -rf "$DIR"
mv "$STAGE/unpacked" "$DIR"
echo "$DIR/bin/iron"
