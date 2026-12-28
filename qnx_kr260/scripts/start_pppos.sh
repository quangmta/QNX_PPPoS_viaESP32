#!/bin/sh
# Start uart_pty_bridge + QNX 8.0 `ppp` (server mode) for ESP32 PPPoS link.
#
# Usage:
#   ./start_pppos.sh /dev/pl_uart0 [-v]
#
# Environment overrides:
#   SYMLINK_PATH=/dev/ppp_uart
#   BRIDGE_BIN=./uart_pty_bridge
#   PPP_PROFILE=esp32

set -eu

if [ $# -lt 1 ]; then
    echo "Usage: $0 <pl_uart_device> [-v]"
    exit 1
fi

UART_DEV="$1"
shift || true
EXTRA_ARGS="$*"

SYMLINK_PATH="${SYMLINK_PATH:-/dev/ppp_uart}"
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
BRIDGE_BIN="${BRIDGE_BIN:-${SCRIPT_DIR}/../pty_bridge/uart_pty_bridge}"
PPP_PROFILE="${PPP_PROFILE:-esp32}"
BRIDGE_LOG="${BRIDGE_LOG:-/tmp/uart_pty_bridge.log}"

if [ ! -e "$UART_DEV" ]; then
    echo "[ERROR] UART device not found: $UART_DEV"
    exit 1
fi

if [ ! -x "$BRIDGE_BIN" ]; then
    echo "[ERROR] uart_pty_bridge binary not executable: $BRIDGE_BIN"
    echo "        Build it with: (cd qnx_kr260/pty_bridge && make)"
    exit 1
fi

if [ ! -e /dev/tun ]; then
    echo "[ERROR] /dev/tun not found. Make sure io-sock is running!"
    exit 1
fi

if [ ! -f /etc/ppp/ppp.conf ]; then
    echo "[ERROR] /etc/ppp/ppp.conf missing."
    echo "        Copy qnx_kr260/ppp/ppp.conf to /etc/ppp/ppp.conf and chmod 600."
    exit 1
fi

echo "[1/3] Starting uart_pty_bridge: $UART_DEV <-> $SYMLINK_PATH ..."
# shellcheck disable=SC2086
"$BRIDGE_BIN" -u "$UART_DEV" -l "$SYMLINK_PATH" -s 10 $EXTRA_ARGS >"$BRIDGE_LOG" 2>&1 &
BRIDGE_PID=$!
echo "$BRIDGE_PID" > /tmp/uart_pty_bridge.pid

# Wait up to 3 seconds for symlink creation
i=0
while [ ! -L "$SYMLINK_PATH" ] && [ "$i" -lt 30 ]; do
    sleep 0.1
    i=$((i + 1))
done

if [ ! -L "$SYMLINK_PATH" ]; then
    echo "[ERROR] PTY symlink $SYMLINK_PATH did not appear. Log:"
    cat "$BRIDGE_LOG"
    kill "$BRIDGE_PID" 2>/dev/null || true
    exit 1
fi

echo "[2/3] Starting QNX ppp (-dedicated $PPP_PROFILE) ..."
ppp -dedicated "$PPP_PROFILE"

echo "[3/3] Checking tun interface ..."
sleep 2
ifconfig -a | grep -A 3 "tun" || true
echo ""
echo "Bridge log : $BRIDGE_LOG (PID=$BRIDGE_PID)"
echo "PPP log    : /var/log/ppp.log (if configured)"
echo "Stop with  : $SCRIPT_DIR/stop_pppos.sh"
