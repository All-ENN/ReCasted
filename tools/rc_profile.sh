#!/usr/bin/env bash
# Records a targeted perf profile of rcps4-gpu while reproducing an issue in-game.
# Usage: ./tools/rc_profile.sh [seconds=10]
set -euo pipefail

DURATION="${1:-10}"
PID=$(pgrep -x "rcps4-gpu" | head -n 1 || true)

if [ -z "$PID" ]; then
    PID=$(pgrep -f "rcps4-gpu" | head -n 1 || true)
fi

if [ -z "$PID" ]; then
    echo "ERROR: rcps4-gpu is not running. Start ./run.sh first, load into game, then run this script." >&2
    exit 1
fi

OUT_DATA="/tmp/rc_perf.data"
OUT_REPORT="/tmp/rc_perf_report.txt"

echo "== Profiling rcps4-gpu (PID $PID) for ${DURATION}s... =="
echo ">> Perform the camera rotation / stutter action now! <<"

perf record -F 997 -g -p "$PID" -o "$OUT_DATA" -- sleep "$DURATION"

echo "== Generating perf report -> $OUT_REPORT =="
perf report -i "$OUT_DATA" --stdio --no-children > "$OUT_REPORT" 2>/dev/null || perf report -i "$OUT_DATA" --stdio > "$OUT_REPORT"

echo "== Done! Profile recorded to $OUT_DATA and analyzed in $OUT_REPORT =="
ls -lh "$OUT_DATA" "$OUT_REPORT"
