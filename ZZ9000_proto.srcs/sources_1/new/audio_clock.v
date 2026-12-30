`timescale 1ns / 1ps
/*
 * MNT ZZ9000 Amiga Graphics and Coprocessor Card Firmware
 *
 * ZZ9000AX: 64-clock ADAU1701 I2S to 32-clock Xilinx I2S.
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
module audio_clock(
    input wire bclk_in,
    (* X_INTERFACE_INFO = "xilinx.com:signal:clock:1.0 fclk_in CLK" *)
    (* X_INTERFACE_PARAMETER = "XIL_INTERFACENAME fclk_in, FREQ_HZ 100000000, ASSOCIATED_RESET resetn" *)
    input wire fclk_in,
    input wire lrclk_in,
    input wire resetn,
    input wire sdata_in,
    (* X_INTERFACE_INFO = "xilinx.com:signal:clock:1.0 bclk_out CLK" *)
    (* X_INTERFACE_PARAMETER = "XIL_INTERFACENAME bclk_out, FREQ_HZ 1536000" *)
    output wire bclk_out,
    (* X_INTERFACE_INFO = "xilinx.com:signal:clock:1.0 mclk_out CLK" *)
    (* X_INTERFACE_PARAMETER = "XIL_INTERFACENAME mclk_out, FREQ_HZ 12288000, ASSOCIATED_RESET mreset_out" *)
    output wire mclk_out,
    (* X_INTERFACE_INFO = "xilinx.com:signal:reset:1.0 mreset_out RST" *)
    (* X_INTERFACE_PARAMETER = "XIL_INTERFACENAME mreset_out, POLARITY ACTIVE_HIGH" *)
    output wire mreset_out,
    output wire tx_lrclk_out,
    output wire rx_lrclk_out,
    output reg rx_sdata_out
    );

    /* The formatter divides by 256. Issue exactly four master cycles per
     * codec bit, never extrapolate from the PS oscillator. At 100 MHz the
     * next falling edge arrives 32 or 33 ticks later. The extra tick goes
     * into the last low pulse. Finish even the last burst on clock loss.
     * Ignore faster edges during codec setup rather than shortening pulses. */
    (* ASYNC_REG = "TRUE" *) reg [2:0] bclk_sync = 3'b000;
    reg [4:0] tick = 31;
    reg master = 0;
    always @(posedge fclk_in) begin
        bclk_sync <= {bclk_sync[1:0], bclk_in};
        if (tick != 31) begin
            tick <= tick + 1'b1;
            if (tick[1:0] == 3)
                master <= ~master;
        end else if (resetn && bclk_sync[2:1] == 2'b10) begin
            tick <= 0;
            master <= 1;
        end
    end
    BUFG master_buf (.I(master), .O(mclk_out));

    /* The codec may be silent throughout PS reset. The Xilinx receiver
     * needs reset sampled on actual master edges. Release once per boot,
     * not on a codec restart while the DMA rings are live. */
    (* ASYNC_REG = "TRUE" *) reg [15:0] master_reset = 16'hffff;
    always @(posedge mclk_out or negedge resetn)
        if (!resetn)
            master_reset <= 16'hffff;
        else
            master_reset <= {master_reset[14:0], 1'b0};
    assign mreset_out = master_reset[15];

    /* Discard partial frames after a clock interruption. Hold reset until
     * two complete falling edges have crossed the reset synchronizer. */
    reg [6:0] idle = 127;
    always @(posedge fclk_in) begin
        if (!resetn)
            idle <= 127;
        else if (bclk_sync[2:1] == 2'b10)
            idle <= 0;
        else if (idle != 127)
            idle <= idle + 1'b1;
    end
    wire running = !idle[6];
    (* ASYNC_REG = "TRUE" *) reg [1:0] reset_sync = 0;
    always @(negedge bclk_in or negedge running)
        if (!running)
            reset_sync <= 0;
        else
            reset_sync <= {reset_sync[0], 1'b1};

    /* tSODM is up to 40 ns. Sample both inputs midway through the bit. */
    (* IOB = "TRUE" *) reg sampled_ws, sampled_data;
    always @(posedge bclk_in) begin
        sampled_ws <= lrclk_in;
        sampled_data <= sdata_in;
    end

    reg previous_ws, left_valid, have_left_edge;
    reg [5:0] width;
    reg [31:0] capture, samples;
    wire boundary = previous_ws != sampled_ws;
    wire complete = boundary && !sampled_ws && left_valid && width == 32;

    /* F1 sees the WS transition launched on F0. After two full frames,
     * predict F0 instead of delaying playback by a bit. A bad frame mutes
     * the corresponding capture pair but cannot steer the divider. */
    reg [5:0] phase;
    reg candidate, locked, missed;
    reg serial_clk = 1, serial_ws = 1;
    reg [31:0] transmit;
    assign bclk_out = serial_clk;
    assign tx_lrclk_out = serial_ws;
    assign rx_lrclk_out = serial_ws;

    always @(negedge bclk_in) begin
        if (!reset_sync[1]) begin
            previous_ws <= 1;
            width <= 0;
            left_valid <= 0;
            have_left_edge <= 0;
            candidate <= 0;
            locked <= 0;
            missed <= 0;
            phase <= 0;
            serial_clk <= 1;
            serial_ws <= 1;
            rx_sdata_out <= 0;
            transmit <= 0;
            samples <= 0;
        end else begin
            previous_ws <= sampled_ws;
            if (boundary) begin
                width <= 1;
                if (sampled_ws)
                    left_valid <= have_left_edge && width == 32;
                else
                    have_left_edge <= 1;
            end else if (width < 33) begin
                // The WS transition bit precedes the MSB; skip slot padding.
                if (width >= 1 && width <= 16)
                    capture <= {capture[30:0], sampled_data};
                width <= width + 1'b1;
            end

            if (!locked) begin
                serial_clk <= 1;
                serial_ws <= 1;
                rx_sdata_out <= 0;
                transmit <= 0;
                if (boundary && !sampled_ws) begin
                    candidate <= complete;
                    if (candidate && complete) begin
                        locked <= 1;
                        missed <= 0;
                        phase <= 2;
                        samples <= capture;
                    end
                end
            end else begin
                phase <= phase + 1'b1;
                if (phase == 1) begin
                    samples <= complete ? capture : 0;
                    missed <= !complete;
                    if (missed && !complete) begin
                        locked <= 0;
                        candidate <= 0;
                    end
                end
                serial_clk <= phase[0];
                if (!phase[0]) begin
                    // At each WS change send the previous word's LSB.
                    if (phase == 0 || phase == 32)
                        serial_ws <= phase[5];
                    rx_sdata_out <= transmit[31];
                    transmit <= phase == 0 ? samples : {transmit[30:0], 1'b0};
                end
            end
        end
    end
endmodule
