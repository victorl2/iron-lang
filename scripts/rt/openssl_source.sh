# Sourced by the runtime bundle scripts that build OpenSSL.
openssl=${OPENSSL_VERSION:-3.5.9}
case "$openssl" in
    # https://github.com/openssl/openssl/releases/download/openssl-3.5.9/openssl-3.5.9.tar.gz.sha256
    3.5.9) openssl_sha256=603f5602e2eef00d77fbd429d34dcd5822bb301757a1bc9cdb24c670f1eb859a;;
    *[!A-Za-z0-9._-]*) echo "invalid OPENSSL_VERSION: $openssl" >&2; exit 2;;
    *) openssl_sha256=${OPENSSL_SHA256:?set OPENSSL_SHA256 to the SHA-256 of openssl-$openssl.tar.gz};;
esac

# An old work directory can contain libraries from before the download
# was checked, or from another release. Only reuse a build of this source.
openssl_cached() {
    [ -f "$1/.iron-openssl-source" ] &&
        [ "$(cat "$1/.iron-openssl-source")" = "$openssl $openssl_sha256" ]
}

record_openssl_source() {
    printf '%s %s\n' "$openssl" "$openssl_sha256" > "$1/.iron-openssl-source"
}

unpack_openssl() {
    local dir=$1 file="openssl-$openssl.tar.gz"
    "$here/scripts/rt/fetch_verified.sh" "$openssl_sha256" "$dir/$file" \
        "https://github.com/openssl/openssl/releases/download/openssl-$openssl/$file" \
        "https://sources.buildroot.net/libopenssl/$file" \
        "https://sources.openwrt.org/$file" || return 1
    rm -rf "$dir/openssl-$openssl"
    tar -xzf "$dir/$file" -C "$dir"
}
