// Dedicated mode-0 SPI port. All logic runs on s_axi_aclk (>= 10 x SCLK).
// AXI4-Lite, 4 KiB window, little-endian CPU. One outstanding read/write.
// Two independent 16-slot rings. Commit only on an exact 8192-bit CS window.
module spi_ppp_slave (
    (* X_INTERFACE_PARAMETER = "ASSOCIATED_BUSIF s_axi, ASSOCIATED_RESET s_axi_aresetn" *)
    input wire s_axi_aclk,
    (* X_INTERFACE_PARAMETER = "POLARITY ACTIVE_LOW" *)
    input wire s_axi_aresetn,
    input wire [11:0] s_axi_awaddr, input wire [2:0] s_axi_awprot,
    input wire s_axi_awvalid, output wire s_axi_awready,
    input wire [31:0] s_axi_wdata, input wire [3:0] s_axi_wstrb,
    input wire s_axi_wvalid, output wire s_axi_wready,
    output reg [1:0] s_axi_bresp, output reg s_axi_bvalid, input wire s_axi_bready,
    input wire [11:0] s_axi_araddr, input wire [2:0] s_axi_arprot,
    input wire s_axi_arvalid, output wire s_axi_arready,
    output reg [31:0] s_axi_rdata, output reg [1:0] s_axi_rresp,
    output reg s_axi_rvalid, input wire s_axi_rready,

    input wire spi_cs_n, input wire spi_sclk, input wire spi_mosi,
    output reg spi_miso, output wire data_ready, output wire rx_ready,
    (* X_INTERFACE_INFO = "xilinx.com:signal:interrupt:1.0 irq INTERRUPT",
       X_INTERFACE_PARAMETER = "SENSITIVITY LEVEL_HIGH" *)
    output reg irq
);
    wire clk = s_axi_aclk;
    wire rst = !s_axi_aresetn;
    (* ASYNC_REG = "TRUE" *) reg [2:0] cs, ck;
    (* ASYNC_REG = "TRUE" *) reg [1:0] di;
    wire start_cs = cs[2] && !cs[1];
    wire end_cs = !cs[2] && cs[1];
    wire rising = ck[1] && !ck[2];
    wire falling = !ck[1] && ck[2];

    always @(posedge clk) begin
        if (rst) begin
            cs <= 3'b111;
            ck <= 0;
            di <= 0;
        end else begin
            cs <= {cs[1:0], spi_cs_n};
            ck <= {ck[1:0], spi_sclk};
            di <= {di[0], spi_mosi};
        end
    end

    reg [4:0] rx_wr, rx_rd, tx_wr, tx_rd;
    wire rx_full = (rx_wr == (rx_rd ^ 5'h10));
    wire tx_full = (tx_wr == (tx_rd ^ 5'h10));
    wire rx_valid = rx_wr != rx_rd;
    wire tx_valid = tx_wr != tx_rd;
    reg [1:0] irq_enable;
    wire [1:0] ready = {!tx_full, rx_valid};
    // Level sources. Software arms only the directions with a pending request.
    // Register the output so pointer transitions cannot glitch the GIC input.
    always @(posedge clk)
        irq <= !rst && |(ready & irq_enable);
    assign data_ready = !rst && tx_valid;
    assign rx_ready = !rst && !rx_full;

    // AXI writes: capture AW and W in either order, then respond once.
    reg have_addr, have_data;
    reg [11:0] wa;
    reg [31:0] wd;
    reg [3:0] ws;
    assign s_axi_awready = !rst && !have_addr && !s_axi_bvalid;
    assign s_axi_wready = !rst && !have_data && !s_axi_bvalid;
    wire write = have_addr && have_data;
    wire aligned = ws == 4'hf && wa[1:0] == 0;
    wire tx_write = aligned && wa[11:10] == 2 && !tx_full;
    wire push = aligned && wa == 12'h00c && wd == 1 && !tx_full;
    wire pop = aligned && wa == 12'h008 && wd == 1 && rx_valid;
    wire set_mask = aligned && wa == 12'h014;

    always @(posedge clk) begin
        if (rst) begin
            have_addr <= 0;
            have_data <= 0;
            s_axi_bvalid <= 0;
            s_axi_bresp <= 0;
            tx_wr <= 0;
            rx_rd <= 0;
            irq_enable <= 0;
        end else begin
            if (s_axi_awready && s_axi_awvalid) begin
                wa <= s_axi_awaddr;
                have_addr <= 1;
            end
            if (s_axi_wready && s_axi_wvalid) begin
                wd <= s_axi_wdata;
                ws <= s_axi_wstrb;
                have_data <= 1;
            end
            if (s_axi_bready) s_axi_bvalid <= 0;
            if (write) begin
                have_data <= 0;
                have_addr <= 0;
                s_axi_bvalid <= 1;
                s_axi_bresp <= (tx_write || push || pop || set_mask) ? 2'b00 : 2'b10;
                if (set_mask) irq_enable <= wd[1:0];
                if (push) tx_wr <= tx_wr + 1'b1;
                if (pop) rx_rd <= rx_rd + 1'b1;
            end
        end
    end

    reg [31:0] errors;
    reg [31:0] rx_mem [0:4095];
    reg [31:0] tx_mem [0:4095];
    reg [31:0] rx_word, tx_word;
    reg read_pending;
    assign s_axi_arready = !rst && !read_pending && !s_axi_rvalid;

    // Synchronous RAM read, then hold response until RREADY.
    always @(posedge clk) begin
        rx_word <= rx_mem[{rx_rd[3:0], s_axi_araddr[9:2]}];
        if (rst) begin
            read_pending <= 0;
            s_axi_rvalid <= 0;
            s_axi_rresp <= 0;
            s_axi_rdata <= 0;
        end else begin
            if (s_axi_rready) s_axi_rvalid <= 0;
            if (read_pending) begin
                read_pending <= 0;
                s_axi_rdata <= rx_word;
                s_axi_rvalid <= 1;
            end
            if (s_axi_arvalid && s_axi_arready) begin
                s_axi_rvalid <= 1;
                s_axi_rresp <= 0;
                case (s_axi_araddr)
                    12'h000: s_axi_rdata <= 32'h53504931;
                    12'h004: s_axi_rdata <= {1'b1, 29'b0, ready}; // bit 31: IRQ capable
                    12'h010: s_axi_rdata <= errors;
                    12'h014: s_axi_rdata <= {30'b0, irq_enable};
                    default: begin
                        if (s_axi_araddr[11:10] == 1 && s_axi_araddr[1:0] == 0 && rx_valid) begin
                            read_pending <= 1;
                            s_axi_rvalid <= 0;
                        end else begin
                            s_axi_rdata <= 0;
                            s_axi_rresp <= 2'b10;
                        end
                    end
                endcase
            end
        end
    end

    reg active, sending, accepting, non_idle;
    reg [13:0] bits_seen;
    reg [30:0] shift;
    wire [31:0] assembled = {shift, di[1]};
    wire [11:0] rx_index = {rx_wr[3:0], bits_seen[12:5]};
    // Word memory is little endian. On the wire each byte is MSB first.
    always @(posedge clk) begin
        if (write && tx_write && !rst)
            tx_mem[{tx_wr[3:0], wa[9:2]}] <= wd;
        tx_word <= tx_mem[{tx_rd[3:0], bits_seen[12:5]}];
        if (active && rising && accepting && bits_seen < 8192 && bits_seen[4:0] == 31)
            rx_mem[rx_index] <= {assembled[7:0], assembled[15:8],
                                 assembled[23:16], assembled[31:24]};
    end

    always @(posedge clk) begin
        if (rst) begin
            active <= 0;
            sending <= 0;
            accepting <= 0;
            spi_miso <= 0;
            rx_wr <= 0;
            tx_rd <= 0;
            errors <= 0;
            bits_seen <= 0;
            non_idle <= 0;
            shift <= 0;
        end else if (start_cs) begin
            // Snapshot both directions so a mid-frame PUSH waits until next CS.
            active <= 1;
            accepting <= !rx_full;
            sending <= tx_valid;
            spi_miso <= tx_valid && tx_word[7];
            // CS and first clock can reach the synchronizers in the same cycle.
            bits_seen <= rising ? 1 : 0;
            shift <= {30'd0, di[1]};
            non_idle <= rising && di[1];
        end else if (end_cs && active) begin
            active <= 0;
            spi_miso <= 0;
            bits_seen <= 0;
            if (bits_seen == 8192) begin
                if (sending) tx_rd <= tx_rd + 1'b1;
                if (non_idle && accepting) rx_wr <= rx_wr + 1'b1;
                if (non_idle && !accepting) errors <= errors + 1'b1;
            end else errors <= errors + 1'b1;
        end else if (active) begin
            if (rising) begin
                if (bits_seen <= 8192) bits_seen <= bits_seen + 1'b1;
                shift <= assembled[30:0];
                if (di[1]) non_idle <= 1;
            end
            if (falling)
                spi_miso <= sending && bits_seen < 8192 && tx_word[bits_seen[4:0] ^ 5'd7];
        end
    end
endmodule
