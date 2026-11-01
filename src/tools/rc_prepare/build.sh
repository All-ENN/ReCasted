#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd -- "$(dirname -- "$0")/../../.." && pwd)"
TARGET="${1:-all}"
OUT="${2:-$ROOT/out/tools}"

mkdir -p "$OUT"

build_linux() {
    echo "[rc_prepare] Building Linux binary ($OUT/rc_prepare)..."
    ${CXX:-g++} -std=c++20 -O2 \
        "$ROOT/src/tools/rc_prepare/main.cpp" \
        "$ROOT/src/tools/rc_prepare/rc_prepare.cpp" \
        -o "$OUT/rc_prepare"
    echo "[rc_prepare] Linux binary built: $OUT/rc_prepare"
}

build_windows() {
    echo "[rc_prepare] Building Windows binary ($OUT/rc_prepare.exe)..."
    ${WIN_CXX:-x86_64-w64-mingw32-g++} -std=c++20 -O2 \
        "$ROOT/src/tools/rc_prepare/main.cpp" \
        "$ROOT/src/tools/rc_prepare/rc_prepare.cpp" \
        -o "$OUT/rc_prepare.exe"
    echo "[rc_prepare] Windows binary built: $OUT/rc_prepare.exe"
}

case "$TARGET" in
    linux)
        build_linux
        ;;
    windows|win)
        build_windows
        ;;
    all)
        build_linux
        build_windows
        ;;
    *)
        echo "Usage: $0 [linux|windows|all] [out-dir]"
        exit 1
        ;;
esac
