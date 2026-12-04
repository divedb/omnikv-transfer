#!/usr/bin/env bash
# Runs the whole environment build in order. Safe to run under nohup: every
# step's output goes to $DEPS/logs, the console only shows step status.
#
#   nohup build-all.sh > /home/gc/deps/logs/build-all.log 2>&1 &
set -euo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
: "${DEPS:=/home/gc/deps}"
: "${STEPS:=10-deps 20-build-ucx 30-build-nixl 40-build-nixlbench 50-build-omnikv}"
mkdir -p "$DEPS/logs"

for step in $STEPS; do
    echo "[$(date -u +%H:%M:%S)] >>> $step"
    if bash "$HERE/$step.sh" > "$DEPS/logs/$step.out" 2>&1; then
        echo "[$(date -u +%H:%M:%S)] <<< $step ok"
    else
        echo "[$(date -u +%H:%M:%S)] <<< $step FAILED (tail of $DEPS/logs/$step.out)"
        tail -n 30 "$DEPS/logs/$step.out"
        exit 1
    fi
done
echo "[$(date -u +%H:%M:%S)] all steps done"
