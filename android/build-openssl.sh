#!/usr/bin/env bash
set -euo pipefail

VERSION=3.5.10
ROOT=$(cd "$(dirname "$0")" && pwd)
WORK="${RUNNER_TEMP:-/tmp}/square-openssl-${VERSION}"
ARCHIVE="$WORK/openssl-${VERSION}.tar.gz"
mkdir -p "$WORK"
if [ ! -f "$ARCHIVE" ]; then
  curl -fsSL "https://www.openssl.org/source/openssl-${VERSION}.tar.gz" -o "$ARCHIVE"
fi
mkdir -p "$WORK/src"
if [ ! -f "$WORK/src/Configure" ]; then
  tar -xzf "$ARCHIVE" -C "$WORK/src" --strip-components=1
fi

: "${ANDROID_NDK_HOME:?Set ANDROID_NDK_HOME to the Android NDK directory}"
for spec in "arm64-v8a android-arm64" "armeabi-v7a android-arm" "x86_64 android-x86_64"; do
  set -- $spec
  abi=$1
  target=$2
  out="$ROOT/openssl/$abi"
  mkdir -p "$out"
  (
    cd "$WORK/src"
    make clean >/dev/null 2>&1 || true
    ANDROID_NDK_ROOT="$ANDROID_NDK_HOME" ./Configure "$target" \
      -D__ANDROID_API__=24 no-shared no-tests no-ui-console \
      --prefix="$out" --openssldir="$out/ssl"
    make -j"$(getconf _NPROCESSORS_ONLN)"
    make install_sw
  )
done
