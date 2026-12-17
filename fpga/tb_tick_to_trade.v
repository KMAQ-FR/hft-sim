// Self-checking testbench for tick_to_trade.v.  Run:  make -C fpga
`timescale 1ns/1ps

module tb_tick_to_trade;
    reg clk = 0;
    always #3.2 clk = ~clk;           // 156.25 MHz (10GbE user clock)

    reg         rst = 1;
    reg  [63:0] s_tdata = 0;
    reg         s_tvalid = 0, s_tlast = 0;
    reg         enable = 1;
    reg  [63:0] buy_below  = 64'd10002;
    reg  [63:0] sell_above = 64'd10008;
    reg  [31:0] max_qty    = 32'd200;
    wire        o_valid, o_side;
    wire [63:0] o_price;
    wire [31:0] o_qty, o_seq;

    tick_to_trade dut(.clk(clk), .rst(rst), .s_tdata(s_tdata), .s_tvalid(s_tvalid), .s_tlast(s_tlast),
                      .enable(enable), .buy_below(buy_below), .sell_above(sell_above), .max_qty(max_qty),
                      .o_valid(o_valid), .o_side(o_side), .o_price(o_price), .o_qty(o_qty), .o_seq(o_seq));

    integer errors = 0, cycle = 0, start_cycle = 0, fired = 0;
    reg exp_fire, exp_side;
    reg [63:0] exp_price;
    reg [31:0] exp_qty;
    always @(posedge clk) cycle <= cycle + 1;

    always @(posedge clk) if (o_valid) begin
        fired = 1;
        $display("  order: %s qty=%0d px=%0d seq=%0d  (%0d cycles = %0.1f ns after first beat)",
                 o_side ? "SELL" : "BUY ", o_qty, o_price, o_seq, cycle - start_cycle, (cycle - start_cycle) * 6.4);
        if (!exp_fire || o_side !== exp_side || o_price !== exp_price || o_qty !== exp_qty) begin
            $display("  ** MISMATCH");
            errors = errors + 1;
        end
    end

    // One packet = header (2 beats) + one MdMsg (2 beats)
    task send_packet(input [31:0] seq, input [7:0] typ, input [7:0] side, input [31:0] qty, input [63:0] price,
                     input fire, input eside, input [31:0] eqty);
        begin
            exp_fire = fire; exp_side = eside; exp_price = price; exp_qty = eqty; fired = 0;
            @(negedge clk); start_cycle = cycle;
            s_tvalid = 1;
            s_tdata = {16'd0, 8'd1, 8'd0, seq};               s_tlast = 0; @(negedge clk);   // seq, venue, count
            s_tdata = 64'd123456789;                           @(negedge clk);                 // send_ns
            s_tdata = {qty, 16'd0, side, typ};                 @(negedge clk);                 // type, side, qty
            s_tdata = price;                    s_tlast = 1;   @(negedge clk);                 // price
            s_tvalid = 0; s_tlast = 0;
            repeat (3) @(negedge clk);
            if (fire && !fired) begin $display("  ** expected an order, none fired"); errors = errors + 1; end
        end
    endtask

    initial begin
        $dumpfile("tick_to_trade.vcd");
        $dumpvars(0, tb_tick_to_trade);
        repeat (3) @(negedge clk); rst = 0;

        $display("1) ask 300 @ 10000 (<= buy_below 10002): expect BUY 200 (clipped by max_qty)");
        send_packet(1, "L", 1, 300, 10000, 1, 0, 200);
        $display("2) ask 300 @ 10005 (above threshold): expect nothing");
        send_packet(2, "L", 1, 300, 10005, 0, 0, 0);
        $display("3) bid 150 @ 10010 (>= sell_above 10008): expect SELL 150");
        send_packet(3, "L", 0, 150, 10010, 1, 1, 150);
        $display("4) trade print @ 9990: not a quote, expect nothing");
        send_packet(4, "T", 1, 500, 9990, 0, 0, 0);
        $display("5) ask level removed (qty 0) @ 9999: expect nothing");
        send_packet(5, "L", 1, 0, 9999, 0, 0, 0);
        $display("6) trading disabled by host, ask @ 9990: expect nothing");
        enable = 0;
        send_packet(6, "L", 1, 100, 9990, 0, 0, 0);

        if (errors == 0) $display("\nPASS: all FPGA tick-to-trade checks");
        else             $display("\nFAIL: %0d errors", errors);
        $finish;
    end
endmodule
