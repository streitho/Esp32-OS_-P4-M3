#!/usr/bin/env bash
# Launches a dedicated 800x480 virtual Linux desktop (Xvfb + Openbox + terminal)
# and streams it live to your Guition JC4880P443C over Wi-Fi 6.
#
# Install prerequisites on Debian/Ubuntu/Raspberry Pi OS/Termux proot-ubuntu:
#   sudo apt update && sudo apt install -y xvfb openbox xterm xdotool python3-pip
#   pip3 install pillow mss

set -euo pipefail

DISP="${DISP:-:99}"
WIDTH="${WIDTH:-800}"
HEIGHT="${HEIGHT:-480}"
PORT="${PORT:-5909}"
FPS="${FPS:-24}"
QUALITY="${QUALITY:-75}"

Xvfb "$DISP" -screen 0 "${WIDTH}x${HEIGHT}x24" &
XVFB_PID=$!
trap 'kill $XVFB_PID 2>/dev/null || true' EXIT

sleep 1
export DISPLAY="$DISP"

if command -v openbox >/dev/null 2>&1; then
    openbox &
elif command -v fluxbox >/dev/null 2>&1; then
    fluxbox &
fi

if command -v xterm >/dev/null 2>&1; then
    xterm -geometry 80x24+20+20 &
elif command -v aterm >/dev/null 2>&1; then
    aterm -geometry 80x24+20+20 -bg "#0f172a" -fg "#f8fafc" &
fi

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
exec python3 "$SCRIPT_DIR/linux_desktop_streamer.py" \
    --display "$DISP" \
    --width "$WIDTH" \
    --height "$HEIGHT" \
    --port "$PORT" \
    --fps "$FPS" \
    --quality "$QUALITY"
