#!/usr/bin/env bash
# Builds the rcps4 probe binaries. Deps: run libs/setup-deps.sh once, and build
# the rcgpu GPU library first for the graphics link:
#   (cmake -S src/gpu -B out/gpu -GNinja && ninja -C out/gpu rcgpu)
# Usage: bash src/loader/build.sh [cpu|gpu|all] [out-dir]
#   cpu: rcps4-probe with the stub GPU (no graphics, boots to GPU gate)
#   gpu: rcps4-gpu against out/gpu/librcgpu.so
set -euo pipefail
ROOT="$(cd -- "$(dirname -- "$0")/../.." && pwd)"
BB="$ROOT/external/bloodborne_pc"
MODE="${1:-all}"
OUT="${2:-$ROOT/out/rcps4-build}"
mkdir -p "$OUT/objs" "$OUT/atrac9"
CC="${CC:-cc}"
CXX="${CXX:-g++}"
INCL="$(pkg-config --cflags vulkan sdl3)"
LIBS="$(pkg-config --libs vulkan sdl3)"

for s in "$ROOT"/libs/libatrac9/*.c; do
    base="$(basename "${s%.c}")"
    o="$OUT/atrac9/$base.o"
    EXTRA_FLAGS="-O3 -mavx2"
    if [[ "$base" == "imdct" || "$base" == "decoder" ]]; then
        EXTRA_FLAGS="-O3 -ffast-math -mavx2 -mfma -funroll-loops"
    fi
    [[ "$o" -nt "$s" ]] || "$CC" -std=c99 $EXTRA_FLAGS -g -w -c "$s" -o "$o"
done
ar rcs "$OUT/libatrac9.a" "$OUT"/atrac9/*.o

cob() { # cob <src> [cflags] — compile C if stale
    local o="$OUT/objs/$(basename "${1%.*}").o"
    local flags="${2:--O2}"
    [[ "$o" -nt "$1" ]] || "$CC" -std=c11 $flags -g -Wall -pthread -no-pie \
        $INCL -I"$ROOT/src" -I"$ROOT/src/runtime" -I"$ROOT/libs/libatrac9" -I"$BB" -c "$1" -o "$o"
}
cxxob() { # cxxob <src> — compile C++ if stale
    local o="$OUT/objs/$(basename "${1%.*}").o"
    [[ "$o" -nt "$1" ]] || "$CXX" -std=c++20 -O2 -g -Wall -pthread -no-pie \
        -I"$ROOT/src" -I"$ROOT/src/runtime" -I"$ROOT/libs" -c "$1" -o "$o"
}

for s in "$ROOT"/src/loader/probe.c "$ROOT"/src/loader/stub_gpu.c \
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
for s in "$ROOT"/src/runtime/rcps4_resolve.cpp "$ROOT"/src/runtime/imports.cpp \
         "$ROOT"/src/runtime/forward.cpp "$ROOT"/src/runtime/resolve_copy.cpp \
         "$ROOT"/src/runtime/resolve_stub.cpp "$ROOT"/src/runtime/resolve_adapt.cpp \
         "$ROOT"/src/runtime/stub_extra.cpp "$ROOT"/src/runtime/playgo.cpp \
         "$ROOT"/src/runtime/resolve_chain.cpp "$ROOT"/src/runtime/posix_file.cpp \
         "$ROOT"/src/runtime/sync_extra.cpp "$ROOT"/src/runtime/trace_gpu.cpp \
         "$ROOT"/src/common/trophy_db.cpp \
         "$ROOT"/src/loader/redzone_aot.cpp \
         "$ROOT"/src/runtime/runtime_hook.cpp \
         "$ROOT"/src/runtime/runtime_occlusion_static.cpp \
         "$ROOT"/src/runtime/runtime_mouse_camera.cpp \
         "$ROOT"/src/runtime/runtime_exit_menu.cpp \
         "$ROOT"/src/runtime/runtime_host_glyphs.cpp \
         "$ROOT"/src/loader/patch_engine.cpp; do cxxob "$s"; done
# rcps4: dispatch refill MUST use /usr/include (v341), the same headers
# librcgpu was built with (its CMake found system FindVulkan despite
# CMAKE_PREFIX_PATH; /usr/local v365 would mismatch DispatchLoaderDynamic's
# layout and fill the wrong slots).
ro="$OUT/objs/dispatch_refill.o"; rs="$ROOT/src/runtime/dispatch_refill.cpp"
[[ "$ro" -nt "$rs" ]] || "$CXX" -std=c++20 -O2 -g -Wall -pthread -no-pie \
    -DVK_NO_PROTOTYPES -I/usr/include -I"$ROOT/src" -I"$ROOT/src/runtime" -c "$rs" -o "$ro"

if [[ $MODE == cpu || $MODE == all ]]; then
    # shellcheck disable=SC2086
    "$CXX" -no-pie -pthread -rdynamic $OUT/objs/*.o "$OUT/libatrac9.a" -lm \
        $LIBS -ldl -o "$OUT/rcps4-probe" && echo "built $OUT/rcps4-probe"
fi
if [[ $MODE == gpu || $MODE == all ]]; then
    OBJS=$(ls "$OUT"/objs/*.o | grep -v stub_gpu.o)
    # shellcheck disable=SC2086
    "$CXX" -no-pie -pthread -rdynamic $OBJS "$OUT/libatrac9.a" -lm \
        -L"$ROOT/out/gpu" -lrcgpu -Wl,-rpath,'$ORIGIN' -Wl,-rpath,'$ORIGIN/lib' -Wl,-rpath,"$ROOT/out/gpu" $LIBS -ldl \
        -o "$OUT/rcps4-gpu" && echo "built $OUT/rcps4-gpu"
fi
