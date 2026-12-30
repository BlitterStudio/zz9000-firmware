`timescale 1ns / 1ps
module audio_clock_tb;
  reg bclk = 1, fclk = 0, ws = 1, sd = 0, resetn = 0;
  wire serial, master, tx_ws, rx_ws, rx_data;
  audio_clock dut(.bclk_in(bclk), .fclk_in(fclk), .lrclk_in(ws),
    .sdata_in(sd), .resetn(resetn), .bclk_out(serial), .mclk_out(master), .mreset_out(),
    .tx_lrclk_out(tx_ws), .rx_lrclk_out(rx_ws), .rx_sdata_out(rx_data));
  always #5 fclk = ~fclk;

  integer falls = 0, pulses = 0, frames = 0;
  realtime previous = 0;
  always @(master) if ($realtime > 0) begin
    if ($realtime - previous < 39.999) $fatal(1, "short master pulse");
    previous = $realtime;
    if (master) pulses = pulses + 1;
  end
  always @(negedge tx_ws) if (resetn) frames = frames + 1;

  task automatic bit_clock(input reg channel, input reg payload);
    begin
      #162.760 bclk = 0;
      falls = falls + 1;
      #40 ws = channel;
      sd = payload;
      #122.760 bclk = 1;
    end
  endtask

  task automatic send_frame(input integer half_bits, input integer glitch);
    integer i;
    begin
      for (i = 0; i < 2*half_bits; i = i+1) begin
        bit_clock((i >= half_bits) ^ (i == glitch), i[0]);
        if (tx_ws !== rx_ws) $fatal(1, "channel clocks disagree");
      end
    end
  endtask

  task automatic stop_clock;
    begin
      #50000;
      if (pulses != 4*falls || master !== 0)
        $fatal(1, "wrong burst count %0d/%0d", pulses, falls);
    end
  endtask

  integer before_glitch;
  initial begin
    #100 resetn = 1;
    repeat (256) bit_clock(1, 0);
    repeat (4) send_frame(128, -1);
    repeat (4) send_frame(96, -1);
    repeat (4) send_frame(31, -1);
    repeat (4) send_frame(33, -1);
    if (frames != 0) $fatal(1, "locked to malformed frame");
    repeat (8) send_frame(32, -1);
    if (frames < 4) $fatal(1, "missing initial lock");
    before_glitch = frames;
    send_frame(32, 13);
    repeat (4) send_frame(32, -1);
    if (frames != before_glitch + 5) $fatal(1, "glitch lost lock");
    repeat (192) bit_clock(1, 0);
    if (tx_ws !== 1 || serial !== 1) $fatal(1, "static WS still clocking");
    repeat (7) send_frame(32, -1);
    repeat (13) bit_clock(0, 0);
    stop_clock();
    before_glitch = frames;
    #3.7;
    repeat (8) send_frame(32, -1);
    if (frames < before_glitch + 3) $fatal(1, "restart lost lock");
    stop_clock();
    $display("STEREO BRIDGE PASS frames=%0d pulses=%0d", frames, pulses);
    $finish;
  end
endmodule
