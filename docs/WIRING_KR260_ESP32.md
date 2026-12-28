# Sơ đồ đấu dây KR260 (PL UART) ↔ ESP32

> **CẢNH BÁO MỨC ĐIỆN ÁP**: ESP32 hoạt động ở mức logic **3.3V** (không chịu được 5V). Trên **AMD Kria KR260**, hãy đảm bảo các chân gán cho IP core UART trên PL nằm trên **bank 3.3V** (ví dụ PMOD headers, HDIO). **Tuyệt đối không** đấu trực tiếp vào các chân HPIO **1.8V** mà không có mạch chuyển mức (level shifter).

## Bảng kết nối chân (mặc định)

| KR260 (PL UART IP core) | Hướng | ESP32 (mặc định `UART2`) | Ghi chú |
| :--- | :---: | :--- | :--- |
| `UART_TX` | `───>` | `GPIO16` (`RXD2`) | Chéo TX ↔ RX |
| `UART_RX` | `<───` | `GPIO17` (`TXD2`) | Chéo RX ↔ TX |
| `UART_RTS` *(tùy chọn)* | `───>` | `GPIO19` (`CTS2`) | Bật khi baud ≥ `460800` |
| `UART_CTS` *(tùy chọn)* | `<───` | `GPIO18` (`RTS2`) | Bật khi baud ≥ `460800` |
| `GND` | `───` | `GND` | **Bắt buộc nối chung GND** |

> **Lưu ý cho ESP32-WROVER (có PSRAM)**: các module **ESP32-WROVER** dùng sẵn **`GPIO16` / `GPIO17`** cho chip PSRAM nội bộ — **không được** dùng 2 chân mặc định này cho UART2! Hãy đổi `UART TX GPIO` / `UART RX GPIO` sang chân GPIO rảnh khác trong `idf.py menuconfig`.
>
> Nếu dùng **ESP32-C3** (chỉ có `UART0` và `UART1`) hoặc **ESP32-S3**, chỉnh lại `UART Port Number` và số chân GPIO trong `idf.py menuconfig` → `QNX PPPoS Bridge Configuration` → `UART`.

## Lưu ý cho IP core UART tự build trên FPGA PL

1. **RX FIFO sâu (khuyên dùng ≥ 1024 byte)**:
   - Giao thức SSH/SCP chạy trên TCP nên thường gửi dữ liệu theo cụm (burst).
   - Ở tốc độ `921600` bps (~92 byte/ms), nếu driver QNX bị preempt vài ms mà FIFO RX chỉ 16 byte thì chắc chắn bị **overrun / mất byte**.
2. **Ngắt RX (RX Interrupt) thay vì polling**:
   - Đảm bảo driver `read()` block chờ ngắt (hoặc ngủ ngắn) để không chiếm 100% CPU trên Cortex-A53.
   - `uart_pty_bridge` vẫn chạy được nếu `read()` của bạn trả về `0` khi FIFO rỗng (có sẵn `nanosleep` 1 ms), nhưng dùng blocking `read()` chờ ngắt sẽ giảm độ trễ SSH rõ rệt.
3. **Hardware Flow Control (RTS/CTS)**:
   - Khi nối dây đủ 4 tín hiệu dữ liệu + điều khiển, tốc độ `921600` – `3000000` bps mới thực sự ổn định khi truyền file lớn bằng `scp`.
4. **Dây nối ngắn & xoắn GND**:
   - Khi chạy ≥ `921600` bps, giữ dây jumper ngắn (< 15 cm) và tránh đặt sát nguồn xung / anten Wi-Fi ESP32.
