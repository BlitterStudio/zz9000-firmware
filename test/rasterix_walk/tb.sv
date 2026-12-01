// Differential testbench: Rasterizer -> the real AttributeInterpolatorX (fixed-point interpolation plus
// perspective correction), the same coupling as RasterIXRenderCore, with random back-pressure.
//   +TRIS=file    descriptor lines (hex: bbStart bbEnd w0 w1 w2 w0x w1x w2x w0y w1y w2y)
//   +OUT=file     accepted interpolator output beats (every tpixel beat incl. the tlast flush beat, ALL outputs)
//   +RAW=file     per-clock Rasterizer outputs (only meaningful with +STALL=0)
//   +CLK=file     "index clocks" from start to drained pipeline
//   +STALL=0..3   0 none, 1 random 50 %, 2 bursts of 0..63 cycles, 3 ready 1 of 8 cycles
//   +STRIDE=n     run only triangles with index % n == 0 (attributes are seeded by the index)
// -DCAND adds the ENABLE_OUTSIDE_WALK_SHORTCUT parameter (-GSC=0/1); without it the file is the original.
`timescale 1ns/1ps
module tb;
`ifndef SC_DEFAULT
`define SC_DEFAULT 1
`endif
    parameter SC = `SC_DEFAULT;
    reg clk = 0, reset = 1;
    always #5 clk = ~clk;
    wire resetn = !reset;

    reg startRendering = 0;
    wire rasterizerRunning;
    reg [31:0] bbStart, bbEnd, w0, w1, w2, w0x, w1x, w2x, w0y, w1y, w2y;
    wire r_valid, r_last, r_pixel, r_ready;
    wire [10:0] r_bbx, r_bby, r_spx, r_spy;
    wire [18:0] r_index;
    wire [0:0] r_keep;
    wire [5:0] r_cmd;
    reg m_ready = 1;

`include "attr_decl.svh"

    Rasterizer #(.X_BIT_WIDTH(11), .Y_BIT_WIDTH(11), .INDEX_WIDTH(19), .LINE_MODE(0)
