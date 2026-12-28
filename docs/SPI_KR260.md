# SPI giữa ESP32 và FPGA trên KR260

ESP32 là SPI master và PPP client. FPGA làm SPI slave, có hai FIFO độc lập trong PL. Trên KR260, chương trình `uart_pty_bridge` chạy với tùy chọn `-a` để truy cập AXI4-Lite trực tiếp từ QNX. Tên chương trình và PTY `/dev/ppp_uart` được giữ để dùng lại profile PPP. Ở chế độ SPI, chương trình không mở UART, không yêu cầu driver SPI của PS và không dùng RTS/CTS.

## 1. Tích hợp vào Vivado

1. Thêm [spi_ppp_slave.v](../fpga/spi_ppp_slave.v) vào Design Sources. Trong Block Design chọn **Add Module → spi_ppp_slave**. File `tb_spi_ppp_slave.sv` chỉ dùng cho mô phỏng.
2. Nối master AXI của PS qua SmartConnect tới cổng slave AXI4-Lite 32 bit của module. Nối `s_axi_aclk` với clock PL 100 MHz và `s_axi_aresetn` với reset đồng bộ tích cực thấp của cùng miền clock.
3. Trong Address Editor, cấp một vùng MMIO riêng, căn 4 KiB và ghi lại **địa chỉ vật lý cơ sở nhìn từ PS**. Chỉ 4096 byte đầu được dùng. Kiểm tra địa chỉ không trùng RAM hay ngoại vi khác và không có driver khác truy cập khối này.
4. Đưa sáu tín hiệu SPI và handshake ra ngoài. Gán chân XDC theo đúng đầu nối và VCCO của thiết kế KR260. Chọn mức logic tương thích 3,3 V với ESP32 hoặc dùng bộ chuyển mức phù hợp. Nối chung GND. Không nối GPIO18/19 với RTS/CTS cũ khi chuyển sang SPI.
5. Kiểm tra timing sau place & route, tạo bitstream và nạp PL trước khi chạy bridge QNX. Không nạp lại PL khi chương trình còn truy cập MMIO.

| ESP32 mặc định | Hướng từ ESP32 | Cổng RTL | Ý nghĩa |
|---|---|---|---|
| GPIO18 | ra | `spi_sclk` | Mode 0, mặc định 10 MHz |
| GPIO23 | ra | `spi_mosi` | Byte đi tới QNX |
| GPIO19 | vào | `spi_miso` | Byte về từ QNX |
| GPIO5 | ra | `spi_cs_n` | Tích cực thấp, giữ cao khi rỗi |
| GPIO21 | vào | `data_ready` | Mức 1 khi QNX có gói chờ đọc |
| GPIO22 | vào | `rx_ready` | Mức 1 khi FPGA còn chỗ nhận một gói |
| GND | chung | GND | Mass chung |

Dành riêng bus này cho FPGA vì MISO được lái cả khi CS cao. Giữ CS cao khi ESP32 reset. GPIO5 là chân strapping của ESP32, tránh mạch kéo xuống lúc khởi động. Dùng dây ngắn và chân IO_MUX mặc định. RTL lấy mẫu đồng bộ cạnh SCLK bằng clock PL, cần **PL ≥ 10 × SCLK**, duty cycle SCLK gần 50% và CS cao ít nhất 5 chu kỳ PL giữa hai giao dịch. Với PL 100 MHz, giới hạn thiết kế này là 10 MHz. Muốn thử 20 MHz cần PL tối thiểu 200 MHz và phải kiểm tra lại độ trễ MISO, đường dây và timing. Tần số cấu hình trong menu chưa đảm bảo tốc độ truyền thực tế.

## 2. Khởi động

Từ ESP-IDF Terminal ở thư mục `esp32_pppos_bridge`, chạy `idf.py menuconfig` rồi chọn **QNX PPPoS Bridge Configuration → Transport between ESP32 and KR260 → SPI master to FPGA slave**. Kiểm tra các GPIO và tốc độ trong **SPI master**. Chạy `idf.py build`, sau đó `idf.py -p COM11 flash monitor` nếu board vẫn ở COM11. UART console và cổng nạp giữ nguyên.

Trong [pl_spi.h](../qnx_kr260/pty_bridge/pl_spi.h), thay giá trị mẫu dưới đây bằng địa chỉ vật lý của SPI trong Vivado Address Editor, căn 4 KiB.

```c
#define PL_SPI_AXI_BASE 0xA0000000ULL
```

Địa chỉ được biên dịch vào `uart_pty_bridge`. Mỗi lần đổi địa chỉ, build lại trên máy có QNX SDP 8.0 và chép binary mới lên KR260. Chạy từ gốc repo sau khi nạp môi trường SDP.

```sh
cd qnx_kr260/pty_bridge
make
```

Copy binary và scripts theo [README](../README.md). Đặt profile tại `/etc/ppp/ppp.conf`. Kiểm tra route trước khi chạy vì profile mẫu thay default route. Nếu cần giữ Ethernet làm mặc định, chỉ thêm route cho subnet Wi-Fi. Cần `io-sock`, `/dev/tun`, PTY và quyền ánh xạ vùng vật lý đã cấp. Chỉ dùng địa chỉ lấy từ thiết kế đã nạp. Địa chỉ sai có thể gây lỗi bus khi đọc ID.

```sh
/opt/pppos/start_pppos.sh --spi
tail -f /tmp/uart_pty_bridge.log
```

