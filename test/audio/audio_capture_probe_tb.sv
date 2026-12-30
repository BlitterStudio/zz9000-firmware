`timescale 1ns / 1ps
// SPDX-License-Identifier: GPL-3.0-or-later
module audio_capture_probe_tb;
  reg clk = 0, resetn = 0, bclk = 0, codec_up = 1;
  reg valid = 0, ready = 1, irq = 0, tx_irq = 0;
  reg [7:0] id = 0;
  reg [31:0] data = 0;
  reg [12:0] control = 0;
  wire [31:0] result;
  always #20 clk = !clk;
  audio_capture_probe #(.BIN_TICKS(16)) dut (
    .clk(clk), .resetn(resetn), .codec_bclk(bclk), .codec_reset_n(codec_up),
    .rx_valid(valid), .rx_ready(ready), .rx_id(id), .rx_data(data),
    .rx_irq(irq), .tx_irq(tx_irq), .control(control), .readback(result)
  );

  task automatic check(input [12:0] selector, input [31:0] expected);
    begin
      control = selector;
      @(negedge clk);
      if (result !== expected)
        $fatal(1, "selector %h: got %h expected %h", selector, result, expected);
    end
  endtask

  integer n;
  initial begin
    repeat (12) @(negedge clk);
    resetn = 1;
    bclk = 1;
    repeat (5) @(negedge clk);
    bclk = 0;
    repeat (10) @(negedge clk);
    // Left ends a bin. Hold the right beat under backpressure until the
    // very last clock of the next bin. Only one pair was transferred.
    valid = 1; irq = 1;
    @(negedge clk);
    id = 1; ready = 0; data = 32'h00001000;
    repeat (15) @(negedge clk);
    ready = 1; tx_irq = 1;
    @(negedge clk);
    valid = 0; irq = 0; tx_irq = 0; codec_up = 0;
    repeat (32) @(negedge clk);
    codec_up = 1;
    repeat (15) @(negedge clk);
    valid = 1; data = 0; // unpaired right
    @(negedge clk);
    valid = 0;
    check(13'h1800, 32'h41588005);
    check(13'h1004, 32'h30c00001);
    check(13'h1003, 32'hb9804000);
    check(13'h1002, 32'h24000000);
    check(13'h1001, 32'h24000000);
    check(13'h1000, 32'h36000000);
    repeat (40) @(negedge clk);
    check(13'h1800, 32'h41588005);
    // A partial bin after re-arming must not expose the old capture.
    check(13'h0800, 32'h41580000);
    check(13'h1800, 32'h41588000);
    // Wrap once. The first marked bin must have aged out.
    control = 0;
    for (n = 0; n < 2049; n = n+1) begin
      irq = n == 0;
      tx_irq = n == 1 || n == 2048;
      repeat (16) @(negedge clk);
    end
    check(13'h1800, 32'h41588800);
    check(13'h17ff, 32'ha0000000);
    check(13'h1001, 32'h20000000);
    check(13'h1000, 32'ha0000000);
    resetn = 0;
    repeat (2) @(negedge clk);
    resetn = 1;
    check(13'h1800, 32'h41588000);
    $display("AX CAPTURE PROBE PASS");
    $finish;
  end
endmodule
