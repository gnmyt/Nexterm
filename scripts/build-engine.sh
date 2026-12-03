#!/bin/bash

set -e

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
PROJECT_ROOT="$(dirname "$SCRIPT_DIR")"
ENGINE_SRC="$PROJECT_ROOT/engine"
ENGINE_BUILD="$ENGINE_SRC/build"
LIBVNC_LIB="$PROJECT_ROOT/engine/third_party/libvncserver/build/dist/lib"
ENGINE_PID=""

ENGINE_LOG_LEVEL=${LOG_LEVEL:-info}
ENGINE_HOST=${ENGINE_HOST:-127.0.0.1}
ENGINE_PORT=${ENGINE_PORT:-7800}

if [ -n "$LOCAL_ENGINE_TOKEN" ] && [ -z "$REGISTRATION_TOKEN" ]; then
    export REGISTRATION_TOKEN="$LOCAL_ENGINE_TOKEN"
fi

cleanup() {
    [ -n "$ENGINE_PID" ] && kill $ENGINE_PID 2>/dev/null
    exit 0
}
trap cleanup SIGINT SIGTERM

ensure_libvnc_built() {
    [[ -f "$LIBVNC_LIB/libvncclient.so.1" ]] && return 0

    echo "[engine] Building patched libvncclient (one time)..."
    if ! REPO_ROOT="$PROJECT_ROOT" sh "$SCRIPT_DIR/build-engine-release.sh" libvnc \
            > "$PROJECT_ROOT/engine/third_party/libvncserver/build.log" 2>&1; then
        echo "[engine] libvncclient build failed, using the system library instead."
        echo "[engine] Remote displays will not resize on TigerVNC 1.14+."
        echo "[engine] See engine/third_party/libvncserver/build.log"
        return 0
    fi
    echo "[engine] Patched libvncclient built"
}

build() {
    echo "[engine] Building nexterm-engine..."

    ensure_libvnc_built

    mkdir -p "$ENGINE_BUILD"
    cd "$ENGINE_BUILD"

    cmake "$ENGINE_SRC" \
        -DCMAKE_BUILD_TYPE=${BUILD_TYPE:-Debug}

    make -j$(nproc)
    echo "[engine] Build complete"
}

start_engine() {
    [ -n "$ENGINE_PID" ] && kill $ENGINE_PID 2>/dev/null && sleep 1
    echo "[engine] Starting (log level: $ENGINE_LOG_LEVEL, server: $ENGINE_HOST:$ENGINE_PORT)..."

    if [[ -f "$LIBVNC_LIB/libvncclient.so.1" ]]; then
        export LD_LIBRARY_PATH="$LIBVNC_LIB:$LD_LIBRARY_PATH"
    fi

    "$ENGINE_BUILD/nexterm-engine" \
        --host "$ENGINE_HOST" \
        --port "$ENGINE_PORT" \
        --log "$ENGINE_LOG_LEVEL" &
    ENGINE_PID=$!
}

build && start_engine

if command -v inotifywait >/dev/null 2>&1; then
    echo "[engine] Watching for changes..."
    while inotifywait -r -e modify,create,delete \
        "$ENGINE_SRC/src" \
        "$PROJECT_ROOT/schema" 2>/dev/null; do
        echo "[engine] Changes detected, rebuilding..."
        build && start_engine
    done
else
    echo "[engine] inotifywait not found; running without rebuild watcher"
    wait "$ENGINE_PID"
fi
