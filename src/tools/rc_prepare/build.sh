#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd -- "$(dirname -- "$0")/../../.." && pwd)"
SRC_DIR="$ROOT/src/tools/rc_prepare"
TARGET="${1:-all}"
OUT="${2:-$ROOT/out/tools}"

mkdir -p "$OUT"

build_linux() {
    echo "[rc_prepare] Building Linux binary ($OUT/rc_prepare)..."
    ${CXX:-g++} -std=c++20 -O2 \
        "$SRC_DIR/main.cpp" \
        "$SRC_DIR/rc_prepare.cpp" \
        -o "$OUT/rc_prepare"
    echo "[rc_prepare] Linux binary built: $OUT/rc_prepare"
}

build_windows() {
    echo "[rc_prepare] Building Windows binary ($OUT/rc_prepare.exe)..."
    local mingw_gxx="${WIN_CXX:-x86_64-w64-mingw32-g++}"
    local windres="${WINDRES:-x86_64-w64-mingw32-windres}"
    local res_obj="$OUT/.rc_prepare_res.o"
    trap 'rm -f "$res_obj"' RETURN

    "$windres" -I "$SRC_DIR" "$SRC_DIR/rc_prepare.rc" -O coff -o "$res_obj"

    if [[ -z "${WIN_CXX:-}" ]] && command -v clang++ >/dev/null 2>&1 && command -v ld.lld >/dev/null 2>&1 && command -v "$mingw_gxx" >/dev/null 2>&1; then
        local libgcc_dir
        libgcc_dir="$(dirname "$("$mingw_gxx" -print-libgcc-file-name)")"
        clang++ --target=x86_64-w64-mingw32 -fuse-ld=lld \
            -std=c++20 -O2 -s -static-libgcc -static-libstdc++ -pthread \
            -DRCPREPARE_NO_PSEUDO_RELOC \
            --sysroot=/usr/x86_64-w64-mingw32/sys-root/mingw \
            -L"$libgcc_dir" \
            -Wl,--disable-runtime-pseudo-reloc \
            "$SRC_DIR/main.cpp" \
            "$SRC_DIR/rc_prepare.cpp" \
            "$res_obj" \
            -o "$OUT/rc_prepare.exe"
    else
        "$mingw_gxx" -std=c++20 -O2 -s -static-libgcc -static-libstdc++ -pthread \
            -DRCPREPARE_NO_PSEUDO_RELOC \
            -Wl,--disable-runtime-pseudo-reloc \
            "$SRC_DIR/main.cpp" \
            "$SRC_DIR/rc_prepare.cpp" \
            "$res_obj" \
            -o "$OUT/rc_prepare.exe"
    fi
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
