#!/usr/bin/env bash
# Builds the rcps4 Windows binaries via MinGW-w64 cross-compiler (x86_64-w64-mingw32).
# Produces out/windows/bin/rcps4-probe.exe and bundles the required MinGW/SDL3 runtime DLLs.
# Usage: bash src/loader/build_win.sh [out-dir]
set -euo pipefail
ROOT="$(cd -- "$(dirname -- "$0")/../.." && pwd)"
BB="$ROOT/external/bloodborne_pc"
OUT="${1:-$ROOT/out/windows/bin}"
BUILD_TMP="$ROOT/out/windows/build"
mkdir -p "$OUT" "$BUILD_TMP/objs" "$BUILD_TMP/atrac9"

CC="${CC:-x86_64-w64-mingw32-gcc}"
CXX="${CXX:-x86_64-w64-mingw32-g++}"
AR="${AR:-x86_64-w64-mingw32-ar}"
PKG_CONFIG="${PKG_CONFIG:-x86_64-w64-mingw32-pkg-config}"

echo "== Checking MinGW toolchain =="
for tool in "${CC%% *}" "${CXX%% *}" "${AR%% *}" "${PKG_CONFIG%% *}"; do
    command -v "$tool" >/dev/null || { echo "Missing tool: $tool" >&2; exit 1; }
done

INCL="$($PKG_CONFIG --cflags sdl3 vulkan 2>/dev/null || echo "-I/usr/x86_64-w64-mingw32/sys-root/mingw/include")"
LIBS="$($PKG_CONFIG --libs sdl3 vulkan 2>/dev/null || echo "-lSDL3 -lvulkan-1")"

OPT_FLAGS="-O2 -march=x86-64-v3 -mprefer-vector-width=128 -g1 -fno-strict-aliasing -fomit-frame-pointer"

