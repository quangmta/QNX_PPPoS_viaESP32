# Hướng dẫn gỡ lỗi (Troubleshooting)

## 1. PPP không lên được (`tun0` không có IP `192.168.10.1`)

1. **Kiểm tra byte có qua lại UART không**:
   ```sh
   ./stop_pppos.sh
   ./start_pppos.sh /dev/pl_uart0 -v
   tail -f /tmp/uart_pty_bridge.log
   ```
   - Mỗi dòng hex tương ứng một lần đọc, tối đa 64 byte được in ra. Một khung có thể trải trên nhiều dòng. Ví dụ, `7e ff 7d 23 c0 21` bắt đầu một khung LCP. Hai Configure-Request có thể dùng ID khác nhau.
   - `[PTY->UART]` ghi nhận dữ liệu đọc từ PTY trước khi gọi `write()`. Luồng chính in log sau đó. Nếu có lỗi, xem `ret`, `errno`, `request` và `accepted`. Ví dụ `accepted=19/45` nghĩa là các lần ghi trước đó đã báo nhận 19 byte trong khối 45 byte. Không thể suy ra số byte thực sự trên dây chỉ từ giá trị trả về.
   - Nếu nghi driver chờ đủ 1024 byte hoặc chỉ chấp nhận khối nhỏ, thử tạm `./start_pppos.sh /dev/fifo_uart -b 1 -v` sau khi dừng phiên PPP cũ. Cờ `-b` giới hạn cả đọc và ghi UART. Nếu chạy được, tăng dần lên 8, 16, 32 và so sánh log. Bỏ `-b 1 -v` sau khi chẩn đoán để giảm tải.
   - Nếu `reads=1 empty=0` giữ nguyên và RX bằng 0, lần đọc đầu có thể đang bị chặn. Nếu `empty` tăng, driver đang trả về 0 hoặc EAGAIN. `stalls` đếm các lần ghi UART trả về 0 hoặc EAGAIN. Bộ đếm RX/TX tính số byte mà UART báo đọc/ghi được, kể cả khi chỉ xử lý được một phần khối.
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
3. **Kiểm tra cổng dịch vụ trên KR260**
   - Chạy `netstat -an -p tcp | grep LISTEN`. Với HTTP 8080, tìm `*.8080` hoặc `192.168.10.1.8080`. Nếu chỉ có `127.0.0.1.8080`, đổi địa chỉ lắng nghe sang IP PPP sau khi PPP UP.
   - Trên ESP32, kiểm tra log có `Port map [EXTRA]` cho TCP 8080 ở cả hai đầu. Nếu thiếu, bật cổng phụ trong menuconfig và nạp lại. Cổng 80 và 8080 có quy tắc riêng.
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
   - Nếu phần cứng hỗ trợ, nối thêm dây RTS/CTS và bật ở cả ESP32 (`CONFIG_BRIDGE_UART_HW_FLOWCTRL`) và IP PL hoặc driver UART. Bật trên PTY không điều khiển chân PL.
3. **Giảm lag khi vừa SSH vừa SCP**: giữ `set mru 576` / `set mtu 576` ở baudrate ≤ `460800`.
4. **Kiểm tra bộ nhớ / tải CPU của `uart_pty_bridge`**: nếu driver PL UART `read()` trả `0` liên tục không block, `uart_pty_bridge` sẽ tự `nanosleep` 1 ms để tránh ăn CPU 100%, nhưng nếu dùng ngắt RX để block sẽ mượt nhất.