Bridge kiểm tra ID, tạo PTY rồi script khởi động `ppp -dedicated esp32`. `set speed` trong profile chỉ dành cho PTY. MTU/MRU 1500 có thể đi qua nhiều giao dịch SPI. Dừng bằng `/opt/pppos/stop_pppos.sh` trước khi đổi bitstream hoặc transport.

## 3. Giao thức và thanh ghi

Mỗi lần CS thấp có đúng 8192 xung clock, song công, bit cao trước. Mỗi chiều truyền một khối 1024 byte. Nếu không có dữ liệu, gửi 1024 byte 0. Khi RX_READY thấp, ESP32 vẫn đọc được MISO bằng cách gửi khối rỗng. Khi cả hai phía không có việc, master chờ ngắt GPIO hoặc dữ liệu PPP. FPGA chốt trạng thái TX và RX khi bắt đầu CS. CS ngắn hoặc dài hơn quy định không làm thay đổi con trỏ FIFO.

| Vị trí byte | Nội dung |
|---|---|
| 0–1 | `0x53 0x50` |
| 2–3 | N, số byte PPP, little-endian, 1–1018 |
| 4 đến 3+N | Đoạn liên tục của luồng PPP đã escape |
| 4+N và 5+N | CRC-16/CCITT-FALSE little-endian trên header và N byte, poly 0x1021, init 0xffff |
| Phần còn lại | Đệm 0 |

[Codec C dùng chung](../shared/spi_frame.h) kiểm tra độ dài và CRC ở phía nhận. FPGA chỉ lưu và chuyển nguyên khối. Khối lỗi bị bỏ, không có ACK hay phát lại ở lớp SPI. TCP có thể truyền lại dữ liệu bị mất. Mỗi FIFO chứa 16 khối, tương đương 16 KiB.

| Offset | Truy cập | Chức năng theo hướng nhìn từ QNX |
|---|---|---|
| 0x000 | R | ID `0x53504931` |
| 0x004 | R | Bit 0 có RX, bit 1 còn chỗ TX |
| 0x008 | W | Ghi 1 sau khi đọc xong để nhả khối RX |
| 0x00c | W | Ghi 1 sau khi ghi đủ 256 word để đưa khối vào TX |
| 0x010 | R | Số giao dịch sai số xung hoặc dữ liệu tới khi RX đầy |
| 0x400–0x7fc | R | Cửa sổ RX, 256 word 32 bit |
| 0x800–0xbfc | W | Cửa sổ TX, 256 word 32 bit |

Dùng truy cập 32 bit căn hàng, little-endian, ghi đủ bốn byte. Word đầu của khối hợp lệ là `(N << 16) | 0x5053`. Mỗi chiều chỉ có một luồng QNX điều khiển. ESP32 dùng DMA, QNX dùng MMIO và kiểm tra FIFO định kỳ. Không có DMA phía PS trong phiên bản này.

## 4. Kiểm tra và xử lý lỗi

- Sau khi PL reset và trước khi TX có dữ liệu, RX_READY phải cao và DATA_READY thấp. Nếu không có xung SCLK trong lúc PPP đang kết nối, kiểm tra RX_READY, CS và chọn đúng transport.
- Nếu TX tăng nhưng RX bằng 0, kiểm tra bộ đếm RX bên QNX, đường MOSI, trạng thái PPP Server, sau đó kiểm tra TX bên QNX, DATA_READY và MISO. Dùng `--spi -v` để xem 32 byte đầu của mỗi lần đọc. Chỉ bật khi gỡ lỗi vì log có thể chứa dữ liệu ứng dụng.
- Nếu `err` hoặc `PL_errors` tăng, hạ SCLK xuống 5 MHz và kiểm tra đủ 8192 xung mỗi lần CS thấp. Nếu `drop` tăng, kiểm tra hàng đợi lwIP và thời gian QNX phục vụ FIFO.
- Dấu hiệu kết nối thành công gồm `PPP connected!`, `BRIDGE READY` và `Wi-Fi=UP PPP=UP`. Từ QNX chạy `ping 192.168.10.2`, sau đó thử SSH từ PC. Đo bằng file thực trước khi kết luận tốc độ.
- Để quay về UART, chọn **Legacy UART**, kiểm tra lại baudrate và dây, nạp firmware tương ứng rồi khởi động script với đường dẫn thiết bị UART.

## 5. Kiểm thử không cần board

Từ gốc repo với GCC, ModelSim và Vivado trong PATH, có thể chạy từng nhóm lệnh độc lập. Chạy trong thư mục tạm và chỉnh đường dẫn nếu muốn giữ các sản phẩm build ngoài repo.

```sh
gcc -std=c11 -O2 -Wall -Wextra -Werror tests/test_spi.c -o test_spi
./test_spi
vlib work
vlog -sv fpga/spi_ppp_slave.v fpga/tb_spi_ppp_slave.sv
vsim -c work.tb_spi_ppp_slave -do "run -all; quit -f"
vivado -mode batch -source fpga/synth.tcl
```

Mô phỏng kiểm tra dữ liệu hai chiều, CS bị ngắt, truyền rỗng, vòng FIFO và chống tràn. Tổng hợp độc lập chỉ kiểm tra RTL và clock nội bộ, chưa bao gồm constraint chân, clock skew, tải đường dây hoặc kiểm tra toàn bộ thiết kế KR260.
