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
    elif [ -d "$ROOT/game/CUSA01047" ]; then
        GAME_DIR="$ROOT/game/CUSA01047"
    elif [ -d "$ROOT/CUSA01047" ]; then
        GAME_DIR="$ROOT/CUSA01047"
    fi
fi

if [ -z "$GAME_DIR" ]; then
    echo "======================================================="
    echo "        ReCasted - Ratchet & Clank PS4 Loader"
    echo "======================================================="
    echo "Please enter path to game directory (CUSA01073 / CUSA01047):"
    read -r -p "Path to CUSA01073 / CUSA01047: " GAME_DIR
fi

if [ ! -d "$GAME_DIR" ]; then
    echo "[ERROR] Game folder not found: $GAME_DIR"
    exit 1
fi

BIN="$ROOT/rcps4-gpu"
if [ ! -f "$BIN" ] && [ -f "$ROOT/out/rcps4-build/rcps4-gpu" ]; then
    BIN="$ROOT/out/rcps4-build/rcps4-gpu"
fi

BOOT_BIN="$ROOT/gamecore.so"
if [ ! -f "$BOOT_BIN" ] && [ -f "$ROOT/out/rcps4-build/gamecore.so" ]; then
    BOOT_BIN="$ROOT/out/rcps4-build/gamecore.so"
fi

CONTENT="$ROOT/content.bin"
if [ ! -f "$CONTENT" ] && [ -f "$ROOT/out/rcps4-build/content.bin" ]; then
    CONTENT="$ROOT/out/rcps4-build/content.bin"
fi

if [ ! -f "$BOOT_BIN" ]; then
    echo "======================================================="
    echo "[FIRST RUN] gamecore.so not found."
    echo "Generating native boot image from game files..."
    echo "======================================================="
    PREP_OUT="$ROOT"
    if [ -d "$ROOT/out/rcps4-build" ]; then
        PREP_OUT="$ROOT/out/rcps4-build"
    fi
    if [ -f "$ROOT/rc_prepare" ]; then
        "$ROOT/rc_prepare" "$GAME_DIR" "$PREP_OUT"
    elif [ -f "$ROOT/out/tools/rc_prepare" ]; then
        "$ROOT/out/tools/rc_prepare" "$GAME_DIR" "$PREP_OUT"
    else
        PREP_PY="$ROOT/rc_prepare.py"
        if [ ! -f "$PREP_PY" ] && [ -f "$ROOT/tools/rc_prepare.py" ]; then
            PREP_PY="$ROOT/tools/rc_prepare.py"
        fi
        python3 "$PREP_PY" "$GAME_DIR" "$PREP_OUT"
    fi
    BOOT_BIN="$PREP_OUT/gamecore.so"
    CONTENT="$PREP_OUT/content.bin"
fi

PATCHES="$ROOT/patches.bin"
if [ ! -f "$PATCHES" ] && [ -f "$ROOT/out/rcps4-build/patches.bin" ]; then
    PATCHES="$ROOT/out/rcps4-build/patches.bin"
fi
if [ ! -f "$PATCHES" ]; then
    if [ -f "$ROOT/patches/patches_1080p_30fps.bin" ]; then
        cp "$ROOT/patches/patches_1080p_30fps.bin" "$ROOT/patches.bin"
        PATCHES="$ROOT/patches.bin"
    elif [ -f "$ROOT/rc_patch.py" ]; then
        python3 "$ROOT/rc_patch.py" "$ROOT/patches.bin"
        PATCHES="$ROOT/patches.bin"
    elif [ -f "$ROOT/tools/rc_patch.py" ]; then
        python3 "$ROOT/tools/rc_patch.py" "$ROOT/patches.bin"
        PATCHES="$ROOT/patches.bin"
    fi
fi

shift $(( $# > 0 ? 1 : 0 )) || true

PATCH_ARG=("--patches" "$PATCHES")
if [ "${RC_NO_PATCHES:-0}" = "1" ]; then
    PATCH_ARG=("--no-patches")
fi

mkdir -p "$ROOT/user"

CMD=("$BIN" \
    "$BOOT_BIN" \
    --app0 "$GAME_DIR" \
    --content-profile "$CONTENT" \
    "${PATCH_ARG[@]}" \
    --user "$ROOT/user" \
    --timeout 0 "$@")

if [ "${MANGOHUD:-0}" = "1" ]; then
    echo "Запуск ReCasted (Ratchet & Clank PS4) с MangoHud..."
    exec mangohud "${CMD[@]}"
else
    echo "Запуск ReCasted (Ratchet & Clank PS4)..."
    exec "${CMD[@]}"
fi

