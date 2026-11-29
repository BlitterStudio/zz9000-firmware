`timescale 1ns / 1ps
/*
 * Functional testbench for video_formatter.v
 *
 * Models the axi_vdma MM2S stream (64-bit beats, tkeep, tuser frame start,
 * tlast per line), programs the formatter control ops the same way the
 * firmware does, captures dvi_rgb during active video and compares every
 * pixel of a settled frame against the expected framebuffer contents.
 *
 * Plusargs:
 *   +CMODE=<0|1|2|3|4> colormode (8/16/32/15 bit, 4 = RGB 4-4-4-4), default 2
 *   +FBPATTERN=<0|1>   16-bit modes: fixed 68k UWORD test colours instead of
 *                      the ascending byte pattern; with CMODE=4 the expected
 *                      pixels come from a literal table, not from the
 *                      unpack expression, default 0
 *   +OVERLAY=<0|1>     0 skips the full-frame overlay phases (the Verilator
 *                      flow has no model of the overlay line buffer), default 1
 *   +SCALEX=<0|1>      horizontal doubling, default 0
 *   +SCALEY=<0|1|2>    vertical scale shift (x1/x2/x4), default 0
 *   +INTERLACE=<0|1>   mark woven interlaced input; scaling still applies
 *   +SOURCE_ROWS=<rows> arbitrary vertical source height, default 0/off
 *   +WIDTH=<pixels>    displayed width, default 64
 *   +STREAM_GAP_EVERY=<beats>  insert a VDMA delivery pause at this cadence
 *   +STREAM_GAP_CYCLES=<clocks> length of each delivery pause
 *
 * Compile with -d MASTER_DUT to run against the pre-branch 32-bit formatter
 * (reference model validation).
 *
 * Copyright (C) 2026, Dimitris Panokostas <midwan@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

module video_formatter_tb;

localparam DEFAULT_LINES = 8;
localparam MAXH = 1080;
localparam MAXW = 1920;

localparam OP_COLORMODE = 1;
localparam OP_DIMENSIONS = 2;
localparam OP_PALETTE = 3;
localparam OP_SCALE = 4;
localparam OP_MAX = 6;
localparam OP_HS = 7;
localparam OP_VS = 8;
localparam OP_DPMS = 21;
localparam OP_SPRITEXY = 13;
localparam OP_OVERLAY_CTRL = 22;
localparam OP_OVERLAY_POS = 23;
localparam OP_OVERLAY_SIZE = 24;
localparam OP_OVERLAY_KEY = 25;
localparam OP_OVERLAY_SOURCE_SIZE = 26;
localparam OP_OVERLAY_FRAME = 27;
localparam OP_VIEWPORT_POS = 28;
localparam OP_VIEWPORT_SIZE_COMMIT = 29;
localparam OP_GAMMA = 34;

// config (from plusargs)
integer cfg_cmode;
integer cfg_pattern;
integer cfg_overlay;
integer cfg_scalex;
integer cfg_scaley;
integer cfg_interlace;
integer cfg_width;
integer cfg_stream_gap_every;
integer cfg_stream_gap_cycles;
integer cfg_gamma;
integer cfg_viewport;
integer cfg_scanline;
integer cfg_source_rows;
integer cfg_letterbox_h;
integer canvas_width;
integer canvas_height;
integer content_height;
integer viewport_x;
integer viewport_y;
integer v_max;
integer vs_start;
integer vs_end;
integer words_per_line;
integer beats_per_line;
integer src_pixels;
integer src_lines;
integer h_max;
integer scale_y_factor;

// clocks
reg aclk = 0;
reg dvi_clk = 0;
reg dvi_ena = 0;
always #5 aclk = ~aclk;               // 100 MHz
always #3.4 dvi_clk = dvi_ena ? ~dvi_clk : 1'b0; // ~147 MHz

// dut i/o
reg [63:0] tdata = 0;
reg [7:0] tkeep = 0;
reg tlast = 0;
reg [0:0] tuser = 0;
reg tvalid = 0;
wire tready;
reg aresetn = 0;
wire dvi_hsync, dvi_vsync, dvi_active_video;
wire [31:0] dvi_rgb;
reg [31:0] control_data = 0;
reg [7:0] control_op = 0;
wire [1:0] control_vblank;
reg [31:0] overlay_tdata = 0;
reg [3:0] overlay_tkeep = 4'hf;
reg overlay_tlast = 0;
reg overlay_tuser = 0;
reg overlay_tvalid = 0;
wire overlay_tready;

`ifdef MASTER_DUT
video_formatter uut (
  .m_axis_vid_tdata(tdata[31:0]),
`else
video_formatter uut (
  .m_axis_vid_tdata(tdata),
  .m_axis_vid_tkeep(tkeep),
  .overlay_axis_tdata(overlay_tdata),
  .overlay_axis_tkeep(overlay_tkeep),
  .overlay_axis_tlast(overlay_tlast),
  .overlay_axis_tready(overlay_tready),
  .overlay_axis_tvalid(overlay_tvalid),
  .overlay_axis_tuser(overlay_tuser),
  .capture_anchor_toggle(1'b0),
`endif
  .m_axis_vid_tlast(tlast),
  .m_axis_vid_tready(tready),
  .m_axis_vid_tuser(tuser),
  .m_axis_vid_tvalid(tvalid),
  .m_axis_vid_aclk(aclk),
  .aresetn(aresetn),
  .dvi_clk(dvi_clk),
  .dvi_hsync(dvi_hsync),
  .dvi_vsync(dvi_vsync),
  .dvi_active_video(dvi_active_video),
  .dvi_rgb(dvi_rgb),
  .control_data(control_data),
  .control_op(control_op),
  .control_interlace(cfg_interlace[0]),
  .control_vblank(control_vblank),
  .scanline_intensity(8'd0),
  .scanline_width(cfg_scanline ? 2'b01 : 2'b00),
  .scanline_parity(1'b0),
  .scanline_intensity2(8'd0)
);

// zero the DUT registers that hardware clears via GSR but plain RTL sim
// leaves at X (they would poison the state machines forever)
initial begin
  uut.counter_x = 0;
  uut.counter_y = 0;
  uut.counter_scanout = 0;
  uut.need_line_fetch = 0;
  uut.need_line_fetch_reg = 0;
  uut.need_line_fetch_reg2 = 0;
  uut.last_line_fetch = 0;
  uut.need_frame_sync = 0;
  uut.need_frame_sync_reg = 0;
  uut.vsync_request = 0;
  uut.sprite_x = 2000;
  uut.sprite_y = 2000;
  uut.vga_sprite_x = 2000;
  uut.vga_sprite_y = 2000;
  uut.vga_sprite_x2 = 2032;
  uut.vga_sprite_y2 = 2048;
  uut.sprite_px = 0;
  uut.sprite_py = 0;
  uut.sprite_on = 0;
  uut.dvi_active_video = 0;
end

`ifndef MASTER_DUT
/* Three-line, nine-pixel black overlay.  Five 4-byte macropixels are sent per
 * line so the final (unused) luma exercises odd destination widths. */
reg overlay_stream_en = 0;
integer overlay_stream_width = 9;
integer overlay_frame_width;
integer ol, ow;
integer overlay_stream_generation = 1;
integer overlay_pattern_mode = 0;

function [7:0] overlay_luma(input integer line);
  overlay_luma = 8'd16 + line * 8'd64;
endfunction

function [31:0] expected_overlay(input integer line);
  reg [7:0] gray;
  begin
    gray = (298 * (overlay_luma(line) - 16) + 128) >> 8;
    expected_overlay = {8'h00, gray, gray, gray};
  end
endfunction

function [7:0] overlay_pattern_luma(input integer line,
                                    input integer pixel);
  overlay_pattern_luma = 8'd24 + line * 8'd48 + pixel * 8'd4;
endfunction

function [7:0] overlay_pattern_u(input integer line, input integer word);
  overlay_pattern_u = 8'd40 + line * 8'd50 + word * 8'd30;
endfunction

function [7:0] overlay_pattern_v(input integer line, input integer word);
  overlay_pattern_v = 8'd200 - line * 8'd40 - word * 8'd20;
endfunction

function integer ovl_ref_y(input integer line, input integer pixel);
  ovl_ref_y = overlay_pattern_luma(line, pixel);
endfunction

function integer ovl_ref_u(input integer line, input integer word);
  ovl_ref_u = overlay_pattern_u(line, word);
endfunction

function integer ovl_ref_v(input integer line, input integer word);
  ovl_ref_v = overlay_pattern_v(line, word);
endfunction

`include "overlay_bilinear_ref.vh"

/* Model the firmware's vblank handoff on a park-mode VDMA: frames repeat
 * back to back; the vblank interrupt resets MM2S wherever it is in the
 * frame (the fetcher stops reading after the last displayed row), restarts
 * the frame, then commits the next generation. */
reg overlay_vblank_seen = 0;
reg overlay_commit_pending = 0;
reg overlay_frame_aborted;
always @(posedge control_vblank[1])
  overlay_vblank_seen = 1;

initial begin : overlay_vdma
  wait (overlay_stream_en);
  forever begin
    overlay_frame_width = overlay_stream_width;
    overlay_frame_aborted = 0;
    for (ol = 0; ol < 3 && !overlay_frame_aborted; ol = ol + 1) begin
      for (ow = 0; ow < (overlay_frame_width + 1) / 2 &&
                   !overlay_frame_aborted; ow = ow + 1) begin
        @(negedge aclk);
        if (overlay_pattern_mode)
          overlay_tdata <= {
            overlay_pattern_v(ol, ow), overlay_pattern_luma(ol, 2 * ow + 1),
            overlay_pattern_u(ol, ow), overlay_pattern_luma(ol, 2 * ow)};
        else
          overlay_tdata <= {8'd128, overlay_luma(ol),
                            8'd128, overlay_luma(ol)};
        overlay_tuser <= (ol == 0 && ow == 0);
        overlay_tlast <= (ow == (overlay_frame_width + 1) / 2 - 1);
        overlay_tvalid <= 1;
        /* tready may depend on tuser: sample it after this beat settles. */
        #1;
        while (overlay_tready !== 1'b1 && !overlay_vblank_seen) begin
          @(negedge aclk); #1;
        end
        if (overlay_vblank_seen)
          overlay_frame_aborted = 1;
        else
          @(posedge aclk);
      end
    end
    @(negedge aclk);
    overlay_tvalid <= 0;
    overlay_tuser <= 0;
    overlay_tlast <= 0;
    if (overlay_frame_aborted) begin
      overlay_vblank_seen = 0;
      overlay_stream_generation = overlay_stream_generation + 1;
      overlay_commit_pending = 1;
    end
  end
end

/* The generation commit follows the restart, as in overlay_hw_set_buffer. */
initial begin : overlay_commit
  forever begin
    wait (overlay_commit_pending === 1'b1);
    overlay_commit_pending = 0;
    repeat (40) @(negedge aclk);
    op(OP_OVERLAY_FRAME, overlay_stream_generation);
  end
end
`endif

// 68k UWORD test colours, in the order they are stored (big endian). The
// expected CMODE=4 pixels are written out literally so the byte order and
// the replication are checked independently of the unpack expression:
// RRRRGGGGBBBBxxxx, every nibble n becomes the byte {n, n}, bits 3-0 unused.
function [15:0] pat_uword(input integer i);
  case (i & 7)
    0: pat_uword = 16'hF000; // red
    1: pat_uword = 16'h0F00; // green
    2: pat_uword = 16'h00F0; // blue
    3: pat_uword = 16'h000F; // only the unused nibble: black
    4: pat_uword = 16'h8000; // half red: 0x88, not 0x80
    5: pat_uword = 16'hFFFF; // white
    6: pat_uword = 16'h1234;
    default: pat_uword = 16'hABCD;
  endcase
endfunction

function [23:0] pat_rgb4444(input integer i);
  case (i & 7)
    0: pat_rgb4444 = 24'hFF0000;
    1: pat_rgb4444 = 24'h00FF00;
    2: pat_rgb4444 = 24'h0000FF;
    3: pat_rgb4444 = 24'h000000;
    4: pat_rgb4444 = 24'h880000;
    5: pat_rgb4444 = 24'hFFFFFF;
    6: pat_rgb4444 = 24'h112233;
    default: pat_rgb4444 = 24'hAABBCC;
  endcase
endfunction

// framebuffer content generator: word w of line l, byte lanes ascend so
// every neighbouring byte and word differs
function [31:0] fb_word(input integer l, input integer w);
  reg [7:0] base;
  reg [15:0] u0, u1;
  begin
    base = (l * 137 + w * 4) & 8'hFF;
    u0 = pat_uword(l * 3 + 2 * w);
    u1 = pat_uword(l * 3 + 2 * w + 1);
    if (cfg_pattern != 0 && cfg_cmode != 0 && cfg_cmode != 2)
      // two big-endian UWORDs in memory byte order: first pixel in byte 0
      fb_word = {u1[7:0], u1[15:8], u0[7:0], u0[15:8]};
    else
      fb_word = {base + 8'd3, base + 8'd2, base + 8'd1, base};
  end
endfunction

function [23:0] pal24(input [7:0] i);
  pal24 = {i, i ^ 8'hA5, ~i};
endfunction

// expected dvi_rgb for displayed pixel x of active row showing line l
function [31:0] expected_pix(input integer l, input integer x);
  integer xs;
  reg [31:0] w;
  reg [15:0] p16;
  reg [7:0] b;
  begin
    xs = x >> cfg_scalex;
    case (cfg_cmode)
      0: begin // 8 bit
        w = fb_word(l, xs >> 2);
        case (xs & 3)
          0: b = w[7:0];
          1: b = w[15:8];
          2: b = w[23:16];
          3: b = w[31:24];
        endcase
        expected_pix = {8'h00, pal24(b)};
      end
      1: begin // 16 bit 565
        w = fb_word(l, xs >> 1);
        p16 = (xs & 1) ? {w[23:16], w[31:24]} : {w[7:0], w[15:8]};
        expected_pix = {8'h00,
                        {p16[15:11], p16[15:13]},  // blue
                        {p16[10:5],  p16[10:9]},   // green
                        {p16[4:0],   p16[4:2]}};   // red
      end
      3: begin // 15 bit 555
        w = fb_word(l, xs >> 1);
        p16 = (xs & 1) ? {w[23:16], w[31:24]} : {w[7:0], w[15:8]};
        expected_pix = {8'h00,
                        {p16[14:10], p16[14:12]},
                        {p16[9:5],   p16[9:7]},
                        {p16[4:0],   p16[4:2]}};
      end
      4: begin // 16 bit 4444, big endian UWORD, bits 3-0 ignored
        w = fb_word(l, xs >> 1);
        p16 = (xs & 1) ? {w[23:16], w[31:24]} : {w[7:0], w[15:8]};
        if (cfg_pattern != 0)
          expected_pix = {8'h00, pat_rgb4444(l * 3 + xs)};
        else
          expected_pix = {8'h00,
                          {p16[15:12], p16[15:12]},  // red
                          {p16[11:8],  p16[11:8]},   // green
                          {p16[7:4],   p16[7:4]}};   // blue
      end
      default: // 32 bit
        expected_pix = fb_word(l, xs);
    endcase
  end
endfunction

function integer expected_source_line(input integer output_line);
  begin
    expected_source_line = cfg_source_rows > 0
      ? (output_line * cfg_source_rows) / content_height
      : output_line >> cfg_scaley;
  end
endfunction

// expected dvi_rgb after the channel-distinct gamma test table
// (R = 255 - in, G = in, B = in ^ 8'h55); catches swapped or shared
// per-channel tables as well as wrong index wiring. Bits 31:24 bypass
// the tables (32-bit framebuffers keep a payload byte there).
function [31:0] expected_gamma_pix(input [31:0] rgb);
  expected_gamma_pix = {rgb[31:24], ~rgb[23:16], rgb[15:8], rgb[7:0] ^ 8'h55};
endfunction

// control op helper
task op(input [7:0] o, input [31:0] d);
  begin
    @(negedge aclk);
    control_op <= o;
    control_data <= d;
    @(negedge aclk);
    @(negedge aclk);
    control_op <= 0;
    @(negedge aclk);
  end
endtask

// vdma stream model
reg stream_en = 0;
integer sl, sb, sw0, sw1;
integer stream_beats_sent;
integer stream_gap_cycle;
reg s_last;
reg hs_done;
initial begin : vdma
  wait (stream_en);
  forever begin
    for (sl = 0; sl < src_lines; sl = sl + 1) begin
      for (sb = 0; sb < beats_per_line; sb = sb + 1) begin
        sw0 = 2 * sb;
        sw1 = 2 * sb + 1;
        s_last = (sb == beats_per_line - 1);
        @(negedge aclk);
`ifdef MASTER_DUT
        tdata <= {32'hDEADBEEF, fb_word(sl, sb)};
        tkeep <= 8'h0F;
        tuser <= (sl == 0 && sb == 0);
        tlast <= (sb == words_per_line - 1);
`else
        tdata <= {(sw1 < words_per_line) ? fb_word(sl, sw1) : 32'hDEADBEEF,
                  fb_word(sl, sw0)};
        tkeep <= (s_last && (words_per_line & 1)) ? 8'h0F : 8'hFF;
        tuser <= (sl == 0 && sb == 0);
        tlast <= s_last;
`endif
        tvalid <= 1;
        hs_done = 0;
        while (!hs_done) begin
          @(posedge aclk);
          if (tready === 1'b1)
            hs_done = 1;
        end

        stream_beats_sent = stream_beats_sent + 1;
        if (cfg_stream_gap_every > 0 && cfg_stream_gap_cycles > 0 &&
            (stream_beats_sent % cfg_stream_gap_every) == 0) begin
          tvalid <= 0;
          for (stream_gap_cycle = 0;
               stream_gap_cycle < cfg_stream_gap_cycles;
               stream_gap_cycle = stream_gap_cycle + 1)
            @(posedge aclk);
        end
      end
    end
  end
end

// Normalize the formatter's vertical active-window offset while capturing.
// Source lines repeat by the configured scale factor for both progressive and
// woven-interlaced input. Full-width interlace supplies 512 woven rows, then
// uses x2 so the flickerfixer presents a stable 1024-line progressive frame.
reg [31:0] cap [0:MAXH*MAXW-1];
reg [11:0] xcnt = 0;
integer row;
always @(posedge dvi_clk) begin
  if (dvi_active_video === 1'b1) begin
    row = uut.counter_y - scale_y_factor;
    if (row >= 0 && row < canvas_height && xcnt < MAXW)
      cap[row * MAXW + xcnt] <= dvi_rgb;
    xcnt <= xcnt + 1;
  end else
    xcnt <= 0;
end

// frame counter (ticks once per frame at vsync start)
integer frames = 0;
always @(posedge dvi_clk)
  if (uut.counter_y == vs_start && uut.counter_x == 0)
    frames = frames + 1;

integer i, x, mism, shown, overlay_start_frame, expected_row;

`ifndef MASTER_DUT
/* Gamma LUT timing witness: timestamps the DE rise/fall and HSYNC assert
 * edges of one display line with an absolute pixel-clock counter. The
 * three intervals (DE width, DE fall -> HSYNC assert, HSYNC assert -> next
 * DE rise) must be identical before and after a LUT load: the gamma stage
 * adds one pipeline register to RGB, HSYNC, VSYNC and DE alike, and any
 * skew would show up here. */
integer gamma_clock = 0;
integer gamma_t_de_rise1, gamma_t_de_fall, gamma_t_hs, gamma_t_de_rise2;
integer gamma_ref_de_width = -1;
integer gamma_ref_de_fall_to_hs = -1;
integer gamma_ref_hs_to_de = -1;
reg gamma_meas_run = 0;
reg gamma_prev_de = 0;
reg gamma_prev_hs_active = 0;
reg gamma_hs_active = 0;

always @(posedge dvi_clk) begin
  gamma_prev_de <= dvi_active_video === 1'b1;
  gamma_prev_hs_active <= gamma_hs_active;
  gamma_hs_active <= dvi_hsync === (1'b1 ^ uut.vga_sync_polarity);
  if (gamma_meas_run) begin
    gamma_clock = gamma_clock + 1;
    if (dvi_active_video === 1'b1) begin
      if (!gamma_prev_de) begin
        if (gamma_t_de_rise1 < 0)
          gamma_t_de_rise1 = gamma_clock;
        else if (gamma_t_de_fall >= 0 && gamma_t_hs >= 0 &&
                 gamma_t_de_rise2 < 0)
          gamma_t_de_rise2 = gamma_clock;
      end
    end else if (gamma_prev_de && gamma_t_de_rise1 >= 0 &&
                 gamma_t_de_fall < 0)
      gamma_t_de_fall = gamma_clock;
    if (gamma_hs_active && !gamma_prev_hs_active &&
        gamma_t_de_fall >= 0 && gamma_t_hs < 0)
      gamma_t_hs = gamma_clock;
  end
end

task gamma_measure;
  begin
    gamma_t_de_rise1 = -1;
    gamma_t_de_fall = -1;
    gamma_t_hs = -1;
    gamma_t_de_rise2 = -1;
    gamma_clock = 0;
    gamma_meas_run = 1;
    wait (gamma_t_de_rise2 >= 0);
    gamma_meas_run = 0;
    if (gamma_ref_de_width >= 0) begin
      if (gamma_t_de_fall - gamma_t_de_rise1 != gamma_ref_de_width ||
          gamma_t_hs - gamma_t_de_fall != gamma_ref_de_fall_to_hs ||
          gamma_t_de_rise2 - gamma_t_hs != gamma_ref_hs_to_de) begin
        mism = mism + 1;
        $display("GAMMA SYNC PHASE SHIFT de_width=%0d/%0d de_to_hs=%0d/%0d hs_to_de=%0d/%0d",
                 gamma_t_de_fall - gamma_t_de_rise1, gamma_ref_de_width,
                 gamma_t_hs - gamma_t_de_fall, gamma_ref_de_fall_to_hs,
                 gamma_t_de_rise2 - gamma_t_hs, gamma_ref_hs_to_de);
      end
    end else begin
      gamma_ref_de_width = gamma_t_de_fall - gamma_t_de_rise1;
      gamma_ref_de_fall_to_hs = gamma_t_hs - gamma_t_de_fall;
      gamma_ref_hs_to_de = gamma_t_de_rise2 - gamma_t_hs;
    end
  end
endtask
`endif

`ifndef MASTER_DUT
integer dpms_errors = 0;
integer dpms_start_frame;
reg dpms_hsync_seen;
reg dpms_vsync_seen;
reg viewport_transition_check = 0;
reg viewport_transition_boundary;
reg viewport_transition_frame_ready;
reg [11:0] viewport_transition_frame_x;
reg [11:0] viewport_transition_frame_y;
reg [11:0] viewport_transition_frame_width;
reg [11:0] viewport_transition_frame_height;
integer viewport_transition_errors = 0;

/* During a live queued geometry replacement, every complete frame must keep
 * one ready rectangle or be entirely black. Geometry/readiness may change
 * only at the pixel-domain frame boundary. */
always @(posedge dvi_clk) begin
  viewport_transition_boundary =
    (uut.counter_x == 0 && uut.counter_y == 0);
  #1;
  if (viewport_transition_check) begin
    if (viewport_transition_boundary) begin
      viewport_transition_frame_ready = uut.viewport_geometry_ready;
      viewport_transition_frame_x = uut.vga_viewport_x;
      viewport_transition_frame_y = uut.vga_viewport_y;
      viewport_transition_frame_width = uut.vga_viewport_width;
      viewport_transition_frame_height = uut.vga_viewport_height;
      if (viewport_transition_frame_ready &&
          !((viewport_transition_frame_x == 7 &&
             viewport_transition_frame_y == 3 &&
             viewport_transition_frame_width == cfg_width &&
             viewport_transition_frame_height == content_height) ||
            (viewport_transition_frame_x == 5 &&
             viewport_transition_frame_y == 2 &&
             viewport_transition_frame_width == cfg_width - 4 &&
             viewport_transition_frame_height == content_height - 2))) begin
        viewport_transition_errors = viewport_transition_errors + 1;
        $display("VIEWPORT TRANSITION INVALID READY RECT x=%0d y=%0d w=%0d h=%0d",
                 viewport_transition_frame_x, viewport_transition_frame_y,
                 viewport_transition_frame_width,
                 viewport_transition_frame_height);
      end
    end else begin
      if (uut.viewport_geometry_ready !== viewport_transition_frame_ready ||
          uut.vga_viewport_x !== viewport_transition_frame_x ||
          uut.vga_viewport_y !== viewport_transition_frame_y ||
          uut.vga_viewport_width !== viewport_transition_frame_width ||
          uut.vga_viewport_height !== viewport_transition_frame_height) begin
        viewport_transition_errors = viewport_transition_errors + 1;
        if (viewport_transition_errors < 8)
          $display("VIEWPORT TRANSITION CHANGED MID-FRAME");
      end
      if (!viewport_transition_frame_ready && dvi_rgb !== 32'b0) begin
        viewport_transition_errors = viewport_transition_errors + 1;
        if (viewport_transition_errors < 8)
          $display("VIEWPORT TRANSITION UNSETTLED FRAME NOT BLACK rgb=%08x",
                   dvi_rgb);
      end
    end
  end
end

task check_dpms(input [1:0] level, input integer expect_hsync,
                input integer expect_vsync);
  begin
    op(OP_DPMS, level);

    // Discard the partial frame containing the clock-domain handoff, then
    // observe a complete frame. A live sync differs from its inactive level.
    dpms_start_frame = frames;
    wait (frames > dpms_start_frame);
    dpms_start_frame = frames;
    dpms_hsync_seen = 0;
    dpms_vsync_seen = 0;
    while (frames == dpms_start_frame) begin
      @(posedge dvi_clk);
      if (dvi_hsync !== (1'b0 ^ uut.vga_sync_polarity))
        dpms_hsync_seen = 1;
      if (dvi_vsync !== (1'b0 ^ uut.vga_sync_polarity))
        dpms_vsync_seen = 1;
    end

    if (dpms_hsync_seen !== expect_hsync ||
        dpms_vsync_seen !== expect_vsync) begin
      dpms_errors = dpms_errors + 1;
      $display("DPMS MISMATCH level=%0d hsync=%0d/%0d vsync=%0d/%0d",
               level, dpms_hsync_seen, expect_hsync,
               dpms_vsync_seen, expect_vsync);
    end
  end
endtask
`endif

// main
reg [31:0] got, exp;
initial begin
  cfg_cmode = 2;
  cfg_scalex = 0;
  cfg_scaley = 0;
  cfg_interlace = 0;
  cfg_width = 64;
  cfg_gamma = 0;
  cfg_stream_gap_every = 0;
  cfg_stream_gap_cycles = 0;
  cfg_viewport = 0;
  cfg_scanline = 0;
  cfg_source_rows = 0;
  cfg_letterbox_h = 0;
  cfg_pattern = 0;
  stream_beats_sent = 0;
  cfg_overlay = 1;
  if ($value$plusargs("CMODE=%d", cfg_cmode)) ;
  if ($value$plusargs("SCALEX=%d", cfg_scalex)) ;
  if ($value$plusargs("FBPATTERN=%d", cfg_pattern)) ;
  if ($value$plusargs("OVERLAY=%d", cfg_overlay)) ;
  if ($value$plusargs("SCALEY=%d", cfg_scaley)) ;
  if ($value$plusargs("INTERLACE=%d", cfg_interlace)) ;
  if ($value$plusargs("WIDTH=%d", cfg_width)) ;
  if ($value$plusargs("STREAM_GAP_EVERY=%d", cfg_stream_gap_every)) ;
  if ($value$plusargs("STREAM_GAP_CYCLES=%d", cfg_stream_gap_cycles)) ;
  if ($value$plusargs("VIEWPORT=%d", cfg_viewport)) ;
  if ($value$plusargs("SCANLINE=%d", cfg_scanline)) ;
  if ($value$plusargs("SOURCE_ROWS=%d", cfg_source_rows)) ;
  if ($value$plusargs("LETTERBOX_H=%d", cfg_letterbox_h)) ;

  if ($value$plusargs("GAMMA=%d", cfg_gamma)) ;

  canvas_width = cfg_width;
  canvas_height = DEFAULT_LINES;
  content_height = DEFAULT_LINES;
  viewport_x = 0;
  viewport_y = 0;
  if (cfg_viewport == 1) begin
    canvas_width = cfg_width + 16;
    canvas_height = 12;
    content_height = 8;
    viewport_x = 7;
    viewport_y = 3;
  end else if (cfg_viewport == 2) begin
    canvas_width = 1920;
    canvas_height = 1080;
    content_height = 1024;
    viewport_x = 320;
    viewport_y = 28;
    /* Fullscan integer letterbox (NTSC): shrink the viewport height to
     * the integer-scaled content and center it inside the raster. */
    if (cfg_letterbox_h > 0 && cfg_letterbox_h <= content_height) begin
      viewport_y = 28 + (1024 - cfg_letterbox_h) / 2;
      content_height = cfg_letterbox_h;
    end
  end
  v_max = canvas_height + 8;
  vs_start = canvas_height + 2;
  vs_end = canvas_height + 4;

  scale_y_factor = 1 << cfg_scaley;
  src_pixels = cfg_width >> cfg_scalex;
  src_lines = cfg_source_rows > 0
    ? cfg_source_rows : content_height >> cfg_scaley;
  case (cfg_cmode)
    0: words_per_line = src_pixels / 4;
    2: words_per_line = src_pixels;
    default: words_per_line = src_pixels / 2;
  endcase
`ifdef MASTER_DUT
  beats_per_line = words_per_line;
`else
  beats_per_line = (words_per_line + 1) / 2;
`endif
  h_max = canvas_width + 56;

  $display("CONFIG cmode=%0d scalex=%0d scaley=%0d interlace=%0d width=%0d source_rows=%0d words=%0d beats=%0d gap=%0d/%0d",
           cfg_cmode, cfg_scalex, cfg_scaley, cfg_interlace, cfg_width,
           cfg_source_rows, words_per_line, beats_per_line,
           cfg_stream_gap_every, cfg_stream_gap_cycles);

  repeat (10) @(negedge aclk);
  aresetn <= 1;
  repeat (4) @(negedge aclk);

  op(OP_DIMENSIONS, (canvas_height << 16) | canvas_width);
  if (cfg_viewport != 0) begin
    op(OP_VIEWPORT_POS, (viewport_y << 16) | viewport_x);
    op(OP_VIEWPORT_SIZE_COMMIT, (content_height << 16) | cfg_width);
  end
  op(OP_MAX, (v_max << 16) | h_max);
  op(OP_HS, ((canvas_width + 16) << 16) | (canvas_width + 32));
  op(OP_VS, (vs_start << 16) | vs_end);
  op(OP_COLORMODE, cfg_cmode);
  op(OP_SCALE, (cfg_source_rows << 16) |
               ((cfg_scaley & 3) << 1) | (cfg_scalex & 1));
  op(OP_SPRITEXY, (2000 << 16) | 2000);
  if (cfg_cmode == 0)
    for (i = 0; i < 256; i = i + 1)
      op(OP_PALETTE, {i[7:0], pal24(i[7:0])});

  stream_en = 1;
  repeat (4) @(negedge aclk);
  dvi_ena = 1;

  wait (frames == 5);

  // Every displayed column must carry the same source column. This checks
  // both edges: column 0 must come from the current row, and the final source
  // column must not be lost to a duplicated first pixel.
  // Captured rows are normalized to zero at the first active line.
  mism = 0;
  shown = 0;
  for (i = 0; i < canvas_height; i = i + 1) begin
    expected_row = expected_source_line(
      cfg_viewport != 0 ? i - viewport_y : i);
    for (x = 0; x < canvas_width; x = x + 1) begin
      got = cap[i * MAXW + x];
      if (cfg_viewport != 0 &&
          (x < viewport_x || x >= viewport_x + cfg_width ||
           i < viewport_y || i >= viewport_y + content_height))
        exp = 0;
      else if (cfg_viewport != 0)
        exp = expected_pix(expected_row, x - viewport_x);
      else
        exp = expected_pix(expected_row, x);
      if (cfg_scanline != 0 && cfg_viewport != 0 &&
          ((i - viewport_y) & 1) == 0)
        exp = 0;
      if (got !== exp) begin
        mism = mism + 1;
        if (shown < 24) begin
          $display("MISMATCH row=%0d x=%0d got=%08x exp=%08x", i, x, got, exp);
          shown = shown + 1;
        end
      end
    end
  end
`ifndef MASTER_DUT
  /* Gamma LUT phase: the frame-5 compare above already proves the table
   * powers up as identity. A channel-distinct table must transform the
   * picture per channel, the DE/HSYNC phase must not move across a LUT
   * load, and an identity reload must restore the unmodified picture. */
  if (cfg_gamma && cfg_viewport == 0) begin
    gamma_measure;
    for (i = 0; i < 256; i = i + 1)
      op(OP_GAMMA, {(8'h55 ^ i[7:0]), i[7:0], ~i[7:0], i[7:0]});
    overlay_start_frame = frames;
    wait (frames >= overlay_start_frame + 3);
    for (i = 0; i < canvas_height; i = i + 1)
      for (x = 0; x < canvas_width; x = x + 1) begin
        got = cap[i * MAXW + x];
        exp = expected_gamma_pix(expected_pix(expected_source_line(i), x));
        if (got !== exp) begin
          mism = mism + 1;
          if (shown < 24) begin
            $display("GAMMA LUT MISMATCH row=%0d x=%0d got=%08x exp=%08x",
                     i, x, got, exp);
            shown = shown + 1;
          end
        end
      end
    gamma_measure;
    for (i = 0; i < 256; i = i + 1)
      op(OP_GAMMA, {i[7:0], i[7:0], i[7:0], i[7:0]});
    overlay_start_frame = frames;
    wait (frames >= overlay_start_frame + 3);
    for (i = 0; i < canvas_height; i = i + 1)
      for (x = 0; x < canvas_width; x = x + 1) begin
        got = cap[i * MAXW + x];
        exp = expected_pix(expected_source_line(i), x);
        if (got !== exp) begin
          mism = mism + 1;
          if (shown < 24) begin
            $display("GAMMA IDENTITY MISMATCH row=%0d x=%0d got=%08x exp=%08x",
                     i, x, got, exp);
            shown = shown + 1;
          end
        end
      end
  end
`endif

`ifndef MASTER_DUT
  if (cfg_viewport == 1 && cfg_scalex == 0 && cfg_scaley == 0 &&
      cfg_cmode == 2) begin
    op(OP_OVERLAY_POS, 0);
    op(OP_OVERLAY_SIZE, (3 << 16) | 9);
    op(OP_OVERLAY_SOURCE_SIZE, (3 << 16) | 9);
    op(OP_OVERLAY_KEY, 0);
    op(OP_OVERLAY_FRAME, 1);
    overlay_stream_en = 1;
    op(OP_OVERLAY_CTRL, 1);
    overlay_start_frame = frames;
    wait (frames >= overlay_start_frame + 5);
    for (i = 0; i < canvas_height; i = i + 1)
      for (x = 0; x < canvas_width; x = x + 1) begin
        got = cap[i * MAXW + x];
        if (i >= viewport_y && i < viewport_y + 3 &&
            x >= viewport_x && x < viewport_x + 9)
          exp = expected_overlay(i - viewport_y);
        else if (i >= viewport_y && i < viewport_y + content_height &&
                 x >= viewport_x && x < viewport_x + cfg_width)
          exp = expected_pix(i - viewport_y, x - viewport_x);
        else
          exp = 0;
        exp = exp & 32'h00ffffff;
        if (got !== exp) begin
          mism = mism + 1;
          if (shown < 48) begin
            $display("VIEWPORT PIP MISMATCH row=%0d x=%0d got=%08x exp=%08x",
                     i, x, got, exp);
            shown = shown + 1;
          end
        end
      end

    op(OP_OVERLAY_POS, (16'hffff << 16) | 16'hfffc); /* -4,-1 */
    overlay_start_frame = frames;
    wait (frames >= overlay_start_frame + 5);
    for (i = 0; i < canvas_height; i = i + 1)
      for (x = 0; x < canvas_width; x = x + 1) begin
        got = cap[i * MAXW + x];
        if (i >= viewport_y && i < viewport_y + 2 &&
            x >= viewport_x && x < viewport_x + 5)
          exp = expected_overlay(i - viewport_y + 1);
        else if (i >= viewport_y && i < viewport_y + content_height &&
                 x >= viewport_x && x < viewport_x + cfg_width)
          exp = expected_pix(i - viewport_y, x - viewport_x);
        else
          exp = 0;
        exp = exp & 32'h00ffffff;
        if (got !== exp)
          mism = mism + 1;
      end

    op(OP_OVERLAY_POS,
       ((content_height - 2) << 16) | (cfg_width - 4));
    overlay_start_frame = frames;
    wait (frames >= overlay_start_frame + 5);
    for (i = 0; i < canvas_height; i = i + 1)
      for (x = 0; x < canvas_width; x = x + 1) begin
        got = cap[i * MAXW + x];
        if (i >= viewport_y + content_height - 2 &&
            i < viewport_y + content_height &&
            x >= viewport_x + cfg_width - 4 &&
            x < viewport_x + cfg_width)
          exp = expected_overlay(i - (viewport_y + content_height - 2));
        else if (i >= viewport_y && i < viewport_y + content_height &&
                 x >= viewport_x && x < viewport_x + cfg_width)
          exp = expected_pix(i - viewport_y, x - viewport_x);
        else
          exp = 0;
        exp = exp & 32'h00ffffff;
        if (got !== exp)
          mism = mism + 1;
      end
    op(OP_OVERLAY_CTRL, 0);
    overlay_start_frame = frames;
    wait (frames >= overlay_start_frame + 2);
  end

  if (cfg_overlay != 0 && cfg_viewport == 0 && cfg_scalex == 0 &&
      cfg_scaley == 0 && cfg_cmode != 0 && cfg_width >= 32) begin
    op(OP_OVERLAY_POS, (2 << 16) | 8);
    op(OP_OVERLAY_SIZE, (3 << 16) | 9);
    op(OP_OVERLAY_SOURCE_SIZE, (3 << 16) | 9);
    op(OP_OVERLAY_KEY, 0);
    op(OP_OVERLAY_FRAME, 1);
    overlay_stream_en = 1;
    op(OP_OVERLAY_CTRL, 1); /* enable, no key, packed CGX */
    overlay_start_frame = frames;
    wait (frames >= overlay_start_frame + 5);

    for (i = 0; i < DEFAULT_LINES; i = i + 1)
      for (x = 0; x < cfg_width; x = x + 1) begin
        got = cap[i * MAXW + x];
        if (i >= 2 && i < 5 && x >= 8 && x < 17)
          exp = expected_overlay(i - 2);
        else
          exp = expected_pix(i, x);
        exp = exp & 32'h00ffffff;
        if (got !== exp) begin
          mism = mism + 1;
          if (shown < 48) begin
            $display("OVERLAY MISMATCH row=%0d x=%0d got=%08x exp=%08x",
                     i, x, got, exp);
            shown = shown + 1;
          end
        end
      end

    /* Put the same overlay against the right edge. Fetching the next line
     * must not change the current row's independently selected display bank. */
    op(OP_OVERLAY_POS, (2 << 16) | (cfg_width - 9));
    overlay_start_frame = frames;
    wait (frames >= overlay_start_frame + 5);
    for (i = 0; i < DEFAULT_LINES; i = i + 1)
      for (x = 0; x < cfg_width; x = x + 1) begin
        got = cap[i * MAXW + x];
        if (i >= 2 && i < 5 && x >= cfg_width - 9)
          exp = expected_overlay(i - 2);
        else
          exp = expected_pix(i, x);
        exp = exp & 32'h00ffffff;
        if (got !== exp) begin
          mism = mism + 1;
          if (shown < 48) begin
            $display("OVERLAY RIGHT MISMATCH row=%0d x=%0d got=%08x exp=%08x",
                     i, x, got, exp);
            shown = shown + 1;
          end
        end
      end

    /* A full-width YUY2 line cannot be delivered during this test mode's
     * short horizontal blank. It remains pixel-exact only if N+1 is fetched
     * concurrently while N is displayed. */
    overlay_stream_width = cfg_width;
    op(OP_OVERLAY_POS, (2 << 16));
    op(OP_OVERLAY_SIZE, (3 << 16) | cfg_width);
    op(OP_OVERLAY_SOURCE_SIZE, (3 << 16) | cfg_width);
    overlay_start_frame = frames;
    wait (frames >= overlay_start_frame + 5);
    for (i = 0; i < DEFAULT_LINES; i = i + 1)
      for (x = 0; x < cfg_width; x = x + 1) begin
        got = cap[i * MAXW + x];
        if (i >= 2 && i < 5)
          exp = expected_overlay(i - 2);
        else
          exp = expected_pix(i, x);
        exp = exp & 32'h00ffffff;
        if (got !== exp) begin
          mism = mism + 1;
          if (shown < 72) begin
            $display("OVERLAY FULL MISMATCH row=%0d x=%0d got=%08x exp=%08x",
                     i, x, got, exp);
            shown = shown + 1;
          end
        end
      end

    /* Resized overlays must remain on the packed-YUY2 hardware plane.
     * Exercise bilinear upscaling in both axes with distinct luma at every
     * source pixel and distinct chroma per macropixel, so byte/macropixel
     * phase and weight errors are visible. */
    overlay_stream_width = 9;
    overlay_pattern_mode = 1;
    op(OP_OVERLAY_POS, (1 << 16) | 4);
    op(OP_OVERLAY_SIZE, (6 << 16) | 18);
    op(OP_OVERLAY_SOURCE_SIZE, (3 << 16) | 9);
    overlay_start_frame = frames;
    wait (frames >= overlay_start_frame + 6);
    for (i = 0; i < DEFAULT_LINES; i = i + 1)
      for (x = 0; x < cfg_width; x = x + 1) begin
        got = cap[i * MAXW + x];
        if (i >= 1 && i < 7 && x >= 4 && x < 22) begin
          exp = ovl_expected(x - 4, i - 1, 9, 3, 18, 6);
        end else begin
          exp = expected_pix(i, x);
        end
        exp = exp & 32'h00ffffff;
        if (got !== exp) begin
          mism = mism + 1;
          if (shown < 96) begin
            $display("OVERLAY UPSCALE MISMATCH row=%0d x=%0d got=%08x exp=%08x",
                     i, x, got, exp);
            shown = shown + 1;
          end
        end
      end

    /* Downscaling blends neighbouring source pixels and rows; every source
     * row is fetched in order without relabelling the next AXI line. */
    op(OP_OVERLAY_POS, (2 << 16) | 8);
    op(OP_OVERLAY_SIZE, (2 << 16) | 5);
    overlay_start_frame = frames;
    wait (frames >= overlay_start_frame + 6);
    for (i = 0; i < DEFAULT_LINES; i = i + 1)
      for (x = 0; x < cfg_width; x = x + 1) begin
        got = cap[i * MAXW + x];
        if (i >= 2 && i < 4 && x >= 8 && x < 13) begin
          exp = ovl_expected(x - 8, i - 2, 9, 3, 5, 2);
        end else begin
          exp = expected_pix(i, x);
        end
        exp = exp & 32'h00ffffff;
        if (got !== exp) begin
          mism = mism + 1;
          if (shown < 120) begin
            $display("OVERLAY DOWNSCALE MISMATCH row=%0d x=%0d got=%08x exp=%08x",
                     i, x, got, exp);
            shown = shown + 1;
          end
        end
      end

    /* Screen-edge clipping must not force the ARM compositor. Negative
     * destination coordinates still map from the original unclipped rect. */
    op(OP_OVERLAY_POS, (16'hfffd << 16) | 16'hfffc); /* -4,-3 */
    op(OP_OVERLAY_SIZE, (6 << 16) | 18);
    overlay_start_frame = frames;
    wait (frames >= overlay_start_frame + 6);
    for (i = 0; i < DEFAULT_LINES; i = i + 1)
      for (x = 0; x < cfg_width; x = x + 1) begin
        got = cap[i * MAXW + x];
        if (i < 3 && x < 14) begin
          exp = ovl_expected(x + 4, i + 3, 9, 3, 18, 6);
        end else begin
          exp = expected_pix(i, x);
        end
        exp = exp & 32'h00ffffff;
        if (got !== exp) begin
          mism = mism + 1;
          if (shown < 144) begin
            $display("OVERLAY CLIP MISMATCH row=%0d x=%0d got=%08x exp=%08x",
                     i, x, got, exp);
            shown = shown + 1;
          end
        end
      end

    op(OP_OVERLAY_CTRL, 0);
    overlay_start_frame = frames;
    wait (frames >= overlay_start_frame + 2);
  end

  if (cfg_viewport != 2) begin
    check_dpms(0, 1, 1); // ON
    check_dpms(1, 0, 1); // STANDBY: HSync off
    check_dpms(2, 1, 0); // SUSPEND: VSync off
    check_dpms(3, 0, 0); // OFF
    op(OP_DPMS, 0);
    mism = mism + dpms_errors;
  end

  if (cfg_viewport == 1) begin
    if (cfg_scalex == 0 && cfg_scaley == 0 && cfg_cmode == 2) begin
      wait (uut.counter_y == viewport_y + 1 &&
            uut.counter_x == viewport_x + 10);
      viewport_transition_errors = 0;
      viewport_transition_frame_ready = uut.viewport_geometry_ready;
      viewport_transition_frame_x = uut.vga_viewport_x;
      viewport_transition_frame_y = uut.vga_viewport_y;
      viewport_transition_frame_width = uut.vga_viewport_width;
      viewport_transition_frame_height = uut.vga_viewport_height;
      viewport_transition_check = 1;

      /* Queue an implicit canvas, then replace it twice before its first
       * destination acknowledgement. Only the latest complete commit wins. */
      op(OP_DIMENSIONS, (canvas_height << 16) | canvas_width);
      op(OP_VIEWPORT_POS, (1 << 16) | 2);
      op(OP_VIEWPORT_SIZE_COMMIT,
         ((content_height - 4) << 16) | (cfg_width - 8));
      op(OP_VIEWPORT_POS, (2 << 16) | 5);
      op(OP_VIEWPORT_SIZE_COMMIT,
         ((content_height - 2) << 16) | (cfg_width - 4));
      overlay_start_frame = frames;
      wait (frames >= overlay_start_frame + 6);
      viewport_transition_check = 0;
      if (uut.vga_viewport_x !== 5 || uut.vga_viewport_y !== 2 ||
          uut.vga_viewport_width !== cfg_width - 4 ||
          uut.vga_viewport_height !== content_height - 2 ||
          !uut.viewport_geometry_ready) begin
        viewport_transition_errors = viewport_transition_errors + 1;
        $display("VIEWPORT TRANSITION FINAL MISMATCH ready=%0d x=%0d y=%0d w=%0d h=%0d",
                 uut.viewport_geometry_ready, uut.vga_viewport_x,
                 uut.vga_viewport_y, uut.vga_viewport_width,
                 uut.vga_viewport_height);
      end
      mism = mism + viewport_transition_errors;
    end

    op(OP_DIMENSIONS, (content_height << 16) | cfg_width);
    overlay_start_frame = frames;
    wait (frames >= overlay_start_frame + 3);
    if (uut.vga_viewport_x !== 0 || uut.vga_viewport_y !== 0 ||
        uut.vga_viewport_width !== cfg_width ||
        uut.vga_viewport_height !== content_height) begin
      mism = mism + 1;
      $display("VIEWPORT RESET MISMATCH x=%0d y=%0d w=%0d h=%0d",
               uut.vga_viewport_x, uut.vga_viewport_y,
               uut.vga_viewport_width, uut.vga_viewport_height);
    end
  end
`endif

  $display("RESULT cmode=%0d scalex=%0d scaley=%0d width=%0d pattern=%0d MISMATCHES=%0d",
           cfg_cmode, cfg_scalex, cfg_scaley, cfg_width, cfg_pattern, mism);
  $finish;
end

// watchdog
initial begin
  #500_000_000;
  $display("RESULT TIMEOUT (frames=%0d)", frames);
  $finish;
end

`ifndef MASTER_DUT
overlay_floor_check floor_check (
  .clk(dvi_clk),
  .staged(uut.overlay_pos_x_staged),
  .luma_floor(uut.overlay_luma_floor),
  .word_floor(uut.overlay_word_floor)
);
`endif
endmodule
