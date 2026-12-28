`timescale 1ns/1ps
module tb_spi_ppp_slave;
    reg clk=0, resetn=0, cs=1, sclk=0, mosi=0;
    always #5 clk = ~clk;
    wire miso, data_ready, rx_ready, irq;
    reg [11:0] aw, ar;
    reg [31:0] wd;
    reg av=0, wv=0, rv=0;
    wire a_ready, w_ready, r_ready, bv, valid;
    wire [31:0] rd;
    wire [1:0] br, rr;
    spi_ppp_slave dut(
        .s_axi_aclk(clk), .s_axi_aresetn(resetn),
        .s_axi_awaddr(aw), .s_axi_awprot(3'b0), .s_axi_awvalid(av), .s_axi_awready(a_ready),
        .s_axi_wdata(wd), .s_axi_wstrb(4'hf), .s_axi_wvalid(wv), .s_axi_wready(w_ready),
        .s_axi_bresp(br), .s_axi_bvalid(bv), .s_axi_bready(1'b1),
        .s_axi_araddr(ar), .s_axi_arprot(3'b0), .s_axi_arvalid(rv), .s_axi_arready(r_ready),
        .s_axi_rdata(rd), .s_axi_rvalid(valid), .s_axi_rready(1'b1), .s_axi_rresp(rr),
        .spi_cs_n(cs), .spi_sclk(sclk), .spi_mosi(mosi), .spi_miso(miso),
        .data_ready(data_ready), .rx_ready(rx_ready), .irq(irq)
    );

    task automatic put(input [11:0] addr, input [31:0] word);
        begin
            wait(a_ready && w_ready);
            @(negedge clk);
            aw = addr; wd = word;
            // Alternate relative ordering of address and data.
            av = !addr[2]; wv = addr[2];
            @(negedge clk);
            av = addr[2]; wv = !addr[2];
            @(negedge clk); av=0; wv=0;
            wait(bv); #1;
            if (br !== 0) $fatal(1,"write failed at %h",addr);
        end
    endtask

    task automatic check_read(input [11:0] addr, input [31:0] expected);
        begin
            wait(r_ready);
            @(negedge clk); ar=addr; rv=1;
            @(negedge clk); rv=0;
            wait(valid); #1;
            if (rr !== 0 || rd !== expected)
                $fatal(1,"read %h got %h expected %h",addr,rd,expected);
        end
    endtask

    function automatic [31:0] pattern(input integer i, input integer seed);
        pattern = 32'h47025053 ^ (i * 32'h17213749) ^ (seed << 16);
    endfunction

    task automatic transfer(input integer count, input integer tx, input integer rx);
        integer j;
        reg [31:0] send_word, expect_word;
        begin
            #103; cs=0;
            for (j=0; j<count; j=j+1) begin
                send_word = tx < 0 ? 0 : pattern(j/32,tx);
                expect_word = rx < 0 ? 0 : pattern(j/32,rx);
                mosi=send_word[(j%32)^7];
                if (tx == 9 && j == 0) #1;
                else #50;
                sclk=1;
                if (miso !== expect_word[(j%32)^7]) $fatal(1,"MISO mismatch bit %d",j);
                #50; sclk=0;
            end
            #50; cs=1; #100;
        end
    endtask

    integer i;
    initial begin
        #100; resetn=1;
        check_read(0,32'h53504931);
        check_read(4,32'h80000002);
        check_read(20,0);
        if (irq !== 0) $fatal(1,"IRQ enabled after reset");
        put(20,1);
        for(i=0;i<256;i=i+1) put('h800+4*i,pattern(i,1));
        put(12,1);
        if (!data_ready) $fatal(1,"missing DATA_READY");
        transfer(117,2,1);
        check_read(16,1);
        check_read(4,32'h80000002);
        if (irq !== 0) $fatal(1,"short transaction triggered RX IRQ");
        transfer(8192,2,1);
        if (data_ready) $fatal(1,"stale DATA_READY");
        check_read(4,32'h80000003);
        if (irq !== 1) $fatal(1,"missing RX IRQ");
        put(20,0); check_read(20,0);
        if (irq !== 0) $fatal(1,"IRQ not masked");
        put(20,1); check_read(20,1);
        if (irq !== 1) $fatal(1,"lost RX IRQ when rearmed");
        for(i=0;i<256;i=i+1) check_read('h400+4*i,pattern(i,2));
        put(8,1);
        transfer(8192,-1,-1);
        check_read(4,32'h80000002);
        if (irq !== 0) $fatal(1,"stale RX IRQ");
        for(i=0;i<16;i=i+1) transfer(8192,i,-1);
        if (rx_ready) $fatal(1,"full RX ring");
        // A full RX ring must not prevent draining the TX ring.
        for(i=0;i<256;i=i+1) put('h800+4*i,pattern(i,3));
        put(12,1);
        transfer(8192,-1,3);
        transfer(8192,18,-1);
        check_read(16,2);
        for(i=0;i<16;i=i+1) begin
            check_read('h400,pattern(0,i));
            put(8,1);
        end
        check_read(4,32'h80000002);
        if (!rx_ready) $fatal(1,"stuck RX_READY");
        // Fill TX, then free one slot. TX space must signal only when enabled.
        for(i=0;i<256;i=i+1) put('h800+4*i,pattern(i,0));
        for(i=0;i<16;i=i+1) put(12,1);
        put(20,2); check_read(4,32'h80000000);
        if (irq !== 0) $fatal(1,"TX IRQ asserted while full");
        transfer(8192,-1,0);
        if (irq !== 1) $fatal(1,"TX space IRQ missing");
        put(20,0); check_read(20,0);
        if (irq !== 0) $fatal(1,"TX IRQ not masked");
        $display("PASS SPI/AXI full duplex, FIFO wrap, backpressure and level IRQs");
        $finish;
    end
    initial #25000000 $fatal(1,"timeout");
endmodule
