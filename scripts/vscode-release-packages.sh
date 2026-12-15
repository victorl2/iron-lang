#!/usr/bin/env bash
# Builds the four VS Code packages of a tagged Iron release from the release's
# own assets, for a release that was published without them or to reproduce
# the ones it has.
#
#   scripts/vscode-release-packages.sh v8.0.0-alpha [out-dir] [repackaging]
#
# For each platform it downloads the release's ironls archive, checks it
# against the published .sha256, and packages it with the standard library of
# the tag. The extension itself (editors/vscode, grammars/textmate) is the one
# of this checkout: check out the tag to rebuild a release exactly. Each
# package gets a .sha256 beside it. Nothing is uploaded.
#
# A release that is already on the Marketplace is repackaged under the next
# patch number (docs/versioning.md): record the repackaging in
# editors/vscode/marketplace.mjs, then run this from the checkout that has the
# changed extension. Without [repackaging] the packages are the release's
# latest recorded repackaging (8.0.1 for v8.0.0-alpha); 0 names the packages
# made with the release (8.0.0), 1 its first repackaging, and so on.
#
# Needs gh, git, node, npm, tar, unzip and a full clone with the tag.
# docs/dev/vscode-marketplace.md describes what to do with the files.
set -euo pipefail

tag="${1:?usage: scripts/vscode-release-packages.sh <tag> [out-dir] [repackaging]}"
repo="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
out="$(mkdir -p "${2:-$repo/dist/vscode}" && cd "${2:-$repo/dist/vscode}" && pwd)"
iron="${tag#v}"
which="${3:-}"
[[ -z "$which" || "$which" =~ ^[0-9]+$ ]] || { echo "error: a repackaging is a number: $which" >&2; exit 2; }
[[ "$tag" == v* ]] || { echo "error: a release tag starts with v: $tag" >&2; exit 2; }
git -C "$repo" rev-parse -q --verify "refs/tags/$tag^{commit}" >/dev/null ||
  { echo "error: no tag $tag in this clone (git fetch --tags)" >&2; exit 2; }

sha256() { if command -v sha256sum >/dev/null 2>&1; then sha256sum "$1"; else shasum -a 256 "$1"; fi | awk '{print $1}'; }

work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT

# The standard library exactly as tagged.
mkdir "$work/tag"
git -C "$repo" archive "$tag" src/stdlib | tar -x -C "$work/tag"

cd "$repo/editors/vscode"
npm ci
# The Marketplace version: the numbers of the tag plus the repackaging. Refused
# here, before anything is downloaded, when the repackaging is not recorded.
resolved="$(node --input-type=module -e "import { packageVersion } from './marketplace.mjs'; const [iron, which] = process.argv.slice(1); const is = packageVersion(iron, which === '' ? undefined : Number(which)); console.log(is.version, is.repackaging)" "$iron" "$which")"
version="${resolved% *}"
which="${resolved#* }"
node prepackage.mjs
npm run bundle

# vsce target : platform in the ironls asset name : archive suffix : server name
for row in linux-x64:linux-x86_64:tar.gz:ironls darwin-arm64:macos-aarch64:tar.gz:ironls \
           darwin-x64:macos-x86_64:tar.gz:ironls win32-x64:windows-x86_64:zip:ironls.exe; do
  IFS=: read -r target platform suffix server <<<"$row"
  asset="ironls-$tag-$platform.$suffix"
  dir="$work/$target"
  mkdir "$dir"
  gh release download "$tag" --dir "$dir" --pattern "$asset" --pattern "$asset.sha256"
  want="$(tr -d '\r' < "$dir/$asset.sha256" | awk '{print $1}')"   # the Windows file ends in CRLF
  have="$(sha256 "$dir/$asset")"
  [[ -n "$want" && "$want" == "$have" ]] || { echo "error: $asset has SHA-256 $have, the release says $want" >&2; exit 1; }
  mkdir "$dir/x"
  if [[ "$suffix" == zip ]]; then unzip -q "$dir/$asset" -d "$dir/x"; else tar -xzf "$dir/$asset" -C "$dir/x"; fi
  binary="$(find "$dir/x" -type f -name "$server" | head -n 1)"
  [[ -n "$binary" ]] || { echo "error: no $server in $asset" >&2; exit 1; }
  file="$out/iron-lsp-$target-$version.vsix"
  IRONLS_PATH="$binary" IRON_VSIX_TARGET="$target" IRON_VSIX_VERSION="$iron" IRON_VSIX_REPACKAGING="$which" \
    IRON_VSIX_STDLIB="$work/tag/src/stdlib" IRON_VSIX_OUT="$file" node package.mjs
  # The package must name the Marketplace publisher: an upload under another is refused.
  publisher="$(node --input-type=module -e "import { publisher } from './marketplace.mjs'; console.log(publisher)")"
  unzip -p "$file" extension.vsixmanifest | grep -q " Publisher=\"$publisher\" " ||
    { echo "error: $file does not name the publisher $publisher" >&2; exit 1; }
  unzip -p "$file" extension.vsixmanifest | grep -q " Version=\"$version\" " ||
    { echo "error: $file is not version $version" >&2; exit 1; }
  # The package must hold the release's server, byte for byte.
  unzip -p "$file" "extension/server/bin/$server" | cmp -s - "$binary" ||
    { echo "error: $file does not hold the server of $asset" >&2; exit 1; }
  (cd "$out" && echo "$(sha256 "$(basename "$file")")  $(basename "$file")" > "$(basename "$file").sha256")
done

echo
echo "Packages of $tag as $version in $out:"
(cd "$out" && cat ./*.sha256)
