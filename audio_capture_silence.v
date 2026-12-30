`timescale 1ns / 1ps
// SPDX-License-Identifier: GPL-3.0-or-later
// ZZ9000AX capture only. The receiver and S2MM share the independent 25 MHz
// clock. Never synthesize serial clocks: they also drive the playback path.
module audio_capture_silence (
    (* X_INTERFACE_INFO = "xilinx.com:signal:clock:1.0 clk CLK" *)
    (* X_INTERFACE_PARAMETER = "XIL_INTERFACENAME clk, FREQ_HZ 25000000, ASSOCIATED_RESET resetn" *)
    input wire clk,
    (* X_INTERFACE_INFO = "xilinx.com:signal:reset:1.0 resetn RST" *)
    (* X_INTERFACE_PARAMETER = "XIL_INTERFACENAME resetn, POLARITY ACTIVE_LOW" *)
    input wire resetn,
    input wire codec_bclk,
    input wire [31:0] rx_data,
    input wire [2:0] rx_id,
    input wire rx_valid,
    output wire rx_ready,
    output wire [31:0] out_data,
    output wire [7:0] out_id,
    output reg out_valid,
    input wire out_ready
);
    // Normal falling edges are 8 or 9 ticks apart. A stream stall alone
    // must not switch clock sources or discard a partial input frame.
    wire bclk;
    xpm_cdc_single #(.DEST_SYNC_FF(3), .SRC_INPUT_REG(0)) sync_bclk (
        .src_clk(1'b0), .src_in(codec_bclk), .dest_clk(clk), .dest_out(bclk));
    reg prev_bclk;
    reg [5:0] idle;
    wire stopped = idle[5];
    wire bclk_fall = prev_bclk && !bclk;
    always @(posedge clk) begin
        prev_bclk <= bclk;
        if (!resetn)
            idle <= 32;
        else if (bclk_fall)
            idle <= 0;
        else if (!stopped)
            idle <= idle + 1'b1;
    end

    // Commit both words before offering either to the formatter. A left
    // word from before the interruption cannot pair with a returning right.
    reg [27:0] left_word, right_word;
    reg have_left, armed, filling;
    // The receiver stays out of reset. Across a stopped serial clock it
    // can finish a queued pair and a partial word (three stale samples in
    // the 64-position sweep). Drain two whole pairs before going live.
    // Count handshakes, not elapsed time: relock and READY can both lag.
    reg [1:0] drain;
    wire guarding = drain != 0;
    assign rx_ready = resetn && !stopped && (guarding || !out_valid);
    wire take = rx_valid && rx_ready;
    wire complete = take && have_left && rx_id == 1;
    wire pair = complete && !guarding;
    always @(posedge clk) begin
        if (!resetn)
            drain <= 0;
        else if (idle == 31 && !bclk_fall)
            drain <= 2;
        else if (complete && guarding)
            drain <= drain - 1'b1;
    end
    always @(posedge clk) begin
        if (!resetn || stopped)
            have_left <= 0;
        else if (take)
            have_left <= rx_id == 0;
        // Draining may overlap an outstanding formatter beat. Never
        // overwrite its payload while READY is low.
        if (take && !guarding && rx_id == 0)
            left_word <= rx_data[31:4];
        if (pair)
            right_word <= rx_data[31:4];

        if (!resetn) begin
            armed <= 0;
            filling <= 0;
        end else if (pair) begin
            armed <= 1;
            filling <= 0;
        end else if (stopped && armed)
            filling <= 1;
    end

    // 48 kHz / 25 MHz = 6 / 3125. Re-anchor on every live pair so the
    // codec sets the normal rate. Wait at the first deadline if the clock
    // is still running. In holdover, skip missed ticks rather than burst
    // after downstream backpressure. Keep filling through receiver relock.
    reg [11:0] phase;
    wire due = phase >= 3125 - 6;
    wire fill_tick = due && (filling || (armed && stopped));
    always @(posedge clk) begin
        if (!resetn || pair)
            phase <= 0;
        else if (fill_tick)
            phase <= phase - (3125 - 6);
        else if (!due)
            phase <= phase + 6;
    end

    // The formatter waits for VALID before raising READY. Keep the payload,
    // channel and AES3 preamble stable until that channel is accepted.
    reg silent, right;
    reg [7:0] block_frame;
    wire [3:0] preamble = right ? 4'd3 : (block_frame == 0 ? 4'd1 : 4'd2);
    wire [27:0] payload = right ? right_word : left_word;
    assign out_data = {silent ? 28'd0 : payload, preamble};
    assign out_id = {7'b0, right};
    always @(posedge clk) begin
        if (!resetn) begin
            out_valid <= 0;
            right <= 0;
            block_frame <= 0;
        end else if (out_valid) begin
            if (out_ready) begin
                right <= !right;
                if (right) begin
                    out_valid <= 0;
                    block_frame <= block_frame == 191 ? 0 : block_frame + 1'b1;
                end
            end
        end else if (pair || fill_tick) begin
            out_valid <= 1;
            silent <= !pair;
        end
    end
endmodule
