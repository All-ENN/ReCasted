#!/usr/bin/env bash
set -e
ROOT="$(cd -- "$(dirname -- "$0")" && pwd)"
export SDL_JOYSTICK_HIDAPI=0
export RC_SCHED_IDLE=0
export RC_RENDERDOC="${RC_RENDERDOC:-0}"
if [ "$RC_RENDERDOC" = "1" ]; then
    export SDL_VIDEODRIVER="${SDL_VIDEODRIVER:-x11}"
fi
export RC_VK_PIPELINE_CACHE_FILE="${RC_VK_PIPELINE_CACHE_FILE:-$ROOT/out/rcps4-build/vk_pipeline.bin}"
export RC_PRESENT_MODE="${RC_PRESENT_MODE:-Mailbox}"
export RC_RCAS="${RC_RCAS:-0}"
export RC_SYNC_SUBMIT="${RC_SYNC_SUBMIT:-0}"
export RC_SYNC_FLIP="${RC_SYNC_FLIP:-0}"
export RC_RES="${RC_RES:-540p}"

python3 "$ROOT/tools/rc_patch.py" "$ROOT/out/rcps4-build/patches.bin"


CMD=("$ROOT/out/rcps4-build/rcps4-gpu" \
    "$ROOT/out/rcps4-build/boot-linked.bin" \
    --app0 "$ROOT/game/CUSA01073" \
    --content-profile "$ROOT/out/rcps4-build/content.bin" \
    --patches "$ROOT/out/rcps4-build/patches.bin" \
    --timeout 0 "$@")

if [ "${MANGOHUD:-0}" = "1" ]; then
    echo "Запуск ReCasted (Ratchet & Clank PS4) с MangoHud..."
    exec mangohud "${CMD[@]}"
else
    echo "Запуск ReCasted (Ratchet & Clank PS4)..."
    exec "${CMD[@]}"
fi

