#!/usr/bin/env bash
# Static OpenSSL for the Android host (arm64-v8a, API 29).  ngtcp2's QUIC TLS
# backend needs the 3.5 QUIC API, and curl uses the same library, so there is
# one TLS stack in librhyoblox.so.  Usage:
#   tools/android/build-openssl.sh <ndk-dir> <work-dir>
# Prints the install prefix (lib/libssl.a, lib/libcrypto.a, include/) last.
set -euo pipefail
ndk=${1:?ndk dir}
work=${2:?work dir}
root=$(cd "$(dirname "$0")/../.." && pwd)
ver=$(grep '^OPENSSL_ANDROID_VERSION=' "$root/deps/pins.env" | cut -d= -f2)
sha=$(grep '^OPENSSL_ANDROID_SHA256=' "$root/deps/pins.env" | cut -d= -f2)
prefix="$work/openssl-android-arm64"
if [ -f "$prefix/lib/libssl.a" ] && [ -f "$prefix/lib/libcrypto.a" ]; then
  echo "$prefix"; exit 0
fi
mkdir -p "$work"
tgz="$work/openssl-$ver.tar.gz"
if [ ! -f "$tgz" ]; then
  curl -fsSL --retry 5 --retry-all-errors -o "$tgz" \
    "https://github.com/openssl/openssl/releases/download/openssl-$ver/openssl-$ver.tar.gz"
fi
got=$(sha256sum "$tgz" | cut -d' ' -f1)
[ "$got" = "$sha" ] || { echo "openssl-$ver.tar.gz hash $got, expected $sha" >&2; exit 1; }
rm -rf "$work/openssl-$ver"
tar -xzf "$tgz" -C "$work"
cd "$work/openssl-$ver"
export ANDROID_NDK_ROOT="$ndk"
export PATH="$ndk/toolchains/llvm/prebuilt/linux-x86_64/bin:$PATH"
./Configure android-arm64 -D__ANDROID_API__=29 no-shared no-tests no-docs \
  no-apps no-module -fPIC --prefix="$prefix" --libdir=lib >/dev/null
make -j"$(nproc)" build_libs >/dev/null
make install_dev >/dev/null
echo "$prefix"
