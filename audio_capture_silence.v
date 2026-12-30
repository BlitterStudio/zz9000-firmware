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
    reg [27:0] left_word;
    reg have_left, armed, filling;
    reg [55:0] pending_data;
    reg pending;
    wire [55:0] incoming = {left_word, rx_data[31:4]};

    // 48 kHz / 25 MHz = 6 / 3125. The first clean pair takes the next
    // silence slot. Save its arrival phase and give later pairs the same
    // delay, so the codec still sets the rate (including clock drift).
    localparam [11:0] DEADLINE = 3125 - 6;
    reg [11:0] phase, live_phase;
    wire due = phase >= DEADLINE;
    wire [11:0] arrival = filling ? phase : live_phase;
    wire send_pending = pending && due && !out_valid;

    // The receiver stays out of reset. Across a stopped serial clock it
    // can finish a queued pair and a partial word (three stale samples in
    // the 64-position sweep). Drain two whole pairs before going live.
    // Count handshakes, not elapsed time: relock and READY can both lag.
    reg [1:0] drain;
    wire guarding = drain != 0;
    // A delay can span nearly a frame. Accept the next left while the
    // previous pair waits, and allow replacement on the dispatch clock.
    assign rx_ready = resetn && !stopped &&
                      (guarding || !pending || !have_left || send_pending);
    wire take = rx_valid && rx_ready;
    wire complete = take && have_left && rx_id == 1;
    wire pair = complete && !guarding;
    wire direct = pair && !pending && !out_valid && arrival >= DEADLINE;
    wire fill_tick = due && !pending && (filling || (armed && stopped));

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
        if (take && !guarding && rx_id == 0)
            left_word <= rx_data[31:4];
        if (!resetn)
            pending <= 0;
        else if (pair) begin
            pending <= !direct;
            pending_data <= incoming;
        end else if (send_pending)
            pending <= 0;

        if (!resetn) begin
            armed <= 0;
            filling <= 0;
        end else if (pair) begin
            armed <= 1;
            filling <= 0;
        end else if (stopped && armed)
            filling <= 1;
    end

    // No added delay before the first loss. Saturate at the deadline
    // while a live pair waits for READY. Skip missed silence slots.
    always @(posedge clk) begin
        if (!resetn)
            live_phase <= DEADLINE;
        else if (pair && filling)
            live_phase <= phase;

        if (!resetn || direct)
            phase <= 0;
        else if (pair)
            phase <= arrival >= DEADLINE ? arrival : arrival + 6;
        else if (send_pending)
            phase <= 0;
        else if (fill_tick)
            phase <= phase - DEADLINE;
        else if (!due)
            phase <= phase + 6;
    end

    // The formatter waits for VALID before raising READY. Keep the payload,
    // channel and AES3 preamble stable until that channel is accepted.
    reg silent, right;
    reg [7:0] block_frame;
    wire [3:0] preamble = right ? 4'd3 : (block_frame == 0 ? 4'd1 : 4'd2);
    reg [55:0] out_pair;
    wire [27:0] payload = right ? out_pair[27:0] : out_pair[55:28];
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
        end else if (direct || send_pending || fill_tick) begin
            out_valid <= 1;
            silent <= !(direct || send_pending);
            out_pair <= send_pending ? pending_data : incoming;
        end
    end
endmodule
