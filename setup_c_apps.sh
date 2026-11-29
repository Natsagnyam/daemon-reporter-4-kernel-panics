#!/usr/bin/env bash
set -euo pipefail

PROJECT_DIR="/home/natska/daemon-reporter-4-kernel-panics"
cd "$PROJECT_DIR"

make -j"$(nproc)"
make sanitizers

if [ -x ./build/app2_tsan ]; then
    TSAN_OPTIONS="halt_on_error=0:detect_leaks=0" ./build/app2_tsan
else
    echo "Warning: ./build/app2_tsan not found or not executable" >&2
    exit 1
fi
