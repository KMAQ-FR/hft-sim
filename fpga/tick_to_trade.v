// tick_to_trade.v - hardware tick-to-trade trigger for the hft-sim market-data protocol.
//
// In production FPGA trading (e.g. on AMD/Xilinx Alveo or similar boards) the
// 10GbE MAC hands the decoded UDP payload to user logic as a 64-bit stream at 156.25 MHz.
// This module parses that stream *while it is still arriving* and fires an order on the
// cycle after the last byte it needs, without involving a CPU, an OS or PCIe.
//
// Wire format (see include/hft/protocol.hpp), little-endian, one 64-bit beat = 8 bytes:
//   beat 0  bytes  0..7   MdHeader.seq[31:0], venue, count, reserved
//   beat 1  bytes  8..15  MdHeader.send_ns
//   beat 2  bytes 16..23  MdMsg.type, side, reserved[15:0], qty[31:0]
//   beat 3  bytes 24..31  MdMsg.price[63:0]           <- decision made here
//
// Rule (thresholds are written by the host software over a control bus, e.g. AXI-Lite):
//   ask level ('L', side=1) appears at price <= buy_below  -> BUY  min(qty, max_qty) at that price
//   bid level ('L', side=0) appears at price >= sell_above -> SELL min(qty, max_qty) at that price
//
// Latency: order registered on the clock edge that ends beat 3 = 4 cycles from the first beat = 25.6 ns at
// 156.25 MHz (verified in tb_tick_to_trade.v). Compare ~1-10 us for a well-tuned software path.
// A full design would serialise o_* into an order-entry packet and push it straight back into the MAC.
`timescale 1ns/1ps

module tick_to_trade (
    input  wire        clk,
    input  wire        rst,
    // AXI-Stream style input (payload only; Ethernet/IP/UDP headers stripped upstream)
    input  wire [63:0] s_tdata,
    input  wire        s_tvalid,
    input  wire        s_tlast,
    // control registers from host
    input  wire        enable,
    input  wire [63:0] buy_below,
    input  wire [63:0] sell_above,
    input  wire [31:0] max_qty,
    // order trigger output
    output reg         o_valid,
    output reg         o_side,      // 0 = buy, 1 = sell
    output reg  [63:0] o_price,
    output reg  [31:0] o_qty,
    output reg  [31:0] o_seq        // sequence number of the triggering packet (audit)
);
    localparam [7:0] MSG_LEVEL = 8'h4C;   // 'L'

    reg [2:0]  beat;
    reg [31:0] seq;
    reg [7:0]  typ;
    reg [7:0]  side;
    reg [31:0] qty;

    wire [63:0] price   = s_tdata;                       // valid during beat 3
    wire [31:0] clipped = (qty > max_qty) ? max_qty : qty;
    wire is_level  = (typ == MSG_LEVEL) && (qty != 32'd0);
    wire buy_hit   = is_level && (side == 8'd1) && ($signed(price) <= $signed(buy_below));
    wire sell_hit  = is_level && (side == 8'd0) && ($signed(price) >= $signed(sell_above));

    always @(posedge clk) begin
        o_valid <= 1'b0;
        if (rst) begin
            beat <= 3'd0;
        end else if (s_tvalid) begin
            case (beat)
                3'd0: seq <= s_tdata[31:0];
                3'd2: begin
                    typ  <= s_tdata[7:0];
                    side <= s_tdata[15:8];
                    qty  <= s_tdata[63:32];
                end
                3'd3: if (enable && (buy_hit || sell_hit)) begin
                    o_valid <= 1'b1;
                    o_side  <= sell_hit;
                    o_price <= price;
                    o_qty   <= clipped;
                    o_seq   <= seq;
                end
                default: ;
            endcase
            beat <= s_tlast ? 3'd0 : ((beat == 3'd7) ? 3'd7 : beat + 3'd1);
        end
    end
endmodule
