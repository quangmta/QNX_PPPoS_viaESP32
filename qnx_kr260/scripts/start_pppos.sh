#!/bin/sh
# Start uart_pty_bridge + QNX 8.0 `ppp` (server mode) for ESP32 PPPoS link.
#
# Usage:
#   ./start_pppos.sh --spi-dev [-v]  (IRQ resource manager)
#   ./start_pppos.sh --spi [-v]
#   ./start_pppos.sh [/dev/fifo_uart] [-v]  (legacy UART)
#
# Environment overrides:
#   SYMLINK_PATH=/dev/ppp_uart
#   BRIDGE_BIN=./uart_pty_bridge
#   PPP_PROFILE=esp32

set -eu

BUS_OPT=-u
ENDPOINT=/dev/fifo_uart
if [ "${1:-}" = "--spi-dev" ]; then
    ENDPOINT=/dev/fifo_spi
    shift
elif [ "${1:-}" = "--spi" ]; then
    BUS_OPT=-a
    ENDPOINT=SPI
    shift
elif [ "$#" -gt 0 ] && [ "$1" != "-v" ]; then
    ENDPOINT="$1"
    shift
fi
if [ "$#" -gt 1 ] || { [ "$#" -eq 1 ] && [ "$1" != "-v" ]; }; then
    echo "Usage: $0 [--spi-dev | --spi | /dev/fifo_uart] [-v]"
    exit 1
fi

SYMLINK_PATH="${SYMLINK_PATH:-/dev/ppp_uart}"
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
if [ -z "${BRIDGE_BIN:-}" ]; then
    if [ -x "${SCRIPT_DIR}/uart_pty_bridge" ]; then
        BRIDGE_BIN="${SCRIPT_DIR}/uart_pty_bridge"
    else
        BRIDGE_BIN="${SCRIPT_DIR}/../pty_bridge/uart_pty_bridge"
    fi
fi
PPP_PROFILE="${PPP_PROFILE:-esp32}"
PPP_CONF="${PPP_CONF:-/etc/ppp/ppp.conf}"
BRIDGE_LOG="${BRIDGE_LOG:-/tmp/uart_pty_bridge.log}"
BRIDGE_PID_FILE="${BRIDGE_PID_FILE:-/tmp/uart_pty_bridge.pid}"
PPP_CTRL_SOCK="${PPP_CTRL_SOCK:-/var/run/ppp-esp32}"

BRIDGE_PID=""
STARTED_OK=0

cleanup() {
    if [ "$STARTED_OK" -eq 0 ] && [ -n "$BRIDGE_PID" ]; then
        echo "[CLEANUP] Stopping uart_pty_bridge (PID=$BRIDGE_PID) ..."
        kill "$BRIDGE_PID" 2>/dev/null || true
        wait "$BRIDGE_PID" 2>/dev/null || true
        rm -f "$BRIDGE_PID_FILE" "$SYMLINK_PATH" 2>/dev/null || true
    fi
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

if [ "$BUS_OPT" = -a ] && [ -e /dev/fifo_spi ]; then
    echo "[ERROR] /dev/fifo_spi exists. Use --spi-dev or stop devc-spi-slave before direct MMIO."
    exit 1
fi
if [ "$BUS_OPT" = -u ] && [ ! -e "$ENDPOINT" ]; then
    echo "[ERROR] Device not found: $ENDPOINT"
    if [ "$ENDPOINT" = /dev/fifo_spi ]; then
        echo "        Load the IRQ bitstream and start devc-spi-slave first."
    fi
    exit 1
fi

if [ ! -x "$BRIDGE_BIN" ]; then
    echo "[ERROR] uart_pty_bridge binary not executable: $BRIDGE_BIN"
    echo "        Build it with: (cd qnx_kr260/pty_bridge && make)"
    echo "        Or place it next to this script or set BRIDGE_BIN=/path/to/uart_pty_bridge"
    exit 1
fi

if [ ! -e /dev/tun ]; then
    echo "[ERROR] /dev/tun not found. Make sure io-sock is running!"
    exit 1
fi

if [ ! -f "$PPP_CONF" ]; then
    echo "[ERROR] $PPP_CONF missing."
    echo "        Copy qnx_kr260/ppp/ppp.conf to $PPP_CONF and chmod 600 (or set PPP_CONF=...)."
    exit 1
fi

# Prevent duplicate running instances
if [ -f "$BRIDGE_PID_FILE" ]; then
    OLD_PID="$(cat "$BRIDGE_PID_FILE" 2>/dev/null || true)"
    if [ -n "$OLD_PID" ] && kill -0 "$OLD_PID" 2>/dev/null; then
        echo "[ERROR] uart_pty_bridge appears to be already running (PID=$OLD_PID)."
        echo "        Stop it first with: $SCRIPT_DIR/stop_pppos.sh"
        exit 1
    fi
    rm -f "$BRIDGE_PID_FILE"
fi

if [ -S "$PPP_CTRL_SOCK" ]; then
    echo "[ERROR] PPP control socket already exists: $PPP_CTRL_SOCK"
    echo "        Stop existing ppp first with: $SCRIPT_DIR/stop_pppos.sh"
    exit 1
fi

# Warn if overwriting an existing default route (e.g. active Ethernet SSH session)
if grep -Eq '^[[:space:]]*add![[:space:]]+default[[:space:]]+HISADDR' "$PPP_CONF" 2>/dev/null; then
    if command -v netstat >/dev/null 2>&1 && netstat -rn 2>/dev/null | grep -Eq '^(default|0\.0\.0\.0)[[:space:]]'; then
        echo "[WARN] Existing default route detected and $PPP_CONF has 'add! default HISADDR' enabled!"
        echo "       This may override your Ethernet default gateway and drop an active SSH session."
        echo "       Consider commenting 'add! default HISADDR' and adding a specific subnet route instead."
    fi
fi

# Ensure control socket directory exists for `set server /var/run/ppp-esp32`
mkdir -p /var/run

echo "[1/3] Starting uart_pty_bridge: $ENDPOINT <-> $SYMLINK_PATH ..."
if [ "$BUS_OPT" = -u ]; then set -- "$ENDPOINT" "$@"; fi
"$BRIDGE_BIN" "$BUS_OPT" "$@" -l "$SYMLINK_PATH" -s 10 >"$BRIDGE_LOG" 2>&1 &
BRIDGE_PID=$!
echo "$BRIDGE_PID" > "$BRIDGE_PID_FILE"

# Wait up to 3 seconds for symlink creation (-e handles QNX procmgr symlinks too)
i=0
while [ ! -e "$SYMLINK_PATH" ] && [ "$i" -lt 30 ]; do
    if ! kill -0 "$BRIDGE_PID" 2>/dev/null; then
        echo "[ERROR] uart_pty_bridge exited early. Log:"
        cat "$BRIDGE_LOG"
        exit 1
    fi
    sleep 0.1
    i=$((i + 1))
done

if [ ! -e "$SYMLINK_PATH" ]; then
    echo "[ERROR] PTY symlink $SYMLINK_PATH did not appear. Log:"
    cat "$BRIDGE_LOG"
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
STARTED_OK=1
