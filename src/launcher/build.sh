#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd -- "$(dirname -- "$0")/../.." && pwd)"
BUILD_DIR="$ROOT/out/launcher/build"

echo "== Building ReCasted Launcher (Linux x86_64 via CMake + Ninja) =="
cmake -B "$BUILD_DIR" -S "$ROOT/src/launcher" -GNinja -DCMAKE_BUILD_TYPE=RelWithDebInfo
ninja -C "$BUILD_DIR"
