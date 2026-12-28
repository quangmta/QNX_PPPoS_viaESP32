#!/bin/sh
# Sanity-check QNX 8.0 networking, PPPoS tunnel, SSH/SCP, and routes.

ESP32_PPP_IP="${1:-192.168.10.2}"

echo "=== 1. io-sock & /dev/tun ==="
ls -l /dev/socket /dev/tun /dev/tap 2>&1 || true

echo ""
echo "=== 2. Network interfaces ==="
ifconfig -a 2>&1 || true

echo ""
echo "=== 3. Routing table ==="
netstat -rn 2>&1 || true

echo ""
echo "=== 4. SSH daemon (sshd) & sftp-server ==="
pidin | grep -i sshd || echo "WARNING: sshd does not appear to be running"
command -v sftp-server 2>/dev/null || ls /usr/libexec/sftp-server /usr/sbin/sftp-server 2>/dev/null || \
    echo "NOTE: sftp-server not found in standard paths (use 'scp -O' from PC if needed)"

echo ""
echo "=== 5. Listening TCP ports ==="
netstat -an -p tcp 2>&1 | grep -i listen || true

echo ""
echo "=== 6. Ping ESP32 over PPP ($ESP32_PPP_IP) ==="
ping -c 3 "$ESP32_PPP_IP" 2>&1 || true
