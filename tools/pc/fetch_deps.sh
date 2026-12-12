#!/usr/bin/env bash
# Download the third-party libraries used by `make pc-port` into tools/pc/deps
# (ignored by git):
#   SDL2  - prebuilt MinGW development package
#   zlib and libjpeg-turbo - built from source with the MinGW cross compiler
set -euo pipefail

SDL2_VERSION="${SDL2_VERSION:-2.30.9}"
ZLIB_VERSION="${ZLIB_VERSION:-1.3.1}"
ZLIB_SHA256="${ZLIB_SHA256:-9a93b2b7dfdac77ceba5a558a580e74667dd6fede4585b91eefb60f03b72df23}"
JPEG_VERSION=3.1.2
JPEG_SHA256=8f0012234b464ce50890c490f18194f913a7b1f4e6a03d6644179fa0f867d0cf
CROSS="${CROSS:-x86_64-w64-mingw32-}"

root="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
deps="$root/deps"
mkdir -p "$deps"
work="$(mktemp -d "$deps/.fetch.XXXXXX")"
trap 'rm -rf -- "$work"' EXIT

fetch_sdl2() {
    local dest="$deps/SDL2"
    if [[ -f "$dest/.version" && "$(cat "$dest/.version")" == "$SDL2_VERSION" ]]; then
        echo "SDL2 $SDL2_VERSION already present"
        return
    fi
    local url="https://github.com/libsdl-org/SDL/releases/download/release-${SDL2_VERSION}/SDL2-devel-${SDL2_VERSION}-mingw.tar.gz"
    echo "Fetching $url"
    curl -fsSL --retry 3 -o "$work/sdl2.tar.gz" "$url"
    tar -xzf "$work/sdl2.tar.gz" -C "$work"
    rm -rf -- "$dest"
    mv "$work/SDL2-${SDL2_VERSION}/x86_64-w64-mingw32" "$dest"
    echo "$SDL2_VERSION" > "$dest/.version"
    echo "SDL2 $SDL2_VERSION installed in $dest"
}

fetch_zlib() {
    local dest="$deps/zlib"
    if [[ -f "$dest/.version" && "$(cat "$dest/.version")" == "$ZLIB_VERSION" ]]; then
        echo "zlib $ZLIB_VERSION already present"
        return
    fi
    local url="https://github.com/madler/zlib/releases/download/v${ZLIB_VERSION}/zlib-${ZLIB_VERSION}.tar.gz"
    echo "Fetching $url"
    curl -fsSL --retry 3 -o "$work/zlib.tar.gz" "$url"
    echo "$ZLIB_SHA256  $work/zlib.tar.gz" | sha256sum -c --quiet -
    tar -xzf "$work/zlib.tar.gz" -C "$work"
    make -s -C "$work/zlib-${ZLIB_VERSION}" -f win32/Makefile.gcc PREFIX="$CROSS" libz.a
    rm -rf -- "$dest"
    mkdir -p "$dest/include" "$dest/lib"
    cp "$work/zlib-${ZLIB_VERSION}/zlib.h" "$work/zlib-${ZLIB_VERSION}/zconf.h" "$dest/include/"
    cp "$work/zlib-${ZLIB_VERSION}/libz.a" "$dest/lib/"
    echo "$ZLIB_VERSION" > "$dest/.version"
    echo "zlib $ZLIB_VERSION installed in $dest"
}

fetch_jpeg() {
    local dest="$deps/jpeg"
    if [[ -f "$dest/.version" && "$(cat "$dest/.version")" == "$JPEG_VERSION" ]]; then
        echo "libjpeg-turbo $JPEG_VERSION already present"
        return
    fi
    local src="$work/libjpeg-turbo-$JPEG_VERSION"
    local url="https://github.com/libjpeg-turbo/libjpeg-turbo/releases/download/$JPEG_VERSION/libjpeg-turbo-$JPEG_VERSION.tar.gz"
    echo "Fetching $url"
    curl -fsSL --retry 3 -o "$work/jpeg.tar.gz" "$url"
    echo "$JPEG_SHA256  $work/jpeg.tar.gz" | sha256sum -c --quiet -
    tar -xzf "$work/jpeg.tar.gz" -C "$work"
    cmake -S "$src" -B "$work/build" -DCMAKE_INSTALL_PREFIX="$work/install" -DCMAKE_SYSTEM_NAME=Windows -DCMAKE_SYSTEM_PROCESSOR=x86_64 \
        -DCMAKE_C_COMPILER="${CROSS}gcc" -DCMAKE_RC_COMPILER="${CROSS}windres" -DCMAKE_BUILD_TYPE=Release \
        -DENABLE_SHARED=OFF -DWITH_SIMD=OFF -DWITH_TURBOJPEG=OFF
    cmake --build "$work/build" --target jpeg-static --parallel 4
    mkdir -p "$dest/include" "$dest/lib"
    cp "$src"/src/{jpeglib,jmorecfg,jerror}.h "$work/build/jconfig.h" "$dest/include/"
    cp "$work/build/libjpeg.a" "$dest/lib/"
    echo "$JPEG_VERSION" > "$dest/.version"
}

fetch_sdl2
fetch_zlib
fetch_jpeg