echo "== Compiling libatrac9 for Win64 =="
for s in "$ROOT"/libs/libatrac9/*.c; do
    base="$(basename "${s%.c}")"
    o="$BUILD_TMP/atrac9/$base.o"
    EXTRA_FLAGS="-O3 -mavx2"
    if [[ "$base" == "imdct" || "$base" == "decoder" ]]; then
        EXTRA_FLAGS="-O3 -ffast-math -mavx2 -mfma -funroll-loops"
    fi
    [[ "$o" -nt "$s" ]] || $CC -std=c99 $EXTRA_FLAGS -g1 -w -c "$s" -o "$o"
done
$AR rcs "$BUILD_TMP/libatrac9.a" "$BUILD_TMP"/atrac9/*.o

cob() { # cob <src> [cflags] — compile C if stale
    local o="$BUILD_TMP/objs/$(basename "${1%.*}").o"
    local flags="${2:-$OPT_FLAGS}"
    [[ "$o" -nt "$1" ]] || $CC -std=c11 $flags -Wall -pthread \
        $INCL -I"$ROOT/src" -I"$ROOT/src/runtime" -I"$ROOT/libs/libatrac9" -I"$BB" -c "$1" -o "$o"
}
cxxob() { # cxxob <src> — compile C++ if stale
    local o="$BUILD_TMP/objs/$(basename "${1%.*}").o"
    [[ "$o" -nt "$1" ]] || $CXX -std=c++20 $OPT_FLAGS -Wall -pthread \
        $INCL -I"$ROOT/src" -I"$ROOT/src/runtime" -I"$BB" -c "$1" -o "$o"
}

echo "== Compiling C runtime and loader =="
for s in "$ROOT"/src/loader/probe.c \
         "$ROOT"/src/runtime/compat_win.c \
         "$ROOT"/src/runtime/runtime_kernel.c "$ROOT"/src/runtime/runtime_memory.c \
         "$ROOT"/src/runtime/runtime_thread.c "$ROOT"/src/runtime/runtime_mutex.c \
         "$ROOT"/src/runtime/runtime_rwlock.c "$ROOT"/src/runtime/runtime_sema.c \
         "$ROOT"/src/runtime/runtime_file.c "$ROOT"/src/runtime/runtime_services.c \
         "$ROOT"/src/runtime/runtime_pad.c "$ROOT"/src/runtime/runtime_audio.c \
         "$ROOT"/src/runtime/runtime_content.c "$ROOT"/src/runtime/runtime_net.c \
         "$ROOT"/src/runtime/runtime_rtc.c "$ROOT"/src/runtime/runtime_savedata.c \
         "$ROOT"/src/runtime/runtime_time.c "$ROOT"/src/runtime/runtime.c \
         "$ROOT"/src/runtime/vulkan_smoke.c; do cob "$s"; done
cob "$ROOT/src/runtime/runtime_ajm.c" "-O3 -mavx2"

echo "== Compiling C++ runtime components =="
for s in "$ROOT"/src/runtime/rcps4_resolve.cpp "$ROOT"/src/runtime/imports.cpp \
         "$ROOT"/src/runtime/forward.cpp "$ROOT"/src/runtime/resolve_copy.cpp \
         "$ROOT"/src/runtime/resolve_stub.cpp "$ROOT"/src/runtime/resolve_adapt.cpp \
         "$ROOT"/src/runtime/stub_extra.cpp "$ROOT"/src/runtime/playgo.cpp \
         "$ROOT"/src/runtime/resolve_chain.cpp "$ROOT"/src/runtime/posix_file.cpp \
         "$ROOT"/src/runtime/sync_extra.cpp "$ROOT"/src/runtime/trace_gpu.cpp \
         "$ROOT"/src/runtime/dispatch_refill.cpp \
         "$ROOT"/src/common/trophy_db.cpp \
         "$ROOT"/src/loader/redzone_aot.cpp; do cxxob "$s"; done

echo "== Linking rcps4-probe.exe =="
# Linker options:
# -Wl,--disable-high-entropy-va: PS4 range (64 GiB - 1 TiB) kept free for placeholder maps.
# -Xlinker --stack -Xlinker 67108864,67108864: 64 MiB reserved AND committed stack.
$CXX -pthread \
    -Wl,--disable-high-entropy-va -Xlinker --stack -Xlinker 67108864,67108864 \
    -Wl,--allow-multiple-definition \
    -mconsole -Wl,-subsystem,console \
    "$BUILD_TMP"/objs/*.o "$BUILD_TMP/libatrac9.a" \
    "$ROOT/out/windows/gpu/librcgpu.a" \
    -L"$ROOT/out/windows/gpu/sirit/src" -lsirit \
    -lfmt -lminiz -lZydis -lZycore -lxxhash -lSDL3 -lvulkan-1 \
    -labsl_raw_hash_set -labsl_cord -labsl_cordz_info -labsl_cord_internal -labsl_cordz_functions -labsl_cordz_handle -labsl_crc_cord_state -labsl_crc32c -labsl_crc_internal -labsl_base_cpu_detect -labsl_str_format_internal -labsl_hashtablez_sampler -labsl_exponential_biased -labsl_synchronization -labsl_graphcycles_internal -labsl_kernel_timeout_internal -labsl_stacktrace -labsl_symbolize -labsl_malloc_internal -labsl_debugging_internal -labsl_demangle_internal -labsl_demangle_rust -labsl_decode_rust_punycode -labsl_utf8_for_code_point -labsl_tracing_internal -labsl_time -labsl_strings -labsl_source_location -labsl_strings_internal -labsl_civil_time -labsl_time_zone -labsl_hash -labsl_city -labsl_int128 -labsl_base -labsl_spinlock_wait -labsl_throw_delegate -labsl_raw_logging_internal -labsl_log_severity \
    -lonecore -lmincore -lws2_32 -lbcrypt -lntdll -lsynchronization -lwinmm \
    -o "$OUT/rcps4-probe.exe"
echo "Built $OUT/rcps4-probe.exe"

echo "== Staging runtime DLLs =="
SYS_ROOT="/usr/x86_64-w64-mingw32/sys-root/mingw/bin"
for dll in SDL3.dll vulkan-1.dll libwinpthread-1.dll libgcc_s_seh-1.dll libstdc++-6.dll libfmt.dll libminiz.dll libxxhash.dll; do
    if [[ -f "$SYS_ROOT/$dll" ]]; then
        cp -u "$SYS_ROOT/$dll" "$OUT/"
        echo "Staged $dll"
    fi
done
for dll in "$SYS_ROOT"/libabsl_*.dll; do
    if [[ -f "$dll" ]]; then
        cp -u "$dll" "$OUT/"
    fi
done
echo "Staged absl DLLs"

if [[ -f "$ROOT/out/windows/gpu/sirit/src/libsirit.dll" ]]; then
    cp -u "$ROOT/out/windows/gpu/sirit/src/libsirit.dll" "$OUT/"
    echo "Staged libsirit.dll"
fi


echo "Windows cross-build complete in $OUT"
