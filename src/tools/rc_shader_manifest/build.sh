#!/usr/bin/env bash
# Builds out/tools/rc_shader_manifest against out/gpu/librcgpu.so.
# Prerequisite: build librcgpu.so first (cmake -B out/gpu -S src/gpu -GNinja && ninja -C out/gpu rcgpu).
set -euo pipefail

ROOT="$(cd -- "$(dirname -- "$0")/../../.." && pwd)"
SRC_DIR="$ROOT/src/tools/rc_shader_manifest"
OUT_DIR="${1:-$ROOT/out/tools}"
mkdir -p "$OUT_DIR"

if [[ ! -f "$ROOT/out/gpu/librcgpu.so" ]]; then
    echo "Missing $ROOT/out/gpu/librcgpu.so — build rcgpu first." >&2
    exit 1
fi

CXX="${CXX:-g++}"
"$CXX" -std=c++23 -O2 -g \
    -I"$ROOT/src/gpu" \
    -I"$ROOT/src/gpu/shim" \
    -I"$ROOT/src/gpu/third_party/half/include" \
    -I"$ROOT/src/gpu/externals/gcn/include" \
    "$SRC_DIR/main.cpp" \
    -L"$ROOT/out/gpu" -lrcgpu \
    -lxxhash -lminiz \
    -Wl,--unresolved-symbols=ignore-in-shared-libs \
    -Wl,-rpath,'$ORIGIN/../gpu' -Wl,-rpath,"$ROOT/out/gpu" \
    -o "$OUT_DIR/rc_shader_manifest"

echo "Built $OUT_DIR/rc_shader_manifest"
