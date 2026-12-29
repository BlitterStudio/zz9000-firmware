`timescale 1ns / 1ps
// SPDX-License-Identifier: GPL-3.0-or-later
// Diagnostic only. Observe the receiver/formatter link without driving it.
module audio_capture_probe #(
    parameter integer BIN_TICKS = 100000
) (
    (* X_INTERFACE_INFO = "xilinx.com:signal:clock:1.0 clk CLK" *)
    (* X_INTERFACE_PARAMETER = "XIL_INTERFACENAME clk, FREQ_HZ 25000000, ASSOCIATED_RESET resetn" *)
    input wire clk,
    (* X_INTERFACE_INFO = "xilinx.com:signal:reset:1.0 resetn RST" *)
    (* X_INTERFACE_PARAMETER = "XIL_INTERFACENAME resetn, POLARITY ACTIVE_LOW" *)
    input wire resetn,
    input wire codec_bclk,
    input wire codec_reset_n,
    input wire [31:0] rx_data,
    input wire [2:0] rx_id,
    input wire rx_valid,
    input wire rx_ready,
    input wire rx_irq,
    input wire tx_irq,
    input wire [12:0] control,
    output wire [31:0] readback
);
    // BCLK (3.072 MHz) and the AX reset line are external to FCLK1.
    wire bclk, codec_up;
    xpm_cdc_single #(.DEST_SYNC_FF(3), .SRC_INPUT_REG(0)) sync_bclk (
        .src_clk(1'b0), .src_in(codec_bclk), .dest_clk(clk), .dest_out(bclk));
    xpm_cdc_single #(.DEST_SYNC_FF(3), .SRC_INPUT_REG(0)) sync_reset (
        .src_clk(1'b0), .src_in(codec_reset_n), .dest_clk(clk), .dest_out(codec_up));

    reg prev_bclk, prev_rx_irq, prev_tx_irq, have_left;
    wire fall = prev_bclk && !bclk;
    wire accepted = rx_valid && rx_ready;
    wire pair = accepted && have_left && rx_id == 1;
    wire bad_id = accepted && rx_id != {2'b00, have_left};
    always @(posedge clk) begin
        prev_bclk <= bclk;
        prev_rx_irq <= rx_irq;
        prev_tx_irq <= tx_irq;
        if (!resetn)
            have_left <= 0;
        else if (accepted)
            have_left <= rx_id == 0;
    end

    // 4 ms bins at 25 MHz, including the final clock of each bin.
    reg [16:0] tick;
    reg [13:0] edges;
    reg [7:0] pairs;
    reg [9:0] flags;
    wire [14:0] next_edges = {1'b0, edges} + fall;
    wire [8:0] next_pairs = {1'b0, pairs} + pair;
    wire [9:0] next_flags = flags | {
        tx_irq && !prev_tx_irq, next_edges[14] || next_pairs[8],
        rx_ready, rx_valid, accepted && |rx_data[27:12], !codec_up,
        bad_id, rx_valid && !rx_ready, rx_irq, rx_irq && !prev_rx_irq};
    wire freeze = control[12];
    wire commit_bin = tick == BIN_TICKS - 1;
    reg frozen;
    reg [10:0] head;
    reg [11:0] count;
    always @(posedge clk) begin
        if (!resetn || freeze || commit_bin) begin
            tick <= 0;
            edges <= 0;
            pairs <= 0;
            flags <= 0;
        end else begin
            tick <= tick + 1'b1;
            edges <= next_edges[13:0];
            pairs <= next_pairs[7:0];
            flags <= next_flags;
        end
        if (!resetn || (!freeze && frozen)) begin
            head <= 0;
            count <= 0;
        end else if (!freeze && commit_bin) begin
            head <= head + 1'b1;
            if (!count[11]) count <= count + 1'b1;
        end
    end

    // GPIO selector: freeze, status vs data, age in complete bins (0 newest).
    // Data reads are synchronous; never clear the RAM array on reset.
    (* ram_style = "block" *) reg [31:0] history [0:2047];
    wire [10:0] address = head - 1'b1 - control[10:0];
    reg [31:0] sample;
    always @(posedge clk) begin
        frozen <= resetn && freeze;
        if (resetn && !freeze && commit_bin)
            history[head] <= {next_flags, next_pairs[7:0], next_edges[13:0]};
        sample <= history[address];
    end
    assign readback = control[11] ? {16'h4158, frozen, 3'b000, count} : sample;
endmodule
