# QNX_PPPoS_viaESP32

Dự án kết nối PC với KR260 chạy QNX 8.0 qua Wi-Fi của ESP32. **SPI là giao tiếp mặc định cho ESP32**. Có thể chọn lại UART trong menuconfig để chạy với IP cũ.

## Kiến trúc hệ thống

```text
PC ── Wi-Fi ── ESP32 (lwIP PPP client, NAT, SPI master)
                     ⇅ SPI mode 0 + DATA_READY + RX_READY
               FPGA PL (SPI slave, hai FIFO 16 KiB)
                     ⇅ AXI4-Lite + IRQ
               KR260 QNX (devc-spi-slave → /dev/fifo_spi → uart_pty_bridge → PTY → ppp → tun)
```

Xem [hướng dẫn SPI trên KR260](docs/SPI_KR260.md) để tích hợp RTL, đấu dây, chọn địa chỉ AXI, chạy QNX và kiểm thử. IP UART cũ không xử lý giao dịch SPI.

**Vì sao QNX `ppp` làm Server và ESP32 làm Client?**
- `lwIP` PPPoS trong ESP-IDF mặc định hỗ trợ chế độ **Client** ổn định nhất (Server phải patch Kconfig).
- `ppp` trên QNX 8.0 (port từ FreeBSD user-process PPP) hỗ trợ sẵn vai trò Server gán IP tĩnh qua `set ifaddr 192.168.10.1 192.168.10.2`.
- Kết quả: **không cần patch ESP-IDF**, cả hai đầu tự động thương lượng LCP/IPCP và tự kết nối lại khi một bên reset.

---

## Cấu trúc repository