`ifdef CAND
        , .ENABLE_OUTSIDE_WALK_SHORTCUT(SC)
`endif
    ) dut (
        .clk(clk), .reset(reset), .rasterizerRunning(rasterizerRunning), .startRendering(startRendering),
        .yOffset(11'd0), .xResolution(11'd640), .yResolution(11'd480),
        .bbStart(bbStart), .bbEnd(bbEnd), .w0(w0), .w1(w1), .w2(w2),
        .w0IncX(w0x), .w1IncX(w1x), .w2IncX(w2x), .w0IncY(w0y), .w1IncY(w1y), .w2IncY(w2y),
        .m_rr_tvalid(r_valid), .m_rr_tready(r_ready), .m_rr_tlast(r_last), .m_rr_tpixel(r_pixel),
        .m_rr_tbbx(r_bbx), .m_rr_tbby(r_bby), .m_rr_tspx(r_spx), .m_rr_tspy(r_spy), .m_rr_tindex(r_index),
        .m_rr_tkeep(r_keep), .m_rr_tcmd(r_cmd));

    wire o_valid, o_pixel, o_last;
    wire [0:0] o_keep;
    wire [10:0] o_spx, o_spy;
    wire [18:0] o_index;
    wire [31:0] o_dw, o_dz, o_t0t, o_t0s, o_m0t, o_m0s, o_t1t, o_t1s, o_m1t, o_m1s;
    wire [7:0] o_ca, o_cb, o_cg, o_cr;

    AttributeInterpolatorX #(.INDEX_WIDTH(19), .SCREEN_POS_WIDTH(11), .ENABLE_LOD_CALC(1), .ENABLE_SECOND_TMU(1),
                             .SUB_PIXEL_WIDTH(8), .CALC_PRECISION(18)) ai (
        .aclk(clk), .resetn(resetn),
        .s_attrb_tready(r_ready), .s_attrb_tvalid(r_valid), .s_attrb_tlast(r_last), .s_attrb_tkeep(r_keep),
        .s_attrb_tspx(r_spx), .s_attrb_tspy(r_spy), .s_attrb_tindex(r_index), .s_attrb_tpixel(r_pixel),
        .s_attrb_tcmd(r_cmd),
`include "attr_conn.svh"
        .m_attrb_tready(m_ready), .m_attrb_tvalid(o_valid), .m_attrb_tpixel(o_pixel), .m_attrb_tlast(o_last),
        .m_attrb_tkeep(o_keep), .m_attrb_tspx(o_spx), .m_attrb_tspy(o_spy), .m_attrb_tindex(o_index),
        .m_attrb_tdepth_w(o_dw), .m_attrb_tdepth_z(o_dz),
        .m_attrb_ttexture0_t(o_t0t), .m_attrb_ttexture0_s(o_t0s), .m_attrb_tmipmap0_t(o_m0t), .m_attrb_tmipmap0_s(o_m0s),
        .m_attrb_ttexture1_t(o_t1t), .m_attrb_ttexture1_s(o_t1s), .m_attrb_tmipmap1_t(o_m1t), .m_attrb_tmipmap1_s(o_m1s),
        .m_attrb_tcolor_a(o_ca), .m_attrb_tcolor_b(o_cb), .m_attrb_tcolor_g(o_cg), .m_attrb_tcolor_r(o_cr));

    integer fin, fout, fraw, fclk, r, idx, guard, clocks, accepted, stall, stride, aseed, rseed, burst, lasts, lasts0, beats_total, beats_base;
    reg [1023:0] f_tris, f_out, f_raw, f_clk;

    task new_ready;
        begin
            case (stall)
            0: m_ready = 1;
            1: m_ready = $random(rseed) & 1;
            2: begin
                if (burst > 0) burst = burst - 1;
                else begin m_ready = !m_ready; burst = $random(rseed) & 63; end
            end
            default: m_ready = (($random(rseed) & 7) == 0);
            endcase
        end
    endtask

    // Every accepted interpolator output beat, all values.
    always @(posedge clk)
        if (!reset && o_valid && m_ready && (o_pixel || o_last)) begin
            $fwrite(fout, "%0d %0d %0d %0d %0d %0d %h %h %h %h %h %h %h %h %h %h %h %h %h %h\n",
                    o_last, o_keep, o_spx, o_spy, o_index, beats_total - beats_base, o_dw, o_dz, o_t0t, o_t0s, o_m0t, o_m0s,
                    o_t1t, o_t1s, o_m1t, o_m1s, o_ca, o_cb, o_cg, o_cr);
            beats_total = beats_total + 1;
            if (o_last) lasts = lasts + 1;
        end

    initial begin
        stall = 0; stride = 1; beats_total = 0; beats_base = 0; lasts = 0; lasts0 = 0; burst = 0; accepted = 0;
        if (!$value$plusargs("STALL=%d", stall)) stall = 0;
        if (!$value$plusargs("STRIDE=%d", stride)) stride = 1;
        if (!$value$plusargs("TRIS=%s", f_tris)) f_tris = "tris.txt";
        if (!$value$plusargs("OUT=%s", f_out)) f_out = "out.txt";
        if (!$value$plusargs("RAW=%s", f_raw)) f_raw = "raw.txt";
        if (!$value$plusargs("CLK=%s", f_clk)) f_clk = "clk.txt";
        fin = $fopen(f_tris, "r");
        fout = $fopen(f_out, "w");
        fraw = 0;
        if (stall == 0) fraw = $fopen(f_raw, "w");
        fclk = $fopen(f_clk, "w");
        repeat (4) @(posedge clk);
        #1 reset = 0;
        @(posedge clk); #1;
        idx = 0;
        while (!$feof(fin)) begin
            r = $fscanf(fin, "%h %h %h %h %h %h %h %h %h %h %h\n",
                        bbStart, bbEnd, w0, w1, w2, w0x, w1x, w2x, w0y, w1y, w2y);
            if (r == 11) begin
                if (idx % stride == 0) begin
                    aseed = idx * 7919 + 12345; rseed = idx * 104729 + 7; beats_base = beats_total; lasts0 = lasts;
`include "attr_rand.svh"
                    $fwrite(fout, "T %0d\n", idx);
                    if (fraw) $fwrite(fraw, "T %0d\n", idx);
                    clocks = 0;
                    startRendering = 1;
                    accepted = 0; guard = 0;
                    while (!accepted && guard < 4000000) begin
                        @(posedge clk); #1; clocks = clocks + 1; guard = guard + 1;
                        if (rasterizerRunning) accepted = 1;
                        if (accepted && fraw) $fwrite(fraw, "%0d %0d %0d %0d %0d %0d %0d\n", r_valid, r_last, r_pixel, r_spx, r_spy, r_cmd, r_keep);
                        new_ready;
                    end
                    startRendering = 0;
                    while (!r_last && guard < 4000000) begin
                        @(posedge clk); #1; clocks = clocks + 1; guard = guard + 1;
                        if (fraw) $fwrite(fraw, "%0d %0d %0d %0d %0d %0d %0d\n", r_valid, r_last, r_pixel, r_spx, r_spy, r_cmd, r_keep);
                        new_ready;
                    end
                    while ((lasts == lasts0 || rasterizerRunning) && guard < 4000000) begin
                        @(posedge clk); #1; clocks = clocks + 1; guard = guard + 1;
                        new_ready;
                    end
                    if (guard >= 4000000) begin
                        $display("TIMEOUT triangle %0d: accepted=%0d r_last=%0d lasts=%0d/%0d running=%0d ready=%0d o_valid=%0d beats=%0d",
                                 idx, accepted, r_last, lasts, lasts0, rasterizerRunning, m_ready, o_valid, beats_total - beats_base);
                        $fflush(fout); $finish;
                    end
                    $fwrite(fclk, "%0d %0d\n", idx, clocks);
                end
                idx = idx + 1;
            end
        end
        $fclose(fout); $fclose(fclk); if (fraw) $fclose(fraw);
        $display("done %0d triangles", idx);
        $finish;
    end
endmodule
