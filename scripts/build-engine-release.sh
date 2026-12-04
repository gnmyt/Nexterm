#!/bin/sh
set -eux

REPO_ROOT="${REPO_ROOT:-$(pwd)}"
ENGINE_SRC="$REPO_ROOT/engine"
LIBVNC_SRC="$REPO_ROOT/engine/third_party/libvncserver/build"
LIBVNC_DIST="$LIBVNC_SRC/dist"
LIBVNC_VERSION="${LIBVNC_VERSION:-0.9.15}"
LIBVNC_SHA256="${LIBVNC_SHA256:-62352c7795e231dfce044beb96156065a05a05c974e5de9e023d688d8ff675d7}"
OUT_DIR="${OUT_DIR:-$REPO_ROOT/dist}"
ARCH="${ARCH:-$(uname -m)}"

if command -v apk >/dev/null 2>&1; then
    PKG_MGR="apk"
elif command -v apt-get >/dev/null 2>&1; then
    PKG_MGR="apt"
else
    echo "no supported package manager found (need apk or apt-get)" >&2
    exit 1
fi

APK_ENGINE="
    build-base cmake git pkgconf perl
    libssh2-dev openssl-dev curl-dev
    libvncserver-dev libyuv-dev libyuv libva-dev bzip2-dev zlib-dev
    freerdp-dev opus-dev libvpx-dev libsodium-dev zstd-dev libwebp-dev libxcb-dev
"
APK_WEBVIEW="
    webkit2gtk-6.0-dev gtk4.0-dev
"
APK_LIBVNC="
    build-base cmake patch curl ca-certificates tar
    libjpeg-turbo-dev libpng-dev zlib-dev openssl-dev lzo-dev
"

APT_ENGINE="
    build-essential cmake git pkg-config ca-certificates perl
    libssh2-1-dev libssl-dev libcurl4-openssl-dev
    libvncserver-dev libyuv-dev libva-dev libbz2-dev zlib1g-dev
    freerdp3-dev libopus-dev libvpx-dev libsodium-dev libzstd-dev libwebp-dev
    libxcb1-dev libxcb-shm0-dev libxcb-damage0-dev libxcb-xfixes0-dev
    file
"

APT_WEBVIEW="
    libwebkitgtk-6.0-dev libgtk-4-dev
"

APT_LIBVNC="
    build-essential cmake patch curl ca-certificates
    libjpeg-dev libpng-dev zlib1g-dev libssl-dev liblzo2-dev
"

apt_setup_repos() {
    [ -f /etc/apt/sources.list.d/backports.list ] && return 0
    [ -r /etc/os-release ] || return 0
    . /etc/os-release
    [ "${ID:-}" = "debian" ] || return 0
    [ "${VERSION_CODENAME:-}" = "bookworm" ] || return 0
    echo "deb http://deb.debian.org/debian bookworm-backports main" \
        > /etc/apt/sources.list.d/backports.list
}

pkg_install() {
    if [ "$PKG_MGR" = "apk" ]; then
        apk add --no-cache $1
    else
        export DEBIAN_FRONTEND=noninteractive
        apt_setup_repos
        apt-get update
        apt-get install -y --no-install-recommends $1
    fi
}

deps_engine() {
    if [ "$PKG_MGR" = "apk" ]; then pkg_install "$APK_ENGINE"; else pkg_install "$APT_ENGINE"; fi
}

deps_libvnc() {
    if [ "$PKG_MGR" = "apk" ]; then pkg_install "$APK_LIBVNC"; else pkg_install "$APT_LIBVNC"; fi
}

deps_webview() {
    if [ "$PKG_MGR" = "apk" ]; then pkg_install "$APK_WEBVIEW"; else pkg_install "$APT_WEBVIEW"; fi
}

deps_all() {
    deps_engine
    deps_webview
    deps_libvnc
    if [ "$PKG_MGR" = "apk" ]; then
        pkg_install "cmake git curl curl-dev ca-certificates patchelf tar"
    else
        pkg_install "cmake git curl libcurl4-openssl-dev file ca-certificates patchelf tar"
    fi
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
    patch -p1 < "$REPO_ROOT/engine/third_party/libvncserver/patches/libvncclient-accept-screen-id-zero.patch"
    patch -p1 < "$REPO_ROOT/engine/third_party/libvncserver/patches/libvncclient-pinned-certificates.patch"

    cmake -B build \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_POLICY_VERSION_MINIMUM=3.5 \
        -DWITH_GNUTLS=OFF \
        -DCMAKE_INSTALL_PREFIX="$LIBVNC_DIST" \
        -DWITH_EXAMPLES=OFF \
        -DWITH_TESTS=OFF \
        -DBUILD_SHARED_LIBS=ON
    cmake --build build -j"$(nproc)"
    cmake --install build
    strip "$LIBVNC_DIST/lib"/libvnc*.so.*.* 2>/dev/null || true
}

install_patched_libvnc() {
    dest="$1"
    [ -f "$LIBVNC_DIST/lib/libvncclient.so.1" ] || return 0
    cp -L "$LIBVNC_DIST/lib/libvncclient.so.1" "$dest/libvncclient.so.1"
}

