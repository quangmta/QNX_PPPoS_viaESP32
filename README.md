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
                                          | TCP 22, 80, 8080   |                       |   ↕                          |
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
- **UART** mặc định dùng UART2, TX GPIO17, RX GPIO16, 921600 baud, bộ đệm RX/TX 8192 byte. Đặt cùng tốc độ ở IP PL và chỉ bật RTS/CTS khi đã nối dây và cấu hình cả hai đầu.
- **Forwarding Mode**:
  - `NAPT Port Forwarding` mặc định chuyển TCP `22 → 22` (SSH/SCP) và `80 → 80` (HTTP) từ IP Wi-Fi của ESP32 sang `192.168.10.1`. SoftAP còn bật `8080 → 8080` cho ứng dụng web. Trong chế độ STA, bật cổng phụ trong menuconfig nếu cần.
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

Với `-v`, mỗi dòng `[UART->PTY ... B]` ứng với một lần đọc UART. Bridge chuyển
ngay dữ liệu sang PTY. Luồng chính ghi tối đa 64 byte hex mỗi lần đọc và
kiểm tra FCS-16 trên toàn bộ bản sao theo từng chiều khi gặp cờ `7e` tiếp theo.

- `[PPP UART->PTY] LCP code=02 id=01 decoded=26 min=26 FCS=OK` cho biết
  Configure-Ack có FCS hợp lệ, kể cả khi dữ liệu đến qua nhiều lần đọc.
- `decoded=14 min=26 FCS=BAD TRUNCATED` cho biết thiếu ít nhất 12 byte
  sau giải escape, tính cả FCS và bỏ hai cờ. `FCS=ABORT` báo `7d` ngay trước cờ.
- `[trace] skipped` báo tràn bộ đệm log. Bộ kiểm tra đồng bộ lại từ cờ kế tiếp.
  Dòng này không cho biết FIFO UART có tràn hay không.

Nếu liên tục gặp `TRUNCATED`, thử chạy không có `-v`, giữ nguyên baud và
so sánh kết quả bắt tay. Kiểm tra bộ đếm overrun và số byte còn trong FIFO
RX ngay sau bản tin. Nếu còn dữ liệu dưới ngưỡng ngắt, kiểm tra ngắt RX
timeout và cách driver đọc hết FIFO. Tốc độ UART thực do IP PL và ESP32
thiết lập, thay `set speed` trên PTY không đổi tốc độ đường truyền.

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

# Trên SoftAP, dùng cổng relay 2222 cho SCP. Với STA, dùng cổng SSH trực tiếp.
scp -P 2222 test.bin qnxuser@192.168.4.1:/tmp/
# (Nếu QNX không có sftp-server, thêm cờ -O để dùng giao thức SCP cổ điển)
scp -O -P 2222 test.bin qnxuser@192.168.4.1:/tmp/

# Tải file từ KR260 về PC
scp -P 2222 qnxuser@192.168.4.1:/tmp/output.log ./

# Truy cập Web Server chạy trên KR260 (port 80)
# Mở trình duyệt tới: http://192.168.4.1/
```

### Web trên cổng 8080

Sau khi PPP UP, kiểm tra log ESP32 có dòng
`Port map [EXTRA]: 192.168.4.1:8080 -> 192.168.10.1:8080 (TCP)`.
Nếu dùng `sdkconfig` cũ, vào `idf.py menuconfig` → `QNX PPPoS Bridge Configuration`
→ `PPPoS & Forwarding Settings`, bật `Enable Extra TCP Port Forward`, đặt
cả hai cổng phụ bằng `8080`, build và nạp lại.

Trên KR260, vào thư mục chỉ chứa các tệp muốn chia sẻ rồi chạy lệnh sau.

```sh
python -m http.server 8080 --bind 192.168.10.1
```

Từ PowerShell trên laptop đã kết nối SoftAP, chạy
`curl.exe --noproxy "*" -v http://192.168.4.1:8080/`.
Ứng dụng chỉ lắng nghe trên `127.0.0.1` sẽ không nhận được kết nối qua PPP.
Có thể thử ngay qua SSH trước khi nạp firmware bằng
`ssh -N -L 127.0.0.1:18080:192.168.10.1:8080 qnxuser@192.168.4.1`
nếu sshd cho phép chuyển tiếp, rồi mở `http://127.0.0.1:18080/`.

---

## 5. Đo và tối ưu SCP

### Truyền file qua cổng 2222 trên SoftAP

Khi bỏ `-P 2222`, lệnh `scp` thường dùng cổng 22 qua NAPT và bỏ qua relay.
Khi cả Wi-Fi và PPP đã lên, log phải có `SoftAP SCP relay ready: TCP 2222 -> KR260:22`.
Kiểm tra có thêm dòng `SCP relay connected` khi bắt đầu truyền.
ESP32 dùng hai kết nối TCP, tạm dừng đọc từ một bên khi phía kia chưa
nhận hết dữ liệu. SSH vẫn xác thực với KR260. Trên QNX, địa chỉ nguồn của
phiên qua cổng 2222 là IP PPP của ESP32, mặc định `192.168.10.2`.

```powershell
scp -P 2222 test.bin qnxuser@192.168.4.1:/tmp/
scp -P 2222 qnxuser@192.168.4.1:/tmp/test.bin ./test-return.bin
python tools/bench_scp.py -P 2222 qnxuser@192.168.4.1
```

