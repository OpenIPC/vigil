#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# build-deps.sh PREFIX — libyaml and mbedTLS for Windows x86-64, static,
# built with MinGW-w64 into PREFIX (cmake/toolchains/mingw.cmake's
# VIGIL_WIN_DEPS). Needs the toolchain, cmake, make, curl, bzip2.
set -eu
prefix=$(mkdir -p "$1" && cd "$1" && pwd)
triple=${MINGW_TRIPLE:-x86_64-w64-mingw32}
here=$(cd "$(dirname "$0")/../.." && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

fetch() {   # url file sha256
    curl -fsSL -o "$work/$2" "$1"
    echo "$3  $work/$2" | sha256sum -c - >/dev/null
}

fetch https://github.com/yaml/libyaml/releases/download/0.2.5/yaml-0.2.5.tar.gz yaml.tar.gz \
      c642ae9b75fee120b2d96c712538bd2cf283228d2337df2cf2988e3c02678ef4
fetch https://github.com/Mbed-TLS/mbedtls/releases/download/mbedtls-3.6.5/mbedtls-3.6.5.tar.bz2 mbedtls.tar.bz2 \
      4a11f1777bb95bf4ad96721cac945a26e04bf19f57d905f241fe77ebeddf46d8

cd "$work"
tar xzf yaml.tar.gz
cc=$(command -v "$triple-gcc-posix" || command -v "$triple-gcc")
(cd yaml-0.2.5 && ./configure -q --host="$triple" CC="$cc" --prefix="$prefix" --disable-shared --enable-static \
     CFLAGS="-O2 -DYAML_DECLARE_STATIC" && make -s -j"$(nproc)" && make -s install)

tar xjf mbedtls.tar.bz2
cmake -S mbedtls-3.6.5 -B mbedtls-build --toolchain "$here/cmake/toolchains/mingw.cmake" \
      -DMINGW_TRIPLE="$triple" -DCMAKE_INSTALL_PREFIX="$prefix" -DCMAKE_BUILD_TYPE=Release \
      -DENABLE_TESTING=OFF -DENABLE_PROGRAMS=OFF -DUSE_SHARED_MBEDTLS_LIBRARY=OFF -DMBEDTLS_FATAL_WARNINGS=OFF >/dev/null
cmake --build mbedtls-build -j"$(nproc)" >/dev/null
cmake --install mbedtls-build >/dev/null
echo "libyaml 0.2.5, mbedTLS 3.6.5 in $prefix"