build_engine() {
    cd "$ENGINE_SRC"
    mkdir -p build
    cd build
    cmake .. -DCMAKE_BUILD_TYPE=RelWithDebInfo
    make -j"$(nproc)"
    if command -v objcopy >/dev/null 2>&1; then
        objcopy --only-keep-debug nexterm-engine nexterm-engine.debug 2>/dev/null || true
        strip --strip-debug --keep-file-symbols nexterm-engine 2>/dev/null \
            || strip --strip-debug nexterm-engine 2>/dev/null || true
        objcopy --add-gnu-debuglink=nexterm-engine.debug nexterm-engine 2>/dev/null || true
    else
        strip --strip-debug nexterm-engine 2>/dev/null || true
    fi
    file nexterm-engine || true
}

is_system_lib() {
    case "$1" in
        libc.so.*|libm.so.*|libpthread.so.*|libdl.so.*|librt.so.*) return 0 ;;
        libresolv.so.*|libnsl.so.*|libutil.so.*|libcrypt.so.*) return 0 ;;
        ld-linux*.so.*|linux-vdso.so.*|linux-gate.so.*) return 0 ;;
    esac
    return 1
}

is_host_lib() {
    case "$1" in
        libfreerdp3.so.*|libfreerdp-client3.so.*|libwinpr3.so.*|libwinpr-tools3.so.*) return 0 ;;
        libavcodec.so.*|libavutil.so.*|libswscale.so.*|libswresample.so.*|libavformat.so.*) return 0 ;;
    esac
    return 1
}

collect_deps_into() {
    target="$1"; dest="$2"
    readelf -d "$target" 2>/dev/null | sed -n 's/.*(NEEDED).*\[\(.*\)\]/\1/p' | while read -r base; do
        if is_system_lib "$base" || is_host_lib "$base"; then continue; fi
        [ -e "$dest/$base" ] && continue
        lib=$(ldd "$target" 2>/dev/null | awk -v name="$base" '$1 == name && $3 ~ /^\// { print $3; exit }')
        if [ -n "$lib" ] && [ -f "$lib" ]; then
            cp -L "$lib" "$dest/$base"
        fi
    done
}

package() {
    rm -rf "$OUT_DIR"
    STAGE="$OUT_DIR/nexterm-engine-linux-$ARCH"
    mkdir -p "$STAGE/lib"

    cp "$ENGINE_SRC/build/nexterm-engine" "$STAGE/nexterm-engine"
    cp "$ENGINE_SRC/build/nexterm-webview" "$STAGE/nexterm-webview" 2>/dev/null || true
    cp "$ENGINE_SRC/build/nexterm-moonlight" "$ENGINE_SRC/build/nexterm-rustdesk" "$STAGE/"
    mkdir -p "$STAGE/licenses/nexterm-moonlight" "$STAGE/licenses/nexterm-rustdesk" "$STAGE/licenses/openh264"
    cp "$ENGINE_SRC/build/_deps/moonlight_common-src/LICENSE.txt" "$STAGE/licenses/nexterm-moonlight/"
    cp "$ENGINE_SRC/helpers/rustdesk/LICENSE" "$STAGE/licenses/nexterm-rustdesk/"
    cp "$ENGINE_SRC/third_party/openh264/BINARY_LICENSE.txt" "$STAGE/licenses/openh264/"

    pass=0
    while [ "$pass" -lt 6 ]; do
        before=$(find "$STAGE/lib" -name '*.so*' | wc -l)
        collect_deps_into "$STAGE/nexterm-engine" "$STAGE/lib"
        collect_deps_into "$STAGE/nexterm-moonlight" "$STAGE/lib"
        collect_deps_into "$STAGE/nexterm-rustdesk" "$STAGE/lib"
        find "$STAGE/lib" -name '*.so*' -type f | while read -r so; do
            collect_deps_into "$so" "$STAGE/lib"
        done
        after=$(find "$STAGE/lib" -name '*.so*' | wc -l)
        [ "$before" = "$after" ] && break
        pass=$((pass + 1))
    done

    install_patched_libvnc "$STAGE/lib"

    if ls "$STAGE/lib" | grep -E '^lib(avcodec|avutil|avformat|swscale|swresample|x264|x265|xvidcore|openh264)\.'; then
        echo "the archive would contain a codec library" >&2
        exit 1
    fi

    patchelf --set-rpath '$ORIGIN/lib' "$STAGE/nexterm-engine" "$STAGE/nexterm-moonlight" "$STAGE/nexterm-rustdesk"
    find "$STAGE/lib" -maxdepth 1 -name '*.so*' -type f | while read -r so; do
        patchelf --set-rpath '$ORIGIN' "$so" || true
    done

    tar -czf "$OUT_DIR/nexterm-engine-linux-$ARCH.tar.gz" \
        -C "$OUT_DIR" "nexterm-engine-linux-$ARCH"
    ls -la "$STAGE/" "$STAGE/lib/" "$OUT_DIR/"
}