Chạy lần lượt. Nếu dùng SCP cổ điển, thêm `-O`. Lần đầu dùng cổng 2222,
đối chiếu fingerprint với máy KR260 đã xác minh. Cổng này phục vụ một
phiên mỗi lần và đóng sau 120 giây không truyền dữ liệu. Có thể giữ phiên
SSH quản trị trên cổng 22. Cổng 22 vẫn dùng NAPT trực tiếp. Đặt
`CONFIG_BRIDGE_SCP_RELAY_PORT=0` để tắt cổng phụ, hoặc chọn cổng khác
chưa được ánh xạ. Cổng này chỉ áp dụng cho SoftAP ở chế độ port mapping.

Firmware điều tiết riêng chiều laptop → KR260 ở 80% tốc độ UART 8N1,
tương đương 73728 B/s dữ liệu TCP tại 921600 baud, trước khi trừ overhead SSH.
Relay tạm dừng upload khi hàng đợi PPP TX đạt 1/4 và cho phép gửi tiếp
khi giảm xuống 1/8. Chiều tải về vẫn hoạt động khi upload bị tạm dừng.
Xem `TX_drop_delta` cuối phiên để biết số byte ESP32 bỏ trên toàn đường
PPP trong thời gian đó, bao gồm cả lưu lượng khác nếu có.

Khi so sánh, ghi lại mức tăng của `TX_drop` trong từng lần chạy. Bộ đếm
tích lũy suốt lần khởi động. Nếu `link_up_count` tăng mà không có dòng
`BOOT reset_reason` mới, PPP đã báo UP thêm lần nữa trong cùng lần chạy.
Xem log `PPP down` và các dòng ngay trước đó để xác định nguyên nhân.

### Đo đối chứng qua cổng 22

Để so sánh trước và sau khi cập nhật, trên laptop chạy từ thư mục gốc dự án
với Python 3 và OpenSSH. Thay `qnxuser` bằng tài khoản đang dùng.

```powershell
python tools/bench_scp.py -P 22 qnxuser@192.168.4.1
```

Công cụ mặc định dùng cổng 2222. Thêm `-P 22` như trên để đo qua NAPT.
Công cụ tạo file ngẫu nhiên 2 MiB, tải lên `/tmp` trên KR260, tải ngược lại,
so sánh từng byte và gọi SSH xóa file thử. Có thể cần nhập mật khẩu 3 lần.
Nếu không có SFTP, thêm `-O`. Khi không lấy được thời gian từ OpenSSH, kết quả
có ghi chú thời gian đo bao gồm đăng nhập. Luôn dùng cùng chế độ khi so sánh.

1. Giữ FIFO PL 8192 byte và 921600 baud ở cả hai đầu. Kiểm tra cấu hình UART trong `menuconfig` khi dùng lại `sdkconfig` cũ.
2. Trong profile `esp32` của `/etc/ppp/ppp.conf` trên QNX, đặt `set mru 1500`, `set mtu 1500` và giữ `set accmap 0`. Chỉ sửa các dòng liên quan nếu thiết bị có route riêng. Script kiểm tra tệp `PPP_CONF` nhưng không tự cài tệp đó vào `/etc/ppp`.
3. Từ console QNX, khởi động lại PPP bằng `./stop_pppos.sh` rồi `./start_pppos.sh /dev/fifo_uart`. Bỏ `-v` và `-b 1` khi đo. Kiểm tra MTU trên cả `ifconfig tun0` và log `PPP connected!` của ESP32.
4. Dùng cùng một file vài MiB và cùng đích lưu, đo riêng hai chiều với `scp -o Compression=no`. So sánh tốc độ ổn định trong ít nhất 10 giây. Trên ESP32, TX là chiều laptop → QNX, RX là chiều QNX → laptop. Kiểm tra `TX_drop`, `RX_drop`, `RX_overflow` có tăng trong lúc truyền không.
5. Nếu `TX_drop` tăng, thử lại với `--limit 600` để kiểm tra ảnh hưởng của các đợt gửi dồn. Tùy chọn này giới hạn SCP ở 600 Kbit/s. Chỉ giữ giới hạn nếu tốc độ thực đo tốt hơn. Nếu `RX_full` tăng, bộ đệm phần mềm từng đầy. `RX_overflow` báo tràn FIFO phần cứng ESP32. Theo dõi riêng bộ đếm overrun của PL cho chiều ngược lại.

Hàng đợi `CONFIG_BRIDGE_PPP_TX_STREAM_SIZE` trên ESP32 mặc định là 16 KiB,
tách khỏi bộ đệm UART TX 8 KiB. Hàng đợi giúp hấp thụ các đợt Wi-Fi gửi dồn
nhưng có thể tăng độ trễ SSH khi truyền file lớn. `set speed` và `set ctsrts`
trên PTY không cấu hình UART vật lý.

| Baudrate | Trần UART 8N1 mỗi chiều, trước PPP/TCP/SSH |
| :--- | :--- |
| `921600` | 90 KiB/s |
| `1500000` | 146,5 KiB/s |
| `2000000` | 195,3 KiB/s |

*(Xem thêm cách xử lý sự cố tại [docs/TROUBLESHOOTING.md](docs/TROUBLESHOOTING.md).)*
