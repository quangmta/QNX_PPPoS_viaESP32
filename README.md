# QNX_PPPoS_viaESP32

Giao tiếp mạng không dây giữa **AMD Kria KR260 (chạy QNX 8.0)** và **PC/Laptop** thông qua **ESP32** làm cầu nối **Wi-Fi ↔ PPPoS (UART)** — hỗ trợ đầy đủ **SSH (`qnxuser`)**, **SCP** và **HTTP/Web Server**.

Dự án triển khai **Phương án 1 (UART + PPPoS chuẩn)**, thiết kế tối ưu cho **IP core UART tự build trên FPGA PL** với driver QNX chỉ hỗ trợ `read()` / `write()` POSIX (dùng cầu nối **PTY 2 luồng** `uart_pty_bridge`).

---

## Kiến trúc hệ thống

```text
+---------------+      Wi-Fi (AP/STA)     +--------------------+     UART (PPPoS)      +------------------------------+
|  PC / Laptop  | <=====================> |       ESP32        | <===================> |       KR260 (QNX 8.0)        |
| ssh / scp /   |   AP : 192.168.4.x      | Wi-Fi AP (hoặc STA)|  8N1, 115200..3Mbps   | PL UART IP (/dev/pl_uart0)   |
| web browser   |   STA: LAN của router   | lwIP PPPoS CLIENT  |  (khuyên dùng RTS/CTS)|   ↕ read()/write() (2 thread)|
+---------------+                         | NAPT + Port Forward|                       | uart_pty_bridge (/dev/ppp_uart)|
                                          | (22->22, 80->80)   |                       |   ↕                          |
                                          +--------------------+                       | `ppp` SERVER <-> /dev/tun    |
                                            IP PPP: 192.168.10.2                       | io-sock + sshd + web server  |
                                                                                       +------------------------------+
                                                                                         IP PPP: 192.168.10.1
```

**Vì sao QNX `ppp` làm Server và ESP32 làm Client?**
- `lwIP` PPPoS trong ESP-IDF mặc định hỗ trợ chế độ **Client** ổn định nhất (Server phải patch Kconfig).
- `ppp` trên QNX 8.0 (port từ FreeBSD user-process PPP) hỗ trợ sẵn vai trò Server gán IP tĩnh qua `set ifaddr 192.168.10.1 192.168.10.2`.
- Kết quả: **không cần patch ESP-IDF**, cả hai đầu tự động thương lượng LCP/IPCP và tự kết nối lại khi một bên reset.

---

## Cấu trúc repository

```text
.
├── esp32_pppos_bridge/            # Firmware ESP-IDF (v5.x)
│   ├── CMakeLists.txt
│   ├── sdkconfig.defaults         # Bật PPPoS, IP_FORWARD, IPV4_NAPT, PORTMAP
│   └── main/
│       ├── Kconfig.projbuild      # Cấu hình Wi-Fi AP/STA, UART, baud, RTS/CTS, ports
│       ├── wifi_manager.{h,c}     # SoftAP hoặc Station (tắt PS sleep để giảm độ trễ SSH)
│       ├── pppos_bridge.{h,c}     # lwIP PPPoS client + UART RX/TX + auto-reconnect
│       ├── nat_portmap.{h,c}      # NAPT + ip_portmap_add (TCP 22, 80, optional extra)
│       └── main.c                 # Khởi tạo & in log trạng thái
├── qnx_kr260/
│   ├── pty_bridge/
│   │   ├── Makefile               # Build bằng QNX `qcc` (aarch64le) hoặc Linux `gcc`
│   │   └── uart_pty_bridge.c      # Bridge 2 pthread thuần read()/write() ↔ PTY slave
│   ├── ppp/
│   │   ├── ppp.conf               # Cấu hình QNX `ppp` Server (qua /dev/ppp_uart)
│   │   └── ppp_direct_uart.conf   # Biến thể nếu driver PL UART có sẵn io-char/termios
│   └── scripts/
│       ├── start_pppos.sh         # Chạy uart_pty_bridge + ppp -dedicated esp32
│       ├── stop_pppos.sh          # Dừng sạch ppp & bridge
│       └── check_qnx_services.sh  # Kiểm tra io-sock, tun, route, sshd, sftp-server, ping
└── docs/
    ├── WIRING_KR260_ESP32.md      # Sơ đồ đấu dây 3.3V & lưu ý phần cứng PL UART
    └── TROUBLESHOOTING.md         # Hướng dẫn gỡ lỗi LCP/IPCP, PTY, SCP, Web, overrun
```

---

## 1. Đấu dây phần cứng

Xem chi tiết tại [docs/WIRING_KR260_ESP32.md](docs/WIRING_KR260_ESP32.md). Tóm tắt:
- **Bắt buộc chung GND** và dùng đúng **mức logic 3.3V** (PMOD/HDIO bank 3.3V trên KR260).
- Mặc định trên ESP32: `TX = GPIO17` → KR260 RX, `RX = GPIO16` ← KR260 TX *(lưu ý: **ESP32-WROVER** có PSRAM dùng sẵn GPIO16/17, phải đổi chân trong `menuconfig`)*.
- Khuyến nghị nối thêm **RTS/CTS** (`GPIO18`/`GPIO19`) khi chạy baudrate ≥ `460800`.

---

## 2. Build & nạp firmware ESP32 (ESP-IDF v5.x)

```bash
cd esp32_pppos_bridge
idf.py set-target esp32        # hoặc esp32s3 / esp32c3 (C3 đổi UART port sang 1)
idf.py menuconfig              # -> "QNX PPPoS Bridge Configuration"
idf.py build flash monitor
```