pkg() {
    : "${PKG_VERSION:?PKG_VERSION must be set (e.g. 1.2.3)}"
    PKG_ARCH="${PKG_ARCH:-amd64}"
    export PKG_VERSION PKG_ARCH

    if ! command -v nfpm >/dev/null 2>&1; then
        echo "nfpm not found; install from https://nfpm.goreleaser.com/" >&2
        exit 1
    fi
    if ! command -v patchelf >/dev/null 2>&1; then
        echo "patchelf required" >&2
        exit 1
    fi

    PKG_STAGE="$REPO_ROOT/stage/engine"
    rm -rf "$REPO_ROOT/stage"
    mkdir -p "$PKG_STAGE/lib"

    cp "$ENGINE_SRC/build/nexterm-engine" "$ENGINE_SRC/build/nexterm-moonlight" "$ENGINE_SRC/build/nexterm-rustdesk" "$PKG_STAGE/"
    patchelf --set-rpath '/usr/lib/nexterm-engine' "$PKG_STAGE/nexterm-engine" "$PKG_STAGE/nexterm-moonlight" "$PKG_STAGE/nexterm-rustdesk"

    cp "$ENGINE_SRC/build/nexterm-webview" "$PKG_STAGE/nexterm-webview" 2>/dev/null || true
    cp "$ENGINE_SRC/build/_deps/moonlight_common-src/LICENSE.txt" "$PKG_STAGE/nexterm-moonlight-LICENSE.txt"

    for jpeg in \
        /usr/lib/x86_64-linux-gnu/libjpeg.so.62 \
        /usr/lib/aarch64-linux-gnu/libjpeg.so.62 \
        /usr/lib/x86_64-linux-gnu/libjpeg.so.8 \
        /usr/lib/aarch64-linux-gnu/libjpeg.so.8 \
        /usr/lib64/libjpeg.so.62 \
        /usr/lib64/libjpeg.so.8 ; do
        if [ -f "$jpeg" ]; then
            cp -L "$jpeg" "$PKG_STAGE/lib/$(basename "$jpeg")"
            break
        fi
    done
    install_patched_libvnc "$PKG_STAGE/lib"

    find "$PKG_STAGE/lib" -maxdepth 1 -name '*.so*' -type f | while read -r so; do
        patchelf --set-rpath '$ORIGIN' "$so" || true
    done

    case "$ARCH" in
        x64|amd64|x86_64)  DEB_ARCH=amd64;  RPM_ARCH=x86_64 ;;
        arm64|aarch64)     DEB_ARCH=arm64;  RPM_ARCH=aarch64 ;;
        *)                  DEB_ARCH="$ARCH"; RPM_ARCH="$ARCH" ;;
    esac

    cd "$REPO_ROOT"

    PKG_ARCH="$DEB_ARCH" nfpm pkg \
        --config packaging/nfpm-engine.yaml \
        --packager deb \
        --target "$OUT_DIR/nexterm-engine_${PKG_VERSION}_${DEB_ARCH}.deb"

    PKG_ARCH="$RPM_ARCH" nfpm pkg \
        --config packaging/nfpm-engine.yaml \
        --packager rpm \
        --target "$OUT_DIR/nexterm-engine-${PKG_VERSION}-1.${RPM_ARCH}.rpm"

    ls -la "$OUT_DIR"/*.deb "$OUT_DIR"/*.rpm
}

install_nfpm() {
    if command -v nfpm >/dev/null 2>&1; then return 0; fi
    NFPM_VERSION="${NFPM_VERSION:-2.49.0}"
    case "$(uname -m)" in
        x86_64|amd64) NFPM_HOST_ARCH=x86_64 ;;
        aarch64|arm64) NFPM_HOST_ARCH=arm64 ;;
        *) NFPM_HOST_ARCH=x86_64 ;;
    esac
    URL="https://github.com/goreleaser/nfpm/releases/download/v${NFPM_VERSION}/nfpm_${NFPM_VERSION}_Linux_${NFPM_HOST_ARCH}.tar.gz"
    TMP="$(mktemp -d)"
    curl -fsSL "$URL" -o "$TMP/nfpm.tar.gz"
    tar -xzf "$TMP/nfpm.tar.gz" -C "$TMP" nfpm
    install -m 0755 "$TMP/nfpm" /usr/local/bin/nfpm
    rm -rf "$TMP"
}

case "${1:-}" in
    deps-engine) deps_engine ;;
    deps-webview) deps_webview ;;
    deps-libvnc) deps_libvnc ;;
    libvnc)      build_libvnc ;;
    deps-all)    deps_all ;;
    engine)      build_engine ;;
    package)     package ;;
    pkg)         install_nfpm; pkg ;;
    install-nfpm) install_nfpm ;;
    all)         deps_all; build_libvnc; build_engine; package ;;
    all-with-pkg) deps_all; build_libvnc; build_engine; package; install_nfpm; pkg ;;
    *)
        echo "usage: $0 {deps-engine|deps-webview|deps-libvnc|deps-all|libvnc|engine|package|pkg|install-nfpm|all|all-with-pkg}" >&2
        exit 1
        ;;
esac
