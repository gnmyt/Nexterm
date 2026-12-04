#!/usr/bin/env bash

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(dirname "$SCRIPT_DIR")"
ENGINE_SRC="$REPO_ROOT/engine"
ENGINE_BUILD="${ENGINE_BUILD:-$ENGINE_SRC/build-windows}"
LIBVNC_SRC="$ENGINE_SRC/third_party/libvncserver/build"
LIBVNC_DIST="$LIBVNC_SRC/dist"
LIBVNC_VERSION="${LIBVNC_VERSION:-0.9.15}"
LIBVNC_SHA256="${LIBVNC_SHA256:-62352c7795e231dfce044beb96156065a05a05c974e5de9e023d688d8ff675d7}"
FREERDP_SRC="$ENGINE_SRC/third_party/freerdp/build"
FREERDP_DIST="$FREERDP_SRC/dist"
FREERDP_VERSION="${FREERDP_VERSION:-3.33.1}"
FREERDP_SHA256="${FREERDP_SHA256:-6b6da1e7217f924b033da6896e70eb4c4a447c3900d03c0d10179062f0a7d495}"
OUT_DIR="${OUT_DIR:-$REPO_ROOT/dist}"
BUILD_TYPE="${BUILD_TYPE:-RelWithDebInfo}"
JOBS="${JOBS:-$(nproc)}"
STAGE_NAME="nexterm-engine-windows-x64"

PACKAGES="
    git make perl patch zip
    mingw-w64-ucrt-x86_64-gcc
    mingw-w64-ucrt-x86_64-cmake
    mingw-w64-ucrt-x86_64-ninja
    mingw-w64-ucrt-x86_64-pkgconf
    mingw-w64-ucrt-x86_64-ntldd
    mingw-w64-ucrt-x86_64-openssl
    mingw-w64-ucrt-x86_64-curl
    mingw-w64-ucrt-x86_64-libssh2
    mingw-w64-ucrt-x86_64-libvncserver
    mingw-w64-ucrt-x86_64-libyuv
    mingw-w64-ucrt-x86_64-opus
    mingw-w64-ucrt-x86_64-libvpx
    mingw-w64-ucrt-x86_64-libsodium
    mingw-w64-ucrt-x86_64-zstd
    mingw-w64-ucrt-x86_64-libwebp
    mingw-w64-ucrt-x86_64-bzip2
    mingw-w64-ucrt-x86_64-zlib
    mingw-w64-ucrt-x86_64-libjpeg-turbo
    mingw-w64-ucrt-x86_64-libpng
    mingw-w64-ucrt-x86_64-lzo2
"

require_ucrt64() {
    if [ "${MSYSTEM:-}" != "UCRT64" ]; then
        echo "run this in an MSYS2 UCRT64 shell (MSYSTEM=UCRT64), not ${MSYSTEM:-a non-MSYS2 shell}" >&2
        exit 1
    fi
}

deps() {
    # shellcheck disable=SC2086
    pacman -S --needed --noconfirm $PACKAGES
}

