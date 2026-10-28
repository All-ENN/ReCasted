#!/usr/bin/env bash
set -e
ROOT="$(cd -- "$(dirname -- "$0")" && pwd)"
export LD_LIBRARY_PATH="$ROOT/lib:$ROOT:${LD_LIBRARY_PATH:-}"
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
export RC_RES="${RC_RES:-1080p}"

GAME_DIR="${1:-}"
if [ -z "$GAME_DIR" ]; then
    if [ -d "$ROOT/game/CUSA01073" ]; then
        GAME_DIR="$ROOT/game/CUSA01073"
    elif [ -d "$ROOT/CUSA01073" ]; then
        GAME_DIR="$ROOT/CUSA01073"
    fi
fi

if [ -z "$GAME_DIR" ]; then
    echo "======================================================="
    echo "        ReCasted - Ratchet & Clank PS4 Loader"
    echo "======================================================="
    echo "Please enter path to CUSA01073 game directory:"
    read -r -p "Path to CUSA01073: " GAME_DIR
fi

if [ ! -d "$GAME_DIR" ]; then
    echo "[ERROR] Game folder not found: $GAME_DIR"
    exit 1
fi

BOOT_BIN="$ROOT/out/rcps4-build/boot-linked.bin"
if [ ! -f "$BOOT_BIN" ] && [ -f "$ROOT/boot-linked.bin" ]; then
    BOOT_BIN="$ROOT/boot-linked.bin"
fi

if [ ! -f "$BOOT_BIN" ]; then
    echo "======================================================="
    echo "[FIRST RUN] boot-linked.bin not found."
    echo "Generating native boot image from game files..."
    echo "======================================================="
    mkdir -p "$ROOT/out/rcps4-build"
    python3 "$ROOT/tools/rc_prepare.py" "$GAME_DIR" "$ROOT/out/rcps4-build"
    BOOT_BIN="$ROOT/out/rcps4-build/boot-linked.bin"
fi

python3 "$ROOT/tools/rc_patch.py" "$ROOT/out/rcps4-build/patches.bin"

shift $(( $# > 0 ? 1 : 0 )) || true

CMD=("$ROOT/out/rcps4-build/rcps4-gpu" \
    "$BOOT_BIN" \
    --app0 "$GAME_DIR" \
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

