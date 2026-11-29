/* Per-cycle check of the overlay sample-geometry staging in video_formatter.v.
 *
 * overlay_luma_floor and overlay_word_floor are registered from overlay_pos_x
 * in the same always block as overlay_pos_x_staged. They must equal the
 * original combinational expressions of the staged position in every cycle:
 * overlay_floor12(overlay_pos_x_staged) and
 * overlay_floor12(overlay_pos_x_staged >>> 1). The testbenches connect this
 * module to the formatter under test. */
module overlay_floor_check (
  input clk,
  input signed [31:0] staged,
  input [11:0] luma_floor,
  input [11:0] word_floor
);
  function [11:0] floor12;
    input signed [31:0] pos;
    begin
      if (pos < 0)
        floor12 = 12'd0;
      else if (pos[30:28] != 3'd0)
        floor12 = 12'hfff;
      else
        floor12 = pos[27:16];
    end
  endfunction

  /* Expected values are computed in the always block, not as nets: xsim does
   * not propagate a declaration initializer through a continuous assign. */
  reg signed [31:0] staged_half;
  reg [11:0] expect_luma;
  reg [11:0] expect_word;
  integer cycles = 0;
  integer negative_cycles = 0;
  integer saturated_cycles = 0;
  integer errors = 0;

  /* Sampled on the falling edge, after the registers have updated. */
  always @(negedge clk) begin
    cycles = cycles + 1;
    staged_half = staged >>> 1;
    expect_luma = floor12(staged);
    expect_word = floor12(staged_half);
    if (staged < 0) negative_cycles = negative_cycles + 1;
    if (staged[30:28] != 3'd0 && staged >= 0) saturated_cycles = saturated_cycles + 1;
    /* The first sample is skipped: xsim leaves a net driven from a
     * declaration-initialised reg at x until that reg first changes, so the
     * combinational form of the floors reads x once at start. */
    if (cycles > 1 && (luma_floor !== expect_luma || word_floor !== expect_word)) begin
      errors = errors + 1;
      if (errors <= 8)
        $display("FAIL overlay_floor_check cycle %0d staged=%08x luma=%03x/%03x word=%03x/%03x",
                 cycles, staged, luma_floor, expect_luma, word_floor, expect_word);
    end
    /* No final block in Verilog-2001: report every 4096 cycles, so a run
     * that reaches the end has printed the last count it passed. */
    if (errors == 0 && cycles % 4096 == 0)
      $display("PASS overlay_floor_check cycles=%0d negative=%0d saturated=%0d",
               cycles, negative_cycles, saturated_cycles);
  end
endmodule
