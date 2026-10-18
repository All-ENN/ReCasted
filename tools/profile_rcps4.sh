#!/usr/bin/env bash
set -e

DURATION="${1:-70}"
OUT_DATA="/tmp/perf_vista.data"
OUT_REPORT="/tmp/perf_vista_report.txt"
OUT_CALLERS="/tmp/perf_vista_callers.txt"

echo "=== Ожидание запуска процесса rcps4-gpu... ==="
while true; do
    PID=$(pgrep -f "rcps4-gpu" | head -n 1 || true)
    if [ -n "$PID" ]; then
        break
    fi
    sleep 0.5
done

echo ">>> Найден rcps4-gpu (PID: $PID)!"
echo ">>> Запуск профилирования на $DURATION секунд..."
echo ">>> У тебя есть время дойти до проблемного места и постоять там."

perf record -F 99 -g -p "$PID" -o "$OUT_DATA" -- sleep "$DURATION"

echo ">>> Сбор профиля завершён! Анализ данных..."
perf report -i "$OUT_DATA" --stdio --no-children > "$OUT_REPORT"
perf report -i "$OUT_DATA" --stdio > "$OUT_CALLERS"

echo "=== Топ-30 функций по времени CPU: ==="
head -n 45 "$OUT_REPORT"
