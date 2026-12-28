#!/usr/bin/env bash
# Build a portable Linux release archive (Ubuntu 24.04 / glibc 2.39 baseline)
# in out/dist/recasted-linux-x86_64.tar.gz without polluting host out/ builds.
# Supports both SteamOS (Deck) and modern Linux distros even when host has newer glibc.
set -euo pipefail

ROOT="$(cd -- "$(dirname -- "$0")/.." && pwd)"
SCRIPT_DIR="$(cd -- "$(dirname -- "$0")" && pwd)"
IMAGE="${RC_PORTABLE_IMAGE:-recasted-linux-portable:ubuntu2404}"
PORTABLE_OUT="$ROOT/out/linux-portable"
JOBS="${JOBS:-6}"

if command -v podman >/dev/null 2>&1; then
    RUNTIME=podman
    RUN_OPTS=(--rm --security-opt label=disable)
elif command -v docker >/dev/null 2>&1; then
    RUNTIME=docker
    RUN_OPTS=(--rm --user "$(id -u):$(id -g)")
else
    echo "Error: podman or docker is required to build portable Linux releases." >&2
    exit 1
fi

if [[ "${REBUILD_IMAGE:-0}" == "1" ]] || ! "$RUNTIME" image inspect "$IMAGE" >/dev/null 2>&1; then
    echo "== Building container image: $IMAGE =="
    "$RUNTIME" build -t "$IMAGE" -f "$SCRIPT_DIR/Containerfile.linux-portable" "$SCRIPT_DIR"
fi

if [[ "${CLEAN:-0}" == "1" ]]; then
    rm -rf "$PORTABLE_OUT"
fi

mkdir -p "$ROOT/out/dist" "$PORTABLE_OUT"

echo "== Building ReCasted inside $IMAGE (out -> out/linux-portable) =="
"$RUNTIME" run "${RUN_OPTS[@]}" -i \
    -v "$ROOT:/src:ro" \
    -v "$PORTABLE_OUT:/src/out:rw" \
    -e "JOBS=$JOBS" \
    "$IMAGE" bash -s << 'EOF'
set -euo pipefail

echo "=== Building rcgpu + upscaler plugins ==="
cmake -S /src/src/gpu -B /src/out/gpu -GNinja \
    -DCMAKE_BUILD_TYPE=RelWithDebInfo \
    -DCMAKE_PREFIX_PATH=/usr/local \
    -DVulkan_INCLUDE_DIR=/usr/local/include
cmake --build /src/out/gpu --target rcgpu rc_upscaler_dlss rc_upscaler_fsr4 rc_upscaler_xess rc_upscaler_xefg -j"$JOBS"

echo "=== Building loader (rcps4-probe + rcps4-gpu) ==="
bash /src/src/loader/build.sh all

echo "=== Building launcher ==="
bash /src/src/launcher/build.sh

echo "=== Building rc_prepare ==="
bash /src/src/tools/rc_prepare/build.sh linux

echo "=== Normalizing ELF RUNPATH ==="
patchelf --set-rpath '$ORIGIN:$ORIGIN/lib' /src/out/gpu/librcgpu.so
patchelf --set-rpath '$ORIGIN:$ORIGIN/lib' /src/out/rcps4-build/rcps4-gpu

echo "=== Packaging portable Linux archive ==="
LD_LIBRARY_PATH="/src/out/gpu:/usr/local/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
    python3 /src/tools/rc_pack_release.py --platform linux

echo "=== ABI summary (max required symbol versions) ==="
ldd --version | head -n1 || true
for f in /src/out/rcps4-build/rcps4-gpu /src/out/gpu/librcgpu.so \
    /src/out/gpu/upscaler_dlss/librc_upscaler_dlss.so \
    /src/out/gpu/upscaler_fsr4/librc_upscaler_fsr4.so \
    /src/out/gpu/upscaler_xess/librc_upscaler_xess.so \
    /src/out/gpu/upscaler_xefg/librc_upscaler_xefg.so \
    /src/out/launcher/recasted-launcher /src/out/tools/rc_prepare /src/out/linux-release/lib/*.so*; do
    printf '%-52s GLIBC=%-11s GLIBCXX=%-14s CXXABI=%s\n' \
        "$(basename "$f")" \
        "$(nm -Du "$f" | grep -oE 'GLIBC_[0-9.]+' | sort -Vu | tail -n1 || true)" \
        "$(nm -Du "$f" | grep -oE 'GLIBCXX_[0-9.]+' | sort -Vu | tail -n1 || true)" \
        "$(nm -Du "$f" | grep -oE 'CXXABI_[0-9.]+' | sort -Vu | tail -n1 || true)"
done
EOF

cp "$PORTABLE_OUT/dist/recasted-linux-x86_64.tar.gz" "$ROOT/out/dist/recasted-linux-x86_64.tar.gz"
echo ""
echo "[OK] Portable archive copied to: $ROOT/out/dist/recasted-linux-x86_64.tar.gz"
sha256sum "$ROOT/out/dist/recasted-linux-x86_64.tar.gz"
