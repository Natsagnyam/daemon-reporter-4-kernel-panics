#!/usr/bin/env bash
set -euo pipefail

cd "$(dirname "$0")"

if [ ! -x "build/app1" ] || [ ! -x "build/app2" ] || [ ! -x "build/app3" ] || [ ! -x "build/app4_panic" ]; then
    ./setup_C_apps.sh
fi

unset ASAN_OPTIONS LSAN_OPTIONS UBSAN_OPTIONS
export TSAN_OPTIONS="halt_on_error=0:detect_leaks=0"

for loop_idx in $(seq 1 10); do
    echo "--- [Loop ${loop_idx}/10] [app1.c] ---"
    ./build/app1 || true

    echo "--- [Loop ${loop_idx}/10] [app2.c] ---"
    ./build/app2 || true

    echo "--- [Loop ${loop_idx}/10] [app3.c] ---"
    ./build/app3 || true

    echo "--- [Loop ${loop_idx}/10] [app4_panic.c] ---"
    ./build/app4_panic || true
done

echo "=== All 10 loops finished. ==="
