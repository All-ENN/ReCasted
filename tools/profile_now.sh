#!/usr/bin/env bash
set -e

PID=$(pgrep -f "rcps4-gpu" | head -n 1 || true)
if [ -z "$PID" ]; then
    echo "Ошибка: процесс rcps4-gpu не найден! Запусти сначала игру."
    exit 1
fi

DURATION="${1:-10}"
OUT_DATA="/tmp/perf_vista.data"
OUT_REPORT="/tmp/perf_vista_report.txt"

echo ">>> Снимаем профиль rcps4-gpu (PID: $PID) на $DURATION секунд..."
perf record -F 99 -g -p "$PID" -o "$OUT_DATA" -- sleep "$DURATION"

echo ">>> Готово! Формируем отчет..."
perf report -i "$OUT_DATA" --stdio --no-children > "$OUT_REPORT"
echo "=== Топ-30 функций по времени CPU: ==="
head -n 45 "$OUT_REPORT"