```text
.
├── fpga/spi_ppp_slave.v           # SPI slave + FIFO + AXI4-Lite
├── shared/spi_frame.h             # Header và CRC dùng chung
├── tests/test_spi.c               # Test codec và giao diện MMIO
├── esp32_pppos_bridge/            # Firmware ESP-IDF (đã build với 6.1.1)
│   ├── CMakeLists.txt
│   ├── sdkconfig.defaults         # Bật PPPoS, IP_FORWARD, IPV4_NAPT, PORTMAP
│   └── main/
│       ├── Kconfig.projbuild      # Cấu hình Wi-Fi AP/STA, SPI hoặc UART, ports
│       ├── wifi_manager.{h,c}     # SoftAP hoặc Station (tắt PS sleep để giảm độ trễ SSH)
│       ├── pppos_bridge.{h,c}     # lwIP PPPoS client + SPI/UART + auto-reconnect
│       ├── nat_portmap.{h,c}      # NAPT + ip_portmap_add (TCP 22, 80, optional extra)
│       └── main.c                 # Khởi tạo & in log trạng thái
├── qnx_kr260/
│   ├── pty_bridge/
│   │   ├── Makefile               # Build bằng QNX `qcc` (aarch64le) hoặc Linux `gcc`
│   │   └── uart_pty_bridge.c      # Bridge hai chiều giữa PL và PTY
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

**SPI mặc định** dùng GPIO18 SCLK, GPIO23 MOSI, GPIO19 MISO, GPIO5 CS_N, GPIO21 DATA_READY, GPIO22 RX_READY và GND. Xem [bảng chân, clock và reset](docs/SPI_KR260.md) trước khi nối. Không dùng dây RTS/CTS cũ chung với SPI.

**UART dự phòng**. Xem chi tiết tại [docs/WIRING_KR260_ESP32.md](docs/WIRING_KR260_ESP32.md). Tóm tắt:
- **Bắt buộc chung GND** và dùng đúng **mức logic 3.3V** (PMOD/HDIO bank 3.3V trên KR260).
- Mặc định trên ESP32: `TX = GPIO17` → KR260 RX, `RX = GPIO16` ← KR260 TX *(lưu ý: **ESP32-WROVER** có PSRAM dùng sẵn GPIO16/17, phải đổi chân trong `menuconfig`)*.
- Khuyến nghị nối thêm **RTS/CTS** (`GPIO18`/`GPIO19`) khi chạy baudrate ≥ `460800`.

---

## 2. Build & nạp firmware ESP32 (ESP-IDF)

```bash
cd esp32_pppos_bridge
idf.py set-target esp32        # chỉ cần khi thiết lập target lần đầu
idf.py menuconfig              # -> "QNX PPPoS Bridge Configuration"
idf.py build flash monitor
```

Các tùy chọn quan trọng trong `menuconfig`:
- **Wi-Fi Mode**:
  - `SoftAP` (mặc định): SSID `KR260-QNX-PPP`, pass `qnxkr260`, IP ESP32 là `192.168.4.1`.
  - `Station`: nhập SSID/pass router để PC vừa có Internet vừa SSH được KR260.
- **SPI** dùng SPI3, DMA, mode 0 ở 10 MHz mặc định. Chọn **Transport between ESP32 and KR260** để đổi giao tiếp.
- **UART**: Port (`2` hoặc `1`), chân TX/RX, baudrate (bắt đầu bằng `115200`), bật RTS/CTS nếu có nối dây.
- **Forwarding Mode**:
  - `NAPT Port Forwarding` (mặc định): forward TCP `22 → 22` (SSH/SCP) và `80 → 80` (HTTP) từ IP Wi-Fi của ESP32 sang `192.168.10.1` — **PC không cần thêm static route**.
  - `Pure IP Routing`: chỉ bật `CONFIG_LWIP_IP_FORWARD`, cần thêm route trên PC tới `192.168.10.0/24`.

---

## 3. Build & chạy phía KR260 (QNX 8.0)

### 3.1. Build driver và PTY bridge bằng QNX SDP 8.0

Trước khi build, sửa `PL_SPI_AXI_BASE` và `PL_SPI_IRQ` trong [pl_spi.h](qnx_kr260/pty_bridge/pl_spi.h) theo thiết kế Vivado và BSP. Xem [cách nối IRQ và kiểm tra địa chỉ](docs/SPI_KR260.md). Nếu dùng SPI, hãy dừng đường MMIO cũ trước khi khởi động driver.

```bash
source ~/qnx800/qnxsdp-env.sh
cd qnx_kr260/pty_bridge
make
```

`make` tạo hai binary QNX. `make linux` chỉ biên dịch PTY bridge cho Linux.

### 3.2. Copy lên KR260 và cấu hình

Copy các file sau lên KR260 (VD vào `/opt/pppos/`):
- `qnx_kr260/pty_bridge/uart_pty_bridge`
- `qnx_kr260/pty_bridge/devc-spi-slave` cho phương án C
- `qnx_kr260/scripts/*.sh`
- `qnx_kr260/ppp/ppp.conf` → copy vào `/etc/ppp/ppp.conf`

Trên KR260 (quyền `root`):

```sh
mkdir -p /etc/ppp
cp /opt/pppos/ppp.conf /etc/ppp/ppp.conf
chmod 600 /etc/ppp/ppp.conf
chmod +x /opt/pppos/*.sh /opt/pppos/uart_pty_bridge /opt/pppos/devc-spi-slave
```

> **Lưu ý route trên KR260:**
> - Nếu KR260 **không cắm cáp Ethernet**, giữ nguyên `add! default HISADDR` trong `ppp.conf`.
> - Nếu KR260 **đang cắm Ethernet làm default route**, hãy comment dòng `add! default HISADDR` và mở dòng `add! 192.168.4.0/24 HISADDR` (hoặc subnet router Wi-Fi nếu dùng chế độ STA).

### 3.3. Khởi động PPPoS

**SPI qua driver IRQ (phương án C)**. Nạp bitstream có chân `irq`. Chạy driver một lần trên KR260 nếu BSP chưa chạy sẵn. Chờ log `/dev/fifo_spi ready` rồi khởi động PPP.

```sh
/opt/pppos/devc-spi-slave &
SPI_PID=$!
# Sau khi driver báo ready
/opt/pppos/start_pppos.sh --spi-dev
```

`stop_pppos.sh` chỉ dừng PPP và PTY bridge. Nếu đã chạy driver thủ công như trên, dùng `kill "$SPI_PID"` và `wait "$SPI_PID"` trong cùng shell sau khi dừng bridge. Dừng driver trước khi nạp lại PL hoặc chạy MMIO trực tiếp.

**SPI qua MMIO trực tiếp**. Chỉ chạy khi driver đã dừng.

```sh
/opt/pppos/start_pppos.sh --spi
```

**UART dự phòng**. Thay `/dev/pl_uart0` bằng tên thiết bị UART của bạn.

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

## 5. Tăng tốc độ

Với SPI, giữ tỷ lệ clock PL tối thiểu 10 lần SCLK và kiểm tra timing theo [hướng dẫn SPI](docs/SPI_KR260.md). Tốc độ SPI chưa được đo trên board.

### UART sau khi đã chạy ổn ở `115200`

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
