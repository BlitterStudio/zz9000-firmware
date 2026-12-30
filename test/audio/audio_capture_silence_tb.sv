`timescale 1ns / 1ps
// SPDX-License-Identifier: GPL-3.0-or-later
// Capture silence fill on codec BCLK loss, checked at the stream ports only.
module audio_capture_silence_tb;
  localparam real BCLK_HALF_NS = 162.760;  // 3.072 MHz, unrelated to clk
  localparam integer FRAME = 521;          // 25 MHz / 48 kHz, rounded up
  localparam integer DEPTH = 16;

  reg clk = 0, resetn = 0;
  reg bclk = 0, bclk_run = 0, bclk_park_high = 0;
  reg [31:0] rx_data = 32'hdeadbeef;
  reg [2:0] rx_id = 0;
  reg rx_valid = 0;
  wire rx_ready;
  wire [31:0] out_data;
  wire [7:0] out_id;
  wire out_valid;
  reg out_ready = 1;

  always #20 clk = !clk;

  initial begin
    #7.3;
    forever begin
      wait (bclk_run);
      #(BCLK_HALF_NS) bclk = 1;
      if (bclk_park_high) wait (bclk_run);
      #(BCLK_HALF_NS) bclk = 0;
    end
  end

  audio_capture_silence dut (
    .clk(clk), .resetn(resetn), .codec_bclk(bclk),
    .rx_data(rx_data), .rx_id(rx_id), .rx_valid(rx_valid), .rx_ready(rx_ready),
    .out_data(out_data), .out_id(out_id), .out_valid(out_valid),
    .out_ready(out_ready)
  );

  // At a rising edge this is that edge's index; at a falling edge, the next one.
  function automatic integer now();
    now = $time / 40;
  endfunction

  integer last_fall = 0;
  always @(negedge bclk) last_fall = now();

  // Scoreboard. Only words that must reach the formatter are listed here, so
  // any discarded, duplicated or channel-mixed sample is a mismatch.
  reg [32:0] expected [0:DEPTH-1];  // {right, data}
  integer wr = 0, rd = 0, accepted = 0;
  reg rx_wanted = 0;
  integer right_accept_time = 0;
  integer live_start = 0;
  integer fill_time [0:2047];
  integer fills = 0, left_index = 0, words_out = 0;
  reg out_left_pending = 0, left_was_fill = 0, seen_real = 0;
  reg forbid_fill = 0, forbid_after_real = 0;
  reg held = 0, in_reset = 0;
  reg [31:0] held_data;
  reg [7:0] held_id;

  task automatic check_output;
    reg is_fill, right;
    reg [3:0] preamble;
    begin
      if (out_id !== 8'd0 && out_id !== 8'd1) $fatal(1, "bad output id %h", out_id);
      if (^out_data === 1'bx) $fatal(1, "unknown output data %h", out_data);
      right = out_id[0];
      if (right !== out_left_pending)
        $fatal(1, "channel order: id %d at word %d", out_id, words_out);
      is_fill = out_data[31:4] == 0;
      preamble = right ? 4'd3 : (left_index == 0 ? 4'd1 : 4'd2);
      if (out_data[3:0] !== preamble)
        $fatal(1, "preamble %h, expected %h (frame %d)", out_data[3:0], preamble, left_index);
      if (is_fill) begin
        if (!seen_real) $fatal(1, "silence before the first real pair");
        if (!right && forbid_fill) $fatal(1, "unwanted silence pair at cycle %d", now());
      end
      if (right && is_fill !== left_was_fill)
        $fatal(1, "pair mixes silence and capture at cycle %d", now());
      if (!is_fill) begin
        if (rd == wr) $fatal(1, "unexpected sample %h id %d", out_data, out_id);
        if ({right, out_data[31:4]} !== {expected[rd % DEPTH][32], expected[rd % DEPTH][31:4]})
          $fatal(1, "sample %h id %d, expected %h id %d", out_data, out_id,
                 expected[rd % DEPTH][31:0], expected[rd % DEPTH][32]);
        if (!right && accepted < rd + 2)
          $fatal(1, "left emitted before its right word was received");
        rd = rd + 1;
      end
      if (!right) begin
        if (is_fill) begin
          fill_time[fills] = now();
          fills = fills + 1;
        end else
          live_start = now();
        left_was_fill = is_fill;
        left_index = (left_index + 1) % 192;
      end else if (!is_fill) begin
        seen_real = 1;
        if (forbid_after_real) forbid_fill = 1;
      end
      out_left_pending = !right;
      words_out = words_out + 1;
    end
  endtask

  always @(posedge clk) begin
    if (!resetn) begin
      if (in_reset && out_valid !== 1'b0) $fatal(1, "output valid during reset");
      in_reset = 1;
      held = 0;
      left_index = 0;
      out_left_pending = 0;
      seen_real = 0;
      rd = wr;
      accepted = wr;
    end else begin
      in_reset = 0;
      if (out_valid !== 1'b0 && out_valid !== 1'b1) $fatal(1, "out_valid unknown");
      if (held && (out_valid !== 1'b1 || out_data !== held_data || out_id !== held_id))
        $fatal(1, "output changed under backpressure at cycle %d", now());
      held = out_valid && !out_ready;
      held_data = out_data;
      held_id = out_id;
      if (out_valid && out_ready) check_output();
      if (rx_valid && rx_ready === 1'b1 && rx_wanted) begin
        accepted = accepted + 1;
        if (rx_id == 1) right_accept_time = now();
      end
    end
  end

  task automatic clocks(input integer n);
    repeat (n) @(negedge clk);
  endtask

  task automatic send_word(input [2:0] id, input [31:0] data, input wanted);
    integer guard;
    reg done;
    begin
      @(negedge clk);
      if (wanted) begin
        expected[wr % DEPTH] = {id[0], data};
        wr = wr + 1;
      end
      rx_wanted = wanted;
      rx_id = id;
      rx_data = data;
      rx_valid = 1;
      done = 0;
      guard = 0;
      while (!done) begin
        @(posedge clk);
        done = rx_ready === 1'b1;
        guard = guard + 1;
        if (guard > 20000) $fatal(1, "receiver word never accepted");
      end
      @(negedge clk);
      rx_valid = 0;
      rx_wanted = 0;
      rx_data = 32'hdeadbeef;
      rx_id = 3'd5;
    end
  endtask

  integer seq = 0;
  // Full-scale corners first, then a walking pattern. [31:4] is never zero so
  // real samples stay distinguishable from fill. [3:0] is junk to be replaced.
  function automatic [31:0] capture_word(input integer n, input right);
    reg [23:0] audio;
    reg [3:0] status;
    begin
      case (n)
        0: audio = 24'h7fffff;
        1: audio = 24'h800000;
        2: audio = 24'h000001;
        3: audio = 24'hffffff;
        4: audio = 24'h555555;
        5: audio = 24'habcdef;
        default: audio = {right, n[10:0], ~n[11:0]};
      endcase
      if (right && n < 6) audio = ~audio;
      status = n[3:0] ^ {4{right}};
      capture_word = {status, audio, n[3:0] ^ 4'hd};
    end
  endfunction

  task automatic send_left(input wanted);
    send_word(3'd0, capture_word(seq, 1'b0), wanted);
  endtask

  task automatic send_right(input wanted);
    begin
      send_word(3'd1, capture_word(seq, 1'b1), wanted);
      seq = seq + 1;
    end
  endtask

  task automatic send_pair(input integer gap);
    begin
      send_left(1);
      clocks(gap);
      send_right(1);
    end
  endtask

  // Words that must never appear at the output.
  task automatic lose_left;
    begin
      send_left(0);
      seq = seq + 1;
    end
  endtask

  task automatic orphan_right;
    send_right(0);
  endtask

  task automatic drain;
    integer guard;
    begin
      guard = 0;
      while (rd != wr || out_left_pending) begin
        @(negedge clk);
        guard = guard + 1;
        if (guard > 2000) $fatal(1, "%d real words never emitted", wr - rd);
      end
    end
  endtask

  task automatic bclk_stop(input high);
    begin
      @(negedge clk);
      forbid_fill = 0;
      forbid_after_real = 0;
      // Stopping right after a fall leaves one rise, so BCLK can park high.
      if (high) @(negedge bclk);
      bclk_park_high = high;
      bclk_run = 0;
      clocks(10);
    end
  endtask

  task automatic start_clock;
    begin
      @(negedge clk);
      bclk_park_high = 0;
      bclk_run = 1;
      clocks(40);
    end
  endtask

  // The receiver can offer a queued pair followed by a corrupt left.
  // Distinct nonzero samples must never escape, even during a stall.
  task automatic stale_pair;
    begin
      send_left(0);
      send_right(0);
    end
  endtask

  task automatic bclk_start;
    begin
      start_clock();
      stale_pair();
      stale_pair();
    end
  endtask

  task automatic wait_fills(input integer target);
    integer guard, seen;
    begin
      guard = 0;
      seen = fills;
      while (fills < target) begin
        @(negedge clk);
        guard = fills != seen ? 0 : guard + 1;
        seen = fills;
        if (guard > 3 * FRAME) $fatal(1, "silence missing: %d of %d pairs", fills, target);
      end
    end
  endtask

  // Exact 48 kHz pacing: 520/521 clock steps, any six steps total 3125.
  // Valid only over a span with out_ready held high.
  task automatic check_cadence(input integer first, input integer last);
    integer i, delta;
    begin
      for (i = first + 1; i <= last; i = i + 1) begin
        delta = fill_time[i] - fill_time[i-1];
        if (delta < 520 || delta > 521) $fatal(1, "silence step %d clocks at pair %d", delta, i);
        if (i >= first + 6 && fill_time[i] - fill_time[i-6] != 3125)
          $fatal(1, "six pairs took %d clocks", fill_time[i] - fill_time[i-6]);
      end
    end
  endtask

  // Fresh pair ends a fill; afterwards the running clock must stay gap free.
  task automatic recover;
    begin
      forbid_after_real = 1;
      send_pair(200);
      drain();
      clocks(3 * FRAME);
    end
  endtask

  task automatic no_output(input integer n);
    integer start_words;
    begin
      start_words = words_out;
      repeat (n) begin
        @(negedge clk);
        if (out_valid !== 1'b0 || words_out != start_words)
          $fatal(1, "output while none is due, cycle %d", now());
      end
    end
  endtask

  task automatic reset_dut;
    begin
      @(negedge clk);
      resetn = 0;
      forbid_fill = 0;
      forbid_after_real = 0;
      out_ready = 1;
      clocks(8);
      resetn = 1;
      clocks(4);
    end
  endtask

  // Consume the left word of the next pair, then stall before the right.
  task automatic stall_mid_pair;
    integer guard;
    reg done;
    begin
      done = 0;
      guard = 0;
      while (!done) begin
        @(posedge clk);
        done = out_valid && out_ready && out_id == 0;
        guard = guard + 1;
        if (guard > 3 * FRAME) $fatal(1, "no left word to stall behind");
      end
      @(negedge clk);
      out_ready = 0;
    end
  endtask

  // The next left can arrive while a clean pair still waits for its
  // silence slot. Vary subsequent receiver periods: follow the input,
  // rather than continuing to generate a fixed 48 kHz output clock.
  task automatic check_live_delay;
    integer anchor, delay_ticks, i, period, first;
    begin
      bclk_stop(0);
      wait_fills(fills + 3);
      first = fill_time[fills-1];
      bclk_start();
      send_pair(10);
      anchor = right_accept_time;
      forbid_after_real = 1;
      for (i = 0; i < 12; i = i+1) begin
        send_left(1);
        while (rd != wr-1 && now() - anchor < FRAME) clocks(1);
        if (rd != wr-1) $fatal(1, "pending pair did not drain");
        if (i == 0) begin
          if (live_start - first < 520 || live_start - first > 521)
            $fatal(1, "first live step %d", live_start - first);
          delay_ticks = live_start - anchor;
        end else if (live_start - anchor != delay_ticks)
          $fatal(1, "live delay changed from %d to %d", delay_ticks, live_start - anchor);
        period = i[0] ? 518 : 524;
        while (now() < anchor + period - 1) clocks(1);
        send_right(1);
        if (right_accept_time - anchor != period) $fatal(1, "receiver backpressured");
        anchor = right_accept_time;
      end
      drain();
    end
  endtask

  integer n, k, base, stop_time, predicted, hold_time;
  reg buffered;  // whole fresh pair taken before a stalled output was released

  initial begin
    reset_dut();

    // No silence before the first complete real pair.
    seq = 1000;
    no_output(4 * FRAME);
    start_clock();
    orphan_right();
    no_output(2 * FRAME);
    lose_left();
    no_output(100);
    bclk_stop(0);
    no_output(4 * FRAME);
    bclk_start();
    orphan_right();
    no_output(2 * FRAME);

    // Live capture at frame rate through more than one AES3 block.
    seq = 0;
    for (n = 0; n < 200; n = n + 1) begin
      forbid_fill = 1;
      send_left(1);
      if (n < 4) no_output(250);
      else clocks(258);
      send_right(1);
      clocks(20);
      if (rd != wr) $fatal(1, "live pair %d delayed", n);
      clocks(238);
    end

    // Receiver quiet or unknown channel IDs with BCLK running: no silence.
    send_word(3'd2, 32'h1234567a, 0);
    send_word(3'd7, 32'habcdef0b, 0);
    no_output(4 * FRAME);
    send_pair(200);
    drain();

    // A pause below the 32-clock timeout is not a loss, even with fill overdue.
    no_output(2 * FRAME);
    for (n = 0; n < 8; n = n + 1) begin
      @(posedge bclk);
      @(negedge bclk);
      bclk_run = 0;
      clocks(16);  // plus one BCLK period before the next falling edge
      bclk_run = 1;
      no_output(100);
    end
    if (fills != 0) $fatal(1, "silence while BCLK running");

    // Loss right after a pair: first silence one frame after that pair.
    send_pair(200);
    drain();
    base = fills;
    bclk_stop(0);
    wait_fills(base + 1);
    k = fill_time[base] - right_accept_time;
    if (k < 515 || k > 535) $fatal(1, "first silence %d clocks after last pair", k);
    // Prolonged loss, 960 frames and more, spanning several AES3 blocks.
    clocks(501000);
    if (fills - base < 960 || fills - base > 963)
      $fatal(1, "%d silence pairs over 960 frames", fills - base);
    check_cadence(base, fills - 1);

    // Time alone cannot establish freshness. An orphan right, a malformed
    // pair and a single complete pair must not exhaust the guard.
    start_clock();
    orphan_right();
    lose_left();
    send_word(3'd2, 32'h1234567a, 0);
    orphan_right();
    stale_pair();
    n = fills;
    wait_fills(n + 4);
    stale_pair();
    wait_fills(n + 7);
    check_cadence(base, fills - 1);
    recover();

    // A second loss during the drain starts a new two-pair guard.
    bclk_stop(1);
    clocks(2 * FRAME);
    start_clock();
    stale_pair();
    lose_left();
    bclk_stop(0);
    clocks(2 * FRAME);
    start_clock();
    orphan_right();
    stale_pair();
    stale_pair();
    recover();

    // Loss detected when the frame is already overdue: fill at detection only,
    // then paced, with no catch-up for the quiet frames. Parked high.
    for (n = 0; n < 2; n = n + 1) begin
      forbid_fill = 1;
      clocks(5 * FRAME + 77 * n);
      base = fills;
      bclk_stop(n[0]);
      wait_fills(base + 1);
      k = fill_time[base] - last_fall;
      if (k < 32 || k > 52) $fatal(1, "loss detected %d clocks after last BCLK fall", k);
      wait_fills(base + 8);
      check_cadence(base, fills - 1);
      bclk_start();
      recover();
    end

    // Left without right, clock loss, then the stale right: neither appears.
    base = fills;
    lose_left();
    bclk_stop(0);
    wait_fills(base + 3);
    bclk_start();
    orphan_right();
    wait_fills(base + 6);
    check_cadence(base, fills - 1);
    recover();
    // Same, but the stale left must not join a right that follows much later.
    lose_left();
    bclk_stop(1);
    clocks(100);
    bclk_start();
    orphan_right();
    clocks(3 * FRAME);
    recover();

    // A left waiting across silence deadlines with the clock back is kept.
    base = fills;
    bclk_stop(0);
    wait_fills(base + 2);
    bclk_start();
    n = fills;
    send_left(1);
    wait_fills(n + 3);
    forbid_after_real = 1;
    send_right(1);
    drain();
    clocks(3 * FRAME);

    // Silence left word stalled for many frames: held, never queued up.
    base = fills;
    bclk_stop(0);
    wait_fills(base + 2);
    clocks(20);
    out_ready = 0;
    clocks(7 * FRAME);
    if (out_valid !== 1'b1 || out_id !== 8'd0 || out_data[31:4] !== 0)
      $fatal(1, "stalled silence word not presented");
    n = fills;
    out_ready = 1;
    clocks(200);
    if (fills - n < 1 || fills - n > 2)
      $fatal(1, "%d silence pairs burst after stall", fills - n);
    wait_fills(n + 3);
    n = fills;
    wait_fills(n + 8);
    check_cadence(n - 1, fills - 1);

    // Stall inside a silence pair while the clock and capture come back.
    stall_mid_pair();
    clocks(4 * FRAME);
    bclk_start();
    forbid_after_real = 1;
    n = fills;
    fork
      send_pair(200);
      begin
        clocks(3 * FRAME);
        buffered = accepted == wr && wr - rd == 2;
        out_ready = 1;
      end
    join
    drain();
    clocks(3 * FRAME);
    if (buffered && fills != n) $fatal(1, "silence queued ahead of returned capture");

    // Stalled silence left word, capture returns before anything is consumed:
    // at most the already offered pair precedes it.
    base = fills;
    bclk_stop(0);
    wait_fills(base + 1);
    clocks(20);
    out_ready = 0;
    clocks(3 * FRAME);
    bclk_start();
    forbid_after_real = 1;
    n = fills;
    fork
      send_pair(200);
      begin
        clocks(3 * FRAME);
        buffered = accepted == wr && wr - rd == 2;
        out_ready = 1;
      end
    join
    drain();
    clocks(3 * FRAME);
    if (buffered && fills != n + 1) $fatal(1, "%d silence pairs queued under stall", fills - n);

    // Draining while a real left is stalled cannot overwrite either word.
    out_ready = 0;
    send_pair(20);
    bclk_stop(1);
    clocks(2 * FRAME);
    bclk_start();
    out_ready = 1;
    drain();
    recover();

    // Stall inside a real pair across a clock loss: finish it, then fill.
    forbid_fill = 1;
    out_ready = 0;
    send_pair(200);
    fork
      stall_mid_pair();
      begin
        clocks(5);
        out_ready = 1;
      end
    join
    bclk_stop(0);
    clocks(5 * FRAME);
    if (rd != wr - 1) $fatal(1, "real right word not held");
    base = fills;
    out_ready = 1;
    drain();
    clocks(200);
    if (fills - base > 1) $fatal(1, "silence burst after real pair stall");
    wait_fills(base + 3);
    bclk_start();
    recover();

    // Backpressure on live capture loses and reorders nothing.
    forbid_fill = 1;
    out_ready = 0;
    fork
      begin
        send_pair(20);
        send_pair(20);
        send_pair(20);
      end
      begin
        clocks(700);
        out_ready = 1;
      end
    join
    drain();

    // Real pair completing around a silence deadline: the pair stays whole and
    // no silence follows it.
    for (k = -12; k <= 4; k = k + 1) begin
      base = fills;
      bclk_stop(k[0]);
      wait_fills(base + 2);
      predicted = fill_time[fills-1] + 520;
      bclk_start();
      forbid_after_real = 1;
      send_left(1);
      while (now() < predicted + k) @(negedge clk);
      send_right(1);
      drain();
      clocks(2 * FRAME);
    end

    check_live_delay();

    // A second stop must not erase a complete pair waiting for its slot.
    bclk_stop(1);
    wait_fills(fills + 2);
    bclk_start();
    send_pair(10);
    bclk_stop(0);
    drain();
    wait_fills(fills + 2);
    bclk_start();
    recover();

    // Repeated losses of assorted length and phase.
    for (n = 0; n < 40; n = n + 1) begin
      forbid_fill = 0;
      forbid_after_real = 0;
      send_pair(100 + n);
      drain();
      if (n[0]) lose_left();
      base = fills;
      stop_time = now();
      bclk_stop(n[1]);
      clocks(60 + 97 * (n % 17));
      hold_time = now() - stop_time;
      if (fills - base > hold_time / 520 + 1)
        $fatal(1, "%d silence pairs in %d clocks", fills - base, hold_time);
      bclk_start();
      if (n[0]) orphan_right();
      recover();
    end

    // Reset while silence is stalled mid pair and BCLK is stopped.
    base = fills;
    bclk_stop(0);
    wait_fills(base + 1);
    stall_mid_pair();
    clocks(2 * FRAME);
    reset_dut();
    no_output(4 * FRAME);
    // Reset drops a waiting left word and restarts the AES3 block.
    start_clock();
    lose_left();
    clocks(10);
    reset_dut();
    orphan_right();
    no_output(2 * FRAME);
    send_pair(200);
    drain();
    // Reset with a real pair offered but not taken.
    out_ready = 0;
    send_pair(200);
    clocks(20);
    reset_dut();
    clocks(40);
    bclk_stop(0);
    no_output(4 * FRAME);
    bclk_start();
    send_pair(200);
    drain();
    base = fills;
    bclk_stop(0);
    wait_fills(base + 200);
    check_cadence(base, fills - 1);

    $display("AX CAPTURE SILENCE PASS");
    $finish;
  end

  initial begin
    #200000000;
    $fatal(1, "timeout");
  end
endmodule
