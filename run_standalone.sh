#!/usr/bin/env bash
set -euo pipefail

cd "$(dirname "$0")"
REPO_DIR="$(pwd)"

if [ ! -x "build/daemond_detector" ]; then
    ./setup_standalone.sh
fi

if [ "${1:-}" = "--headless" ] || [ -z "${DISPLAY:-}" ]; then
    ./build/daemond_detector
    exit 0
fi

TERM_CMD=""
for candidate in gnome-terminal xfce4-terminal konsole xterm; do
    if command -v "$candidate" >/dev/null 2>&1; then
        TERM_CMD="$candidate"
        break
    fi
done

if [ -z "$TERM_CMD" ]; then
    ./build/daemond_detector
    exit 0
fi

case "$TERM_CMD" in
    gnome-terminal)
        gnome-terminal -- bash -lc "cd '$REPO_DIR' && cargo run --release --manifest-path egui-viewer/Cargo.toml; exec bash" &
        sleep 0.5
        ./build/daemond_detector
        ;;
    *)
        "$TERM_CMD" -e "bash -lc \"cd '$REPO_DIR' && cargo run --release --manifest-path egui-viewer/Cargo.toml; exec bash\"" &
        sleep 0.5
        ./build/daemond_detector
        ;;
esac