build_freerdp() {
    rm -rf "$FREERDP_SRC"
    mkdir -p "$FREERDP_SRC"
    cd "$FREERDP_SRC"

    curl -fsSL -o freerdp.tar.gz \
        "https://github.com/FreeRDP/FreeRDP/archive/refs/tags/${FREERDP_VERSION}.tar.gz"
    echo "$FREERDP_SHA256  freerdp.tar.gz" | sha256sum -c -
    tar xf freerdp.tar.gz

    cmake -S "FreeRDP-${FREERDP_VERSION}" -B build -G Ninja \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_C_FLAGS="-D__STDC_NO_THREADS__=1 -Wno-incompatible-pointer-types" \
        -DUSE_UNWIND=OFF \
        -DWITH_ZLIB=ON \
        -DCMAKE_INSTALL_PREFIX="$FREERDP_DIST" \
        -DBUILD_TESTING=OFF \
        -DWITH_MANPAGES=OFF \
        -DWITH_CLIENT=ON \
        -DWITH_CLIENT_COMMON=ON \
        -DWITH_CLIENT_CHANNELS=ON \
        -DWITH_CLIENT_SDL=OFF \
        -DWITH_CLIENT_SDL3=OFF \
        -DWITH_CLIENT_WINDOWS=OFF \
        -DWITH_SERVER=OFF \
        -DWITH_SHADOW=OFF \
        -DWITH_PROXY=OFF \
        -DWITH_SAMPLE=OFF \
        -DWITH_WINPR_TOOLS=OFF \
        -DWITH_FFMPEG=OFF \
        -DWITH_DSP_FFMPEG=OFF \
        -DWITH_VIDEO_FFMPEG=OFF \
        -DWITH_SWSCALE=OFF \
        -DWITH_OPENH264=OFF \
        -DWITH_MEDIA_FOUNDATION=OFF \
        -DWITH_FDK_AAC=OFF \
        -DWITH_OPUS=OFF \
        -DWITH_CAIRO=OFF \
        -DWITH_JPEG=OFF \
        -DWITH_WEBP=OFF \
        -DWITH_FUSE=OFF \
        -DWITH_CUPS=OFF \
        -DWITH_KRB5=OFF \
        -DWITH_PKCS11=OFF \
        -DWITH_AAD=OFF \
        -DWITH_JSON_DISABLED=ON \
        -DWITH_URIPARSER=OFF \
        -DWITH_WEBVIEW_AAD_AUTH_HELPER=OFF \
        -DWITH_SSO_MIB=OFF \
        -DWITH_RDTK=OFF \
        -DCHANNEL_URBDRC=OFF \
        -DCHANNEL_URBDRC_CLIENT=OFF \
        -DCHANNEL_RDPECAM=OFF \
        -DCHANNEL_TSMF=OFF
    cmake --build build -j"$JOBS"
    cmake --install build
}

build_libvnc() {
    rm -rf "$LIBVNC_SRC"
    mkdir -p "$LIBVNC_SRC"
    cd "$LIBVNC_SRC"

    curl -fsSL -o libvnc.tar.gz \
        "https://github.com/LibVNC/libvncserver/archive/refs/tags/LibVNCServer-${LIBVNC_VERSION}.tar.gz"
    echo "$LIBVNC_SHA256  libvnc.tar.gz" | sha256sum -c -
    tar xf libvnc.tar.gz

    cd "libvncserver-LibVNCServer-${LIBVNC_VERSION}"
    patch -p1 < "$ENGINE_SRC/third_party/libvncserver/patches/libvncclient-accept-screen-id-zero.patch"
    patch -p1 < "$ENGINE_SRC/third_party/libvncserver/patches/libvncclient-pinned-certificates.patch"

    cmake -B build -G Ninja \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_POLICY_VERSION_MINIMUM=3.5 \
        -DCMAKE_INSTALL_PREFIX="$LIBVNC_DIST" \
        -DWITH_GNUTLS=OFF \
        -DWITH_OPENSSL=ON \
        -DWITH_GCRYPT=OFF \
        -DWITH_SDL=OFF \
        -DWITH_GTK=OFF \
        -DWITH_FFMPEG=OFF \
        -DWITH_SYSTEMD=OFF \
        -DWITH_EXAMPLES=OFF \
        -DWITH_TESTS=OFF \
        -DBUILD_SHARED_LIBS=ON
    cmake --build build -j"$JOBS"
    cmake --install build
}

build_engine() {
    if [ ! -f "$FREERDP_DIST/lib/pkgconfig/freerdp3.pc" ]; then
        echo "FreeRDP is not built yet: run $0 freerdp first" >&2
        exit 1
    fi
    export PKG_CONFIG_PATH="$FREERDP_DIST/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
    cmake -S "$ENGINE_SRC" -B "$ENGINE_BUILD" -G Ninja -DCMAKE_BUILD_TYPE="$BUILD_TYPE"
    cmake --build "$ENGINE_BUILD" -j"$JOBS"
    cd "$ENGINE_BUILD"
    objcopy --only-keep-debug nexterm-engine.exe nexterm-engine.debug
    objcopy --strip-debug --add-gnu-debuglink=nexterm-engine.debug nexterm-engine.exe
}

