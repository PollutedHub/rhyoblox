#!/usr/bin/env bash
# Static OpenSSL for the iOS host (arm64 iPhones, iOS 15+), for ngtcp2's QUIC
# TLS backend (the 3.5 QUIC API).  Runs on macOS with Xcode.  Usage:
#   tools/ios/build-openssl.sh <work-dir>
# Prints the install prefix (lib/libssl.a, lib/libcrypto.a, include/) last.
set -euo pipefail
work=${1:?work dir}
root=$(cd "$(dirname "$0")/../.." && pwd)
ver=$(grep '^OPENSSL_ANDROID_VERSION=' "$root/deps/pins.env" | cut -d= -f2)
sha=$(grep '^OPENSSL_ANDROID_SHA256=' "$root/deps/pins.env" | cut -d= -f2)
prefix="$work/openssl-ios-arm64"
if [ -f "$prefix/lib/libssl.a" ] && [ -f "$prefix/lib/libcrypto.a" ]; then
  echo "$prefix"; exit 0
fi
mkdir -p "$work"
tgz="$work/openssl-$ver.tar.gz"
[ -f "$tgz" ] || curl -fsSL --retry 5 --retry-all-errors -o "$tgz" \
  "https://github.com/openssl/openssl/releases/download/openssl-$ver/openssl-$ver.tar.gz"
got=$(shasum -a 256 "$tgz" | cut -d' ' -f1)
[ "$got" = "$sha" ] || { echo "openssl-$ver.tar.gz hash $got, expected $sha" >&2; exit 1; }
rm -rf "$work/openssl-$ver"
tar -xzf "$tgz" -C "$work"
cd "$work/openssl-$ver"
./Configure ios64-xcrun no-shared no-tests no-docs no-apps no-module \
  -mios-version-min=15.0 -fPIC --prefix="$prefix" --libdir=lib >/dev/null
make -j"$(sysctl -n hw.ncpu)" build_libs >/dev/null
make install_dev >/dev/null
echo "$prefix"
