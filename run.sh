#!/usr/bin/env bash
set -e
ROOT="$(cd -- "$(dirname -- "$0")" && pwd)"
export SDL_JOYSTICK_HIDAPI=0
export RC_SCHED_IDLE=0
export SDL_VIDEODRIVER="${SDL_VIDEODRIVER:-x11}"
export RC_RENDERDOC="${RC_RENDERDOC:-1}"

CMD=("$ROOT/out/rcps4-build/rcps4-gpu" \
    "$ROOT/out/rcps4-build/boot-linked.bin" \
    --app0 "$ROOT/game/CUSA01073" \
    --content-profile "$ROOT/out/rcps4-build/content.bin" \
    --timeout 0 "$@")

if [ "${MANGOHUD:-0}" = "1" ]; then
    echo "Запуск ReCasted (Ratchet & Clank PS4) с MangoHud..."
    exec mangohud "${CMD[@]}"
else
    echo "Запуск ReCasted (Ratchet & Clank PS4)..."
    exec "${CMD[@]}"
fi