copy_dlls() {
    local dest="$2" system32 queue=("$1") seen=" "
    system32="$(cygpath -u "${SYSTEMROOT:-C:/Windows}")/System32"
    while [ "${#queue[@]}" -gt 0 ]; do
        local file="${queue[0]}" dll key source
        queue=("${queue[@]:1}")
        for dll in $(objdump -p "$file" | sed -n 's/^[[:space:]]*DLL Name: //p' | tr -d '\r'); do
            key="$(printf '%s' "$dll" | tr '[:upper:]' '[:lower:]')"
            case "$seen" in *" $key "*) continue ;; esac
            seen="$seen$key "
            case "$key" in api-ms-*|ext-ms-*) continue ;; esac
            if [ -f "$FREERDP_DIST/bin/$dll" ]; then
                source="$FREERDP_DIST/bin/$dll"
            elif [ -f "$LIBVNC_DIST/bin/$dll" ]; then
                source="$LIBVNC_DIST/bin/$dll"
            elif [ -f "/ucrt64/bin/$dll" ]; then
                source="/ucrt64/bin/$dll"
            elif [ -f "$system32/$dll" ]; then
                continue
            else
                echo "missing DLL: $dll (needed by $(basename "$file"))" >&2
                return 1
            fi
            cp "$source" "$dest/$dll"
            queue+=("$dest/$dll")
        done
    done
}

package() {
    local stage="$OUT_DIR/$STAGE_NAME"
    rm -rf "$stage" "$OUT_DIR/$STAGE_NAME.zip"
    mkdir -p "$stage/licenses/nexterm-moonlight" "$stage/licenses/nexterm-rustdesk" "$stage/licenses/openh264"

    cp "$ENGINE_BUILD/nexterm-engine.exe" "$ENGINE_BUILD/nexterm-moonlight.exe" "$ENGINE_BUILD/nexterm-rustdesk.exe" "$stage/"
    copy_dlls "$stage/nexterm-engine.exe" "$stage"
    copy_dlls "$stage/nexterm-moonlight.exe" "$stage"
    copy_dlls "$stage/nexterm-rustdesk.exe" "$stage"
    cp "$ENGINE_BUILD/_deps/moonlight_common-src/LICENSE.txt" "$stage/licenses/nexterm-moonlight/"
    mkdir -p "$stage/ossl-modules"
    cp /ucrt64/lib/ossl-modules/legacy.dll "$stage/ossl-modules/"
    copy_dlls "$stage/ossl-modules/legacy.dll" "$stage"
    cp "$ENGINE_SRC/helpers/rustdesk/LICENSE" "$stage/licenses/nexterm-rustdesk/"
    cp "$ENGINE_SRC/third_party/openh264/BINARY_LICENSE.txt" "$stage/licenses/openh264/"

    if ls "$stage" | grep -iE '^(lib)?(avcodec|avutil|avformat|swscale|swresample|x264|x265|openh264)'; then
        echo "the package would contain a codec library" >&2
        exit 1
    fi

    (cd "$OUT_DIR" && zip -qr "$STAGE_NAME.zip" "$STAGE_NAME")
    ls -la "$stage" "$OUT_DIR/$STAGE_NAME.zip"
}

require_ucrt64
case "${1:-}" in
    deps)    deps ;;
    freerdp) build_freerdp ;;
    libvnc)  build_libvnc ;;
    engine)  build_engine ;;
    package) package ;;
    all)     deps; build_freerdp; build_libvnc; build_engine; package ;;
    *)
        echo "usage: $0 {deps|freerdp|libvnc|engine|package|all}" >&2
        exit 1
        ;;
esac