Các tùy chọn quan trọng trong `menuconfig`:
- **Wi-Fi Mode**:
  - `SoftAP` (mặc định): SSID `KR260-QNX-PPP`, pass `qnxkr260`, IP ESP32 là `192.168.4.1`.
  - `Station`: nhập SSID/pass router để PC vừa có Internet vừa SSH được KR260.
- **UART**: Port (`2` hoặc `1`), chân TX/RX, baudrate (bắt đầu bằng `115200`), bật RTS/CTS nếu có nối dây.
- **Forwarding Mode**:
  - `NAPT Port Forwarding` (mặc định): forward TCP `22 → 22` (SSH/SCP) và `80 → 80` (HTTP) từ IP Wi-Fi của ESP32 sang `192.168.10.1` — **PC không cần thêm static route**.
  - `Pure IP Routing`: chỉ bật `CONFIG_LWIP_IP_FORWARD`, cần thêm route trên PC tới `192.168.10.0/24`.

---

## 3. Build & chạy phía KR260 (QNX 8.0)

### 3.1. Cross-compile `uart_pty_bridge` trên máy host (đã cài QNX SDP 8.0)

```bash
source ~/qnx800/qnxsdp-env.sh
cd qnx_kr260/pty_bridge
make
```

*(Có thể test biên dịch nhanh trên Linux bằng `make linux`.)*

### 3.2. Copy lên KR260 và cấu hình

Copy các file sau lên KR260 (VD vào `/opt/pppos/`):
- `qnx_kr260/pty_bridge/uart_pty_bridge`
- `qnx_kr260/scripts/*.sh`
- `qnx_kr260/ppp/ppp.conf` → copy vào `/etc/ppp/ppp.conf`

Trên KR260 (quyền `root`):

```sh
mkdir -p /etc/ppp
cp /opt/pppos/ppp.conf /etc/ppp/ppp.conf
chmod 600 /etc/ppp/ppp.conf
chmod +x /opt/pppos/*.sh /opt/pppos/uart_pty_bridge
```

> **Lưu ý route trên KR260:**
> - Nếu KR260 **không cắm cáp Ethernet**, giữ nguyên `add! default HISADDR` trong `ppp.conf`.
> - Nếu KR260 **đang cắm Ethernet làm default route**, hãy comment dòng `add! default HISADDR` và mở dòng `add! 192.168.4.0/24 HISADDR` (hoặc subnet router Wi-Fi nếu dùng chế độ STA).

### 3.3. Khởi động PPPoS

Thay `/dev/pl_uart0` bằng tên device node driver PL UART của bạn:

```sh
/opt/pppos/start_pppos.sh /dev/pl_uart0
```

Thêm `-v` nếu muốn in hex byte qua UART để gỡ lỗi bắt tay LCP/IPCP:

```sh
/opt/pppos/start_pppos.sh /dev/pl_uart0 -v
```

Kiểm tra trạng thái dịch vụ và ping ESP32:

```sh
/opt/pppos/check_qnx_services.sh 192.168.10.2
```

Dừng lại khi không dùng:

```sh
/opt/pppos/stop_pppos.sh
```

---

## 4. Kết nối từ PC (SSH, SCP, Web)

Kết nối PC vào Wi-Fi **`KR260-QNX-PPP`** (mật khẩu `qnxkr260`, IP ESP32 = `192.168.4.1`) — hoặc nếu dùng chế độ **STA**, thay `192.168.4.1` bằng IP router cấp cho ESP32:

```bash
# SSH vào KR260 với user qnxuser
ssh qnxuser@192.168.4.1

# Truyền file từ PC lên KR260 qua SCP
scp test.bin qnxuser@192.168.4.1:/tmp/
# (Nếu QNX không có sftp-server, thêm cờ -O để dùng giao thức SCP cổ điển)
scp -O test.bin qnxuser@192.168.4.1:/tmp/

# Tải file từ KR260 về PC
scp qnxuser@192.168.4.1:/tmp/output.log ./

# Truy cập Web Server chạy trên KR260 (port 80)
# Mở trình duyệt tới: http://192.168.4.1/
```

---

## 5. Nâng tốc độ sau khi đã chạy ổn ở `115200`

1. Chỉnh baudrate của IP core PL UART (và đảm bảo FIFO RX sâu ≥ 1024 byte, tốt nhất bật RTS/CTS).
2. Cập nhật `CONFIG_BRIDGE_UART_BAUDRATE` (và `CONFIG_BRIDGE_UART_HW_FLOWCTRL` nếu có dây RTS/CTS) trong `menuconfig` của ESP32 → build & nạp lại.
3. Trong `/etc/ppp/ppp.conf`, cập nhật `set ctsrts on` (nếu có RTS/CTS) và có thể nâng `set mru 1000` / `set mtu 1000` (hoặc `1500`).
4. Khởi động lại `start_pppos.sh`.

| Baudrate | Tốc độ thực tế ước lượng | Tải SCP 1 MB |
| :--- | :--- | :--- |
| `115200 bps` | ~10–11 KB/s (`accmap=0`) | ~95–110 s |
| `921600 bps` | ~75–85 KB/s | ~12–14 s |
| `2000000 bps` | ~160–185 KB/s | ~5–6 s |

*(Xem thêm cách xử lý sự cố tại [docs/TROUBLESHOOTING.md](docs/TROUBLESHOOTING.md).)*
