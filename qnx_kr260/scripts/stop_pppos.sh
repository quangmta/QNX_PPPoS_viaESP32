#!/bin/sh
# Stop QNX 8.0 `ppp` and `uart_pty_bridge` cleanly.

set -u

SYMLINK_PATH="${SYMLINK_PATH:-/dev/ppp_uart}"
BRIDGE_PID_FILE="${BRIDGE_PID_FILE:-/tmp/uart_pty_bridge.pid}"
PPP_CTRL_SOCK="${PPP_CTRL_SOCK:-/var/run/ppp-esp32}"

echo "Stopping ppp..."
if [ -S "$PPP_CTRL_SOCK" ]; then
    pppctl "$PPP_CTRL_SOCK" quit all 2>/dev/null || true
    # Wait briefly for ppp to exit cleanly before falling back to slay/pkill
    i=0
    while [ -S "$PPP_CTRL_SOCK" ] && [ "$i" -lt 20 ]; do
        sleep 0.1
        i=$((i + 1))
    done
fi
slay -f ppp 2>/dev/null || pkill -f "ppp -dedicated" 2>/dev/null || true
rm -f "$PPP_CTRL_SOCK" 2>/dev/null || true

echo "Stopping uart_pty_bridge..."
if [ -f "$BRIDGE_PID_FILE" ]; then
    PID="$(cat "$BRIDGE_PID_FILE" 2>/dev/null || true)"
    if [ -n "$PID" ]; then
        kill "$PID" 2>/dev/null || true
    fi
    rm -f "$BRIDGE_PID_FILE"
fi
slay -f uart_pty_bridge 2>/dev/null || pkill -f uart_pty_bridge 2>/dev/null || true

rm -f "$SYMLINK_PATH" 2>/dev/null || true
echo "Done."
