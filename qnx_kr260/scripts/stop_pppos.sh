#!/bin/sh
# Stop QNX 8.0 `ppp` and `uart_pty_bridge` cleanly.

set -u

echo "Stopping ppp..."
if [ -S /var/run/ppp-esp32 ]; then
    pppctl /var/run/ppp-esp32 quit 2>/dev/null || true
fi
slay -f ppp 2>/dev/null || pkill -f "ppp -dedicated" 2>/dev/null || true

echo "Stopping uart_pty_bridge..."
if [ -f /tmp/uart_pty_bridge.pid ]; then
    PID="$(cat /tmp/uart_pty_bridge.pid)"
    kill "$PID" 2>/dev/null || true
    rm -f /tmp/uart_pty_bridge.pid
fi
slay -f uart_pty_bridge 2>/dev/null || pkill -f uart_pty_bridge 2>/dev/null || true

rm -f /dev/ppp_uart 2>/dev/null || true
echo "Done."
