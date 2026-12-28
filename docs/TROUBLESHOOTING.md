# Hướng dẫn gỡ lỗi (Troubleshooting)

**Nếu dùng SPI**, bắt đầu từ [kiểm tra giao tiếp SPI với KR260](SPI_KR260.md#4-kiểm-tra-và-xử-lý-lỗi). Kiểm tra DATA_READY, RX_READY và các bộ đếm SPI, sau đó kiểm tra PPP. Các bước liên quan UART, baudrate và RTS/CTS dưới đây chỉ áp dụng cho chế độ Legacy UART.

## 1. PPP không lên được (`tun0` không có IP `192.168.10.1`)

1. **Kiểm tra byte có qua lại UART không**:
   ```sh
   ./stop_pppos.sh
   ./start_pppos.sh /dev/pl_uart0 -v
   tail -f /tmp/uart_pty_bridge.log
   ```
   - Phải thấy cả `[PTY->UART ...]` và `[UART->PTY ...]` chứa cờ khung PPP **`7e`** (ví dụ `7e ff 03 c0 21 ...` là gói LCP).
   - Nếu chỉ có `PTY->UART` mà **không có** `UART->PTY`: kiểm tra lại chân chéo TX/RX, chung GND, mức áp 3.3V, và log ESP32 (`idf.py monitor`).
   - Nếu byte nhận được bị **rác** (không phải `7e ... 7e`): sai baudrate giữa PL UART và `CONFIG_BRIDGE_UART_BAUDRATE` (hoặc clock FPGA cấp cho baud generator chưa khớp).

2. **Kiểm tra ESP32 đã nhận được frame PPP chưa**:
   - Mở `idf.py monitor` xem dòng `Status: Wi-Fi=UP PPP=... | UART RX=... TX=...`.
   - Để xem chi tiết bắt tay LCP/IPCP, bỏ comment 2 dòng sau trong `esp32_pppos_bridge/sdkconfig.defaults` (hoặc bật trong `menuconfig`):
     ```ini
     CONFIG_LWIP_PPP_DEBUG_ON=y
     CONFIG_LOG_DEFAULT_LEVEL_DEBUG=y
     ```

3. **Kiểm tra `io-sock` và `/dev/tun` trên QNX 8.0**:
   - Chạy `./check_qnx_services.sh`. Nếu thiếu `/dev/tun`, đảm bảo `io-sock` đã được khởi động trước khi chạy `ppp`.

## 2. ESP32 đã báo `PPP connected` nhưng PC không SSH / mở Web được

1. **Kiểm tra ping hai đầu trước**:
   - Trên KR260: `ping -c 3 192.168.10.2`
   - Nếu không ping được → xem lại `ifconfig -a` (xem `tun0` có UP và IP `192.168.10.1` chưa).
2. **Kiểm tra return route trên KR260**:
   - Chạy `netstat -rn` trên KR260.
   - Khi PC (`192.168.4.2`) SSH tới ESP32 (`192.168.4.1:22`), ESP32 port-forward vào `192.168.10.1:22`. KR260 phải biết đường trả gói về `192.168.4.2` qua `192.168.10.2` (`add! default HISADDR` hoặc `add! 192.168.4.0/24 HISADDR`).
   - Nếu KR260 đồng thời cắm Ethernet có sẵn `default route`, gói trả lời có thể đi nhầm ra Ethernet! Hãy thêm route cụ thể tới subnet Wi-Fi (`add! 192.168.4.0/24 HISADDR`).
3. **Kiểm tra `sshd` và port 22/80 trên KR260**:
   - Chạy `./check_qnx_services.sh`, xem `netstat -an -p tcp | grep LISTEN` có `*.22` và `*.80` chưa.
   - Kiểm tra user `qnxuser` có mật khẩu hợp lệ và `sshd_config` không chặn password auth / user này.

## 3. Lỗi khi truyền file bằng `scp`

- OpenSSH mới trên PC mặc định dùng giao thức **SFTP** cho `scp`. Nếu QNX image chưa cài `sftp-server` (hoặc sai đường dẫn `Subsystem sftp` trong `sshd_config`), `scp` sẽ báo `subsystem request failed`.
- **Cách khắc phục nhanh**: thêm cờ `-O` (chữ O hoa) để dùng giao thức SCP cổ điển:
  ```bash
  scp -O file.bin qnxuser@192.168.4.1:/tmp/
  ```

## 4. SCP chạy chậm bất thường hoặc bị đứt kết nối giữa chừng

1. **Kiểm tra `set accmap 0`**: nếu thiếu dòng này, dữ liệu mã hóa SSH/SCP bị escape tăng ~13%.
2. **RX Overrun ở PL UART**: khi gửi file lớn ở baud ≥ `460800`, không có RTS/CTS hoặc FIFO nhỏ sẽ rớt byte → TCP retransmit liên tục. Giải pháp:
   - Hạ baud xuống mức ổn định hơn để xác nhận (VD `460800` → `115200`), hoặc
   - Nối thêm dây RTS/CTS và bật ở cả ESP32 (`CONFIG_BRIDGE_UART_HW_FLOWCTRL`) và QNX (`set ctsrts on`).
3. **Giảm lag khi vừa SSH vừa SCP**: giữ `set mru 576` / `set mtu 576` ở baudrate ≤ `460800`.
4. **Kiểm tra bộ nhớ / tải CPU của `uart_pty_bridge`**: nếu driver PL UART `read()` trả `0` liên tục không block, `uart_pty_bridge` sẽ tự `nanosleep` 1 ms để tránh ăn CPU 100%, nhưng nếu dùng ngắt RX để block sẽ mượt nhất.
