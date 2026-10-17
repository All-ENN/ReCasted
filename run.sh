#!/usr/bin/env bash
set -e
ROOT="$(cd -- "$(dirname -- "$0")" && pwd)"
export MANGOHUD=1
export SDL_JOYSTICK_HIDAPI=0
export RC_SCHED_IDLE=0

echo "Запуск ReCasted (Ratchet & Clank PS4) с MangoHud..."
exec mangohud "$ROOT/out/rcps4-build/rcps4-gpu" \
    "$ROOT/out/rcps4-build/boot-linked.bin" \
    --app0 "$ROOT/game/CUSA01073" \
    --content-profile "$ROOT/out/rcps4-build/content.bin" \
    --timeout 0 "$@"
