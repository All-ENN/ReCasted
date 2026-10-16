#!/usr/bin/env bash
# Builds the rcps4 probe binaries. Deps: run libs/setup-deps.sh once, and build
# the bbport GPU library first for the graphics link:
#   (cd external/bloodborne_pc && CMAKE_PREFIX_PATH=/usr/local bash build.sh)
# Usage: bash src/loader/build.sh [cpu|gpu|all] [out-dir]
#   cpu: rcps4-probe with the bbgpu stub (no graphics, boots to GPU gate)
#   gpu: rcps4-gpu against external/bloodborne_pc/out/gpu/libbbgpu.so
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

for s in "$BB"/third_party/LibAtrac9/C/src/*.c; do
    o="$OUT/atrac9/$(basename "${s%.c}").o"
    [[ "$o" -nt "$s" ]] || "$CC" -std=c99 -O2 -g -w -c "$s" -o "$o"
done
ar rcs "$OUT/libatrac9.a" "$OUT"/atrac9/*.o

cob() { # cob <src> — compile C if stale
    local o="$OUT/objs/$(basename "${1%.*}").o"
    [[ "$o" -nt "$1" ]] || "$CC" -std=c11 -O2 -g -Wall -pthread -no-pie \
        $INCL -I"$BB" -I"$BB/src" -I"$ROOT/src/runtime" -c "$1" -o "$o"
}
cxxob() { # cxxob <src> — compile C++ if stale
    local o="$OUT/objs/$(basename "${1%.*}").o"
    [[ "$o" -nt "$1" ]] || "$CXX" -std=c++20 -O2 -g -Wall -pthread -no-pie \
        -I"$ROOT/src/runtime" -c "$1" -o "$o"
}

for s in "$ROOT"/src/loader/probe.c "$ROOT"/src/loader/stub_gpu.c \
         "$BB"/src/runtime_kernel.c "$BB"/src/runtime_memory.c \
         "$BB"/src/runtime_thread.c "$BB"/src/runtime_mutex.c \
         "$BB"/src/runtime_rwlock.c "$BB"/src/runtime_sema.c \
         "$BB"/src/runtime_file.c "$BB"/src/runtime_services.c \
         "$BB"/src/runtime_pad.c "$BB"/src/runtime_audio.c \
         "$BB"/src/runtime_content.c "$BB"/src/runtime_net.c \
         "$BB"/src/runtime_rtc.c "$BB"/src/runtime_savedata.c \
         "$BB"/src/runtime_time.c "$BB"/src/runtime.c \
         "$BB"/src/runtime_ajm.c "$BB"/src/vulkan_smoke.c; do cob "$s"; done
for s in "$ROOT"/src/runtime/rcps4_resolve.cpp "$ROOT"/src/runtime/imports.cpp \
         "$ROOT"/src/runtime/forward.cpp "$ROOT"/src/runtime/resolve_copy.cpp \
         "$ROOT"/src/runtime/resolve_stub.cpp "$ROOT"/src/runtime/resolve_adapt.cpp \
         "$ROOT"/src/runtime/stub_extra.cpp "$ROOT"/src/runtime/playgo.cpp \
         "$ROOT"/src/runtime/resolve_chain.cpp "$ROOT"/src/runtime/posix_file.cpp \
         "$ROOT"/src/runtime/sync_extra.cpp "$ROOT"/src/runtime/trace_gpu.cpp; do cxxob "$s"; done
# rcps4: dispatch refill MUST use /usr/include (v341), the same headers
# libbbgpu was built with (its CMake found system FindVulkan despite
# CMAKE_PREFIX_PATH; /usr/local v365 would mismatch DispatchLoaderDynamic's
# layout and fill the wrong slots).
ro="$OUT/objs/dispatch_refill.o"; rs="$ROOT/src/runtime/dispatch_refill.cpp"
[[ "$ro" -nt "$rs" ]] || "$CXX" -std=c++20 -O2 -g -Wall -pthread -no-pie \
    -DVK_NO_PROTOTYPES -I/usr/include -I"$ROOT/src/runtime" -c "$rs" -o "$ro"

if [[ $MODE == cpu || $MODE == all ]]; then
    # shellcheck disable=SC2086
    "$CXX" -no-pie -pthread -rdynamic $OUT/objs/*.o "$OUT/libatrac9.a" -lm \
        $LIBS -ldl -o "$OUT/rcps4-probe" && echo "built $OUT/rcps4-probe"
fi
if [[ $MODE == gpu || $MODE == all ]]; then
    OBJS=$(ls "$OUT"/objs/*.o | grep -v stub_gpu.o)
    # shellcheck disable=SC2086
    "$CXX" -no-pie -pthread -rdynamic $OBJS "$OUT/libatrac9.a" -lm \
        -L"$BB/out/gpu" -lbbgpu -Wl,-rpath,"$BB/out/gpu" $LIBS -ldl \
        -o "$OUT/rcps4-gpu" && echo "built $OUT/rcps4-gpu"
fi
