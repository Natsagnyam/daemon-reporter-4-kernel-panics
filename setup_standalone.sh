#!/usr/bin/env bash
set -euo pipefail

cd "$(dirname "$0")"
mkdir -p build

gcc -O2 -std=c11 -Wall -Wextra -pthread -Iinclude -Isrc/common \
    src/daemon/daemond_detector.c -lrt -o build/daemond_detector

if [ -f "egui-viewer/Cargo.toml" ] && command -v cargo >/dev/null 2>&1; then
    cargo build --release --manifest-path egui-viewer/Cargo.toml
fi

ls -lh build/daemond_detector
echo "[setup_standalone.sh] Standalone RAM detector ready (no apps.c)."
