`timescale 1ns / 1ps

/*
 * Integration test for stereo capture and the exact encrypted Xilinx
 * i2s_receiver_v1_0_2 used by the Vivado 2018.3 generated design, followed
 * by audio_capture_silence feeding a simulated capture formatter.
 */
module audio_clock_i2s_rx_tb;
  localparam [31:0] FIRST_PAIR = 32'h8000_7fff;
  localparam real ADAU_DATA_DELAY_NS = 40.0;

  reg fclk_in = 1'b0;
  reg raw_bclk = 1'b0;
  reg raw_lrclk = 1'b1;
  reg raw_sdata = 1'b0;
  reg bridge_resetn = 1'b0;

  reg axi_clk = 1'b0;
  reg axi_resetn = 1'b0;
  reg axi_awvalid = 1'b0;
  wire axi_awready;
  reg [7:0] axi_awaddr = 8'b0;
  reg axi_wvalid = 1'b0;
  wire axi_wready;
  reg [31:0] axi_wdata = 32'b0;
  wire axi_bvalid;
  reg axi_bready = 1'b0;
  wire [1:0] axi_bresp;
  reg axi_arvalid = 1'b0;
  wire axi_arready;
  reg [7:0] axi_araddr = 8'b0;
  wire axi_rvalid;
  reg axi_rready = 1'b0;
  wire [31:0] axi_rdata;
  wire [1:0] axi_rresp;

  wire divided_bclk;
  wire bridge_mclk;
  wire bridge_mreset;
  wire receiver_lrclk;
  wire receiver_sdata;
  wire receiver_irq;
  wire [31:0] axis_tdata;
  wire [2:0] axis_tid;
  wire axis_tvalid;
  wire axis_tready;

  wire [31:0] fmt_tdata;
  wire [7:0] fmt_tid;
  wire fmt_tvalid;
  wire fmt_tready;

  integer checked_pairs = 0;
  integer next_pair = 0;
  reg checking = 0;

  audio_clock bridge (
    .bclk_in(raw_bclk),
    .fclk_in(fclk_in),
    .lrclk_in(raw_lrclk),
    .resetn(bridge_resetn),
    .sdata_in(raw_sdata),
    .bclk_out(divided_bclk),
    .mclk_out(bridge_mclk),
    .mreset_out(bridge_mreset),
    .tx_lrclk_out(),
    .rx_lrclk_out(receiver_lrclk),
    .rx_sdata_out(receiver_sdata)
  );

  zz9000_ps_i2s_receiver_0_0 receiver (
    .s_axi_ctrl_aclk(axi_clk),
    .s_axi_ctrl_aresetn(axi_resetn),
    .aud_mclk(bridge_mclk),
    .aud_mrst(bridge_mreset),
    .m_axis_aud_aclk(axi_clk),
    .m_axis_aud_aresetn(axi_resetn),
    .s_axi_ctrl_awvalid(axi_awvalid),
    .s_axi_ctrl_awready(axi_awready),
    .s_axi_ctrl_awaddr(axi_awaddr),
    .s_axi_ctrl_wvalid(axi_wvalid),
    .s_axi_ctrl_wready(axi_wready),
    .s_axi_ctrl_wdata(axi_wdata),
    .s_axi_ctrl_bvalid(axi_bvalid),
    .s_axi_ctrl_bready(axi_bready),
    .s_axi_ctrl_bresp(axi_bresp),
    .s_axi_ctrl_arvalid(axi_arvalid),
    .s_axi_ctrl_arready(axi_arready),
    .s_axi_ctrl_araddr(axi_araddr),
    .s_axi_ctrl_rvalid(axi_rvalid),
    .s_axi_ctrl_rready(axi_rready),
    .s_axi_ctrl_rdata(axi_rdata),
    .s_axi_ctrl_rresp(axi_rresp),
    .irq(receiver_irq),
    .lrclk_in(receiver_lrclk),
    .sclk_in(divided_bclk),
    .sdata_0_in(receiver_sdata),
    .m_axis_aud_tdata(axis_tdata),
    .m_axis_aud_tid(axis_tid),
    .m_axis_aud_tvalid(axis_tvalid),
    .m_axis_aud_tready(axis_tready)
  );

  audio_capture_silence silence (
    .clk(axi_clk), .resetn(axi_resetn), .codec_bclk(raw_bclk),
    .rx_data(axis_tdata), .rx_id(axis_tid), .rx_valid(axis_tvalid),
    .rx_ready(axis_tready), .out_data(fmt_tdata), .out_id(fmt_tid),
    .out_valid(fmt_tvalid), .out_ready(fmt_tready)
  );

  // The actual S2MM buffer waits for VALID before raising READY. It
  // releases eight stereo pairs per transaction to the data mover.
  wire dma_valid, dma_last;
  wire [31:0] dma_data;
  wire [3:0] dma_id;
  audio_formatter_v1_0_0_s2mm_buffer formatter (
    .axis_clk(axi_clk), .axis_resetn(axi_resetn), .start_dma(1'b1),
    .no_of_valid_channels(4'd2), .pcm_data_width(3'd1),
    .s_axis_tvalid(fmt_tvalid), .s_axis_tid(fmt_tid),
    .s_axis_wdata(fmt_tdata), .s_axis_tready(fmt_tready),
    .m_axis_tvalid(dma_valid), .m_axis_tdata(dma_data),
    .m_axis_tid(dma_id), .m_axis_tlast(dma_last), .m_axis_tready(1'b1),
    .start_command_generation()
  );

  reg [31:0] expected [0:31];
  integer accepted = 0, drained = 0;
  always @(posedge axi_clk) begin
    if (fmt_tvalid && fmt_tready) begin
      if (accepted - drained >= 32) $fatal(1, "formatter stopped draining");
      expected[accepted % 32] = fmt_tdata;
      accepted = accepted + 1;
    end
    if (axi_resetn && dma_valid) begin
      if (drained >= accepted || dma_data !== expected[drained % 32] ||
          dma_id !== drained % 2 || dma_last !== (drained % 16 == 15))
        $fatal(1, "bad formatter output at beat %d: %h id=%h last=%b",
               drained, dma_data, dma_id, dma_last);
      drained = drained + 1;
    end
  end

  // Observe the actual Xilinx subframes across a mid-slot clock loss.
  // Short bins let this bench cover complete bins within the 50 us gap.
  reg [12:0] probe_control = 0;
  wire [31:0] probe_data;
  audio_capture_probe #(.BIN_TICKS(250)) probe (
    .clk(axi_clk), .resetn(axi_resetn), .codec_bclk(raw_bclk),
    .codec_reset_n(bridge_resetn), .rx_data(axis_tdata), .rx_id({5'b0, axis_tid}),
    .rx_valid(axis_tvalid), .rx_ready(axis_tready), .rx_irq(1'b0),
    .tx_irq(1'b0), .control(probe_control), .readback(probe_data)
  );

  task automatic check_trace;
    integer age, bin_count, pairs_before, pairs_after, stopped;
    begin
      @(negedge axi_clk);
      probe_control = 13'h1800;
      @(negedge axi_clk);
      if (probe_data[31:15] !== {16'h4158, 1'b1}) $fatal(1, "probe not frozen");
      bin_count = probe_data[11:0];
      pairs_before = 0;
      pairs_after = 0;
      stopped = 0;
      for (age = 0; age < bin_count; age = age+1) begin
        probe_control = 13'h1000 | age;
        @(negedge axi_clk);
        if (!probe_data[13:0] && pairs_after > 32) begin
          if (probe_data[21:14] == 0) stopped = stopped + 1;
        end else if (stopped)
          pairs_before = pairs_before + probe_data[21:14];
        else
          pairs_after = pairs_after + probe_data[21:14];
      end
      if (pairs_before < 36 || pairs_after < 36 || stopped < 2)
        $fatal(1, "probe: before=%d stopped=%d after=%d", pairs_before, stopped, pairs_after);
    end
  endtask

  always #5 fclk_in = ~fclk_in;
  always #20 axi_clk = ~axi_clk;

  function automatic [31:0] pattern(input integer n);
    if (n == 0)
      pattern = FIRST_PAIR;
    else if (n == 17)
      pattern = 32'h7fff_8000;
    else
      pattern = {16'h0001 << (n-1), 16'hfffe << (16-n)};
  endfunction

  task automatic axi_write(
    input reg [7:0] address,
    input reg [31:0] data
  );
    reg address_done;
    reg data_done;
    begin
      @(negedge axi_clk);
      axi_awaddr = address;
      axi_awvalid = 1'b1;
      axi_wdata = data;
      axi_wvalid = 1'b1;
      axi_bready = 1'b1;
      address_done = 1'b0;
      data_done = 1'b0;

      while (!address_done || !data_done) begin
        @(posedge axi_clk);
        if (axi_awvalid && axi_awready)
          address_done = 1'b1;
        if (axi_wvalid && axi_wready)
          data_done = 1'b1;
        @(negedge axi_clk);
        if (address_done)
          axi_awvalid = 1'b0;
        if (data_done)
          axi_wvalid = 1'b0;
      end

      while (!axi_bvalid)
        @(posedge axi_clk);
      if (axi_bresp != 2'b00)
        $fatal(1, "AXI write response %02b", axi_bresp);
      @(negedge axi_clk);
      axi_bready = 1'b0;
    end
  endtask

  reg restart_window = 0;

  task automatic send_bits(input integer bits, input reg [31:0] pair);
    integer i;
    reg [63:0] frame;
    begin
      // I2S: the first bit following a WS edge is the old slot's last
      // padding bit. Nonzero padding catches incorrect slot selection.
      frame = restart_window ? 64'd0 :
              {1'b1, pair[31:16], 15'h5555, 1'b1, pair[15:0], 15'h2aaa};
      for (i = 0; i < bits; i = i+1) begin
        #162.760 raw_bclk = 1'b1;
        #162.760 raw_bclk = 1'b0;
        raw_lrclk <= #(ADAU_DATA_DELAY_NS) i >= 32;
        raw_sdata <= #(ADAU_DATA_DELAY_NS) frame[63-i];
      end
    end
  endtask

  // A stop voids an unmatched left. The first two complete receiver pairs
  // after restart must be drained; all later pairs must arrive in order.
  reg [55:0] raw_fifo [0:7];
  time raw_arrival [0:7];
  integer raw_wr = 0;
  integer raw_rd = 0;
  reg [27:0] raw_left;
  reg raw_have_left = 0;
  realtime last_fall = 0;
  reg recovering = 0;
  integer drain_pairs = 0;

  always @(negedge raw_bclk) begin
    if (last_fall != 0 && $realtime - last_fall > 2000) begin
      raw_have_left = 0;
      recovering = 1;
      drain_pairs = 2;
    end
    last_fall = $realtime;
  end

  always @(posedge axi_clk) begin
    if (axi_resetn && axis_tvalid && axis_tready) begin
      if (axis_tid === 0) begin
        raw_left = axis_tdata[31:4];
        raw_have_left = 1;
      end else if (axis_tid === 1) begin
        if (raw_have_left && drain_pairs != 0)
          drain_pairs = drain_pairs - 1;
        else if (raw_have_left) begin
          if (raw_wr - raw_rd >= 4) $fatal(1, "real pairs not forwarded");
          raw_fifo[raw_wr % 8] = {raw_left, axis_tdata[31:4]};
          raw_arrival[raw_wr % 8] = $time;
          raw_wr = raw_wr + 1;
        end
        raw_have_left = 0;
      end else
        $fatal(1, "bad channel %d", axis_tid);
    end
  end

  integer ticks = 0;
  integer pairs_out = 0;
  integer fill_out = 0;
  integer pair_start = 0;
  integer prev_start = -1;
  // Current run of consecutive silent pairs.
  integer run_pairs = 0;
  integer run_first = 0;
  integer run_last = 0;
  reg prev_fill = 0;
  integer joins = 0;
  integer first_live_step, next_live_step;
  reg after_join = 0;
  reg is_fill;
  reg want_right = 0;
  reg waiting = 0;
  reg [39:0] waiting_word;
  reg [31:0] out_left;
  reg [31:0] last_pcm;

  always @(posedge axi_clk) begin
    ticks = ticks + 1;
    if (axi_resetn) begin
      if (fmt_tvalid !== 1'b0 && fmt_tvalid !== 1'b1)
        $fatal(1, "output valid unknown");
      if (waiting && (!fmt_tvalid || {fmt_tid, fmt_tdata} !== waiting_word))
        $fatal(1, "output changed under backpressure");
      if (fmt_tvalid && !waiting && !want_right) begin
        pair_start = ticks;
        // A live zero may arrive while a fill is in flight. Only a pair
        // accepted before this left was offered can supply its payload.
        is_fill = raw_rd == raw_wr || raw_arrival[raw_rd % 8] >= $time;
      end
      waiting = fmt_tvalid && !fmt_tready;
      waiting_word = {fmt_tid, fmt_tdata};

      if (fmt_tvalid && fmt_tready) begin
        if (fmt_tid !== {7'd0, want_right})
          $fatal(1, "output channel %h, expected %d", fmt_tid, want_right);
        if (!want_right) begin
          if (fmt_tdata[3:0] !== (pairs_out % 192 == 0 ? 4'd1 : 4'd2))
            $fatal(1, "left preamble %h in pair %d", fmt_tdata[3:0], pairs_out);
          out_left = fmt_tdata;
        end else begin
          last_pcm = {out_left[27:12], fmt_tdata[27:12]};
          if (fmt_tdata[3:0] !== 4'd3)
            $fatal(1, "right preamble %h in pair %d", fmt_tdata[3:0], pairs_out);

          if (is_fill) begin
            if ({out_left[31:4], fmt_tdata[31:4]} !== 56'd0)
              $fatal(1, "pair %d is neither received nor silent: %h %h",
                     pairs_out, out_left, fmt_tdata);
            if (pairs_out == fill_out) $fatal(1, "silence before first real pair");
            if (!recovering && $realtime - last_fall < 1280)
              $fatal(1, "silence inserted while the codec clock runs");
            fill_out = fill_out + 1;
            if (run_pairs == 0) run_first = pair_start;
            run_last = pair_start;
            run_pairs = run_pairs + 1;
          end else begin
            if ({out_left[31:4], fmt_tdata[31:4]} !== raw_fifo[raw_rd % 8])
              $fatal(1, "live pair %d mismatch: %h %h", raw_rd, out_left, fmt_tdata);
            raw_rd = raw_rd + 1;
            recovering = 0;
            run_pairs = 0;
          end

          // Loss detection can delay the first fill. Returning data must
          // replace a scheduled fill, without compressing the NEXT step.
          if (is_fill && (pair_start - prev_start > 600 || pair_start - prev_start < 505))
            $fatal(1, "silence pacing: %d clocks before pair %d",
                   pair_start - prev_start, pairs_out);
          if (prev_fill && !is_fill) begin
            first_live_step = pair_start - prev_start;
            if (first_live_step < 520 || first_live_step > 521)
              $fatal(1, "handoff after %d clocks at pair %d", first_live_step, pairs_out);
            after_join = 1;
          end else if (after_join) begin
            next_live_step = pair_start - prev_start;
            if (is_fill || next_live_step < 515 || next_live_step > 525)
              $fatal(1, "second live pair after %d clocks", next_live_step);
            joins = joins + 1;
            after_join = 0;
          end
          prev_start = pair_start;
          prev_fill = is_fill;
          pairs_out = pairs_out + 1;

          if (!checking && {out_left[27:12], fmt_tdata[27:12]} === FIRST_PAIR)
            checking = 1;
          if (checking) begin
            if ({out_left[27:12], fmt_tdata[27:12]} !== pattern(next_pair))
              $fatal(1, "pair %d: got %h %h, expected %h", next_pair,
                     out_left[27:12], fmt_tdata[27:12], pattern(next_pair));
            checked_pairs = checked_pairs + 1;
            next_pair = (next_pair + 1) % 18;
          end
        end
        want_right = !want_right;
      end
    end
  end

  task automatic check_stream;
    integer n;
    begin
      repeat (10) send_bits(64, 32'h2468_ace1);
      for (n = 0; n < 44; n = n+1)
        send_bits(64, pattern(n % 18));
      if (checked_pairs < 36)
        $fatal(1, "only %d complete stereo pairs", checked_pairs);
      checking = 0;
      next_pair = 0;
      checked_pairs = 0;
    end
  endtask

  // The normal scoreboard trusts the receiver until FIRST_PAIR. Here the
  // source is known silent from the very first returning edge, including
  // padding. Look at individual beats, even an orphan before the first pair.
  // Distinct channels make a word stitched across a stop recognizable.
  localparam [31:0] RESTART_MARKER = 32'hf818_fe55;
  integer serial_edges, raw_beats, fmt_beats, raw_bad, fmt_bad;
  reg [31:0] first_raw;
  reg [15:0] first_bad_pcm;
  reg first_bad_channel, serial_leak;

  always @(posedge divided_bclk) begin
    if (restart_window) begin
      // On the first returning edge the bridge can park SCLK high and
      // clear SDATA in the same delta cycle. Inspect the settled value.
      #1;
      serial_edges = serial_edges + 1;
      if (receiver_sdata !== 1'b0) serial_leak = 1;
    end
  end

  always @(posedge axi_clk) begin
    if (restart_window && axis_tvalid && axis_tready) begin
      if (raw_beats < 2) first_raw = {first_raw[15:0], axis_tdata[27:12]};
      if (axis_tdata[27:12] !== 16'd0) raw_bad = raw_bad + 1;
      raw_beats = raw_beats + 1;
    end
    if (restart_window && fmt_tvalid && fmt_tready) begin
      // Paced zeros can precede the first receiver pair.
      if (fmt_tdata[27:12] !== 16'd0) begin
        if (fmt_bad == 0) begin
          first_bad_pcm = fmt_tdata[27:12];
          first_bad_channel = fmt_tid[0];
        end
        fmt_bad = fmt_bad + 1;
      end
      fmt_beats = fmt_beats + 1;
    end
  end

  task automatic silent_restart(input integer frames);
    begin
      raw_sdata = 0;
      serial_edges = 0;
      raw_beats = 0;
      fmt_beats = 0;
      first_raw = 0;
      first_bad_pcm = 0;
      first_bad_channel = 0;
      serial_leak = 0;
      raw_bad = 0;
      fmt_bad = 0;
      restart_window = 1;
      repeat (frames) send_bits(64, 32'd0);
      @(negedge axi_clk);
      restart_window = 0;
    end
  endtask

  // Reproduce the A4000 trace with one complete clockless bin. The 53-bit
  // stop gives 12214 falls in bin 0. Return at tick 21822 gives 9606 in
  // bin 2. Count formatter handshakes, independently of the probe RTL.
  task automatic check_handoff(input integer return_tick);
    integer bin_no, before_pairs, before_joins, count;
    begin
      repeat (14) send_bits(64, RESTART_MARKER);
      @(negedge axi_clk);
      before_pairs = pairs_out;
      before_joins = joins;
      fork
        begin
          for (bin_no = 1; bin_no <= 4; bin_no = bin_no + 1) begin
            repeat (100000) @(negedge axi_clk);
            count = pairs_out - before_pairs;
            if (count != 192 * bin_no)
              $fatal(1, "return at %d: %d pairs in %d bins", return_tick, count, bin_no);
          end
        end
        begin
          repeat (190) send_bits(64, RESTART_MARKER);
          send_bits(53, RESTART_MARKER);
        end
        begin
          repeat (200000 + return_tick) @(negedge axi_clk);
          silent_restart(350);
        end
      join
      if (joins != before_joins + 1 || serial_leak || fmt_bad || !raw_bad)
        $fatal(1, "bad silent restart at tick %d", return_tick);
      $display("RX handoff tick=%0d pairs=%0d steps=%0d,%0d", return_tick,
               count, first_live_step, next_live_step);
    end
  endtask

  task automatic sweep_restarts;
    integer pos, before_joins;
    reg [63:0] serial_mask, raw_mask, fmt_mask;
    begin
      // Do not reset the bridge, receiver or DMA between interruptions.
      for (pos = 0; pos < 64; pos = pos + 1) begin
        before_joins = joins;
        repeat (12) send_bits(64, RESTART_MARKER);
        send_bits(pos + 1, RESTART_MARKER);
        #50003;
        @(negedge axi_clk);
        if (raw_wr == 0 || {raw_fifo[(raw_wr-1) % 8][51:36],
                            raw_fifo[(raw_wr-1) % 8][23:8]} !== RESTART_MARKER)
          $fatal(1, "receiver not primed before stop at bit %0d", pos);

        silent_restart(12);
        if (serial_edges < 128 || raw_beats < 8 || fmt_beats < 8)
          $fatal(1, "no relock at bit %0d: edges=%0d raw=%0d fmt=%0d",
                 pos, serial_edges, raw_beats, fmt_beats);
        serial_mask[pos] = serial_leak;
        raw_mask[pos] = raw_bad != 0;
        fmt_mask[pos] = fmt_bad != 0;
        $display("RX restart bit=%0d serial_leak=%b raw=%h raw_bad=%0d fmt_bad=%0d first_bad=%h id=%0d",
                 pos, serial_leak, first_raw, raw_bad, fmt_bad, first_bad_pcm, first_bad_channel);

        // Silence forever would also hide the transient. Require both
        // channels of a different live marker after every interruption.
        repeat (8) send_bits(64, 32'h369c_a5f0);
        if (joins != before_joins + 1 || last_pcm !== 32'h369c_a5f0)
          $fatal(1, "stereo did not resume at bit %0d: %h", pos, last_pcm);
      end
      // Report every bad position, not just the first one.
      $display("RX restart masks serial=%h raw=%h fmt=%h", serial_mask, raw_mask, fmt_mask);
      // Raw data is the stimulus to the guard, not the recorder output.
      if (serial_mask || fmt_mask)
        $fatal(1, "nonzero PCM escaped after silent restart");
      $display("STEREO RX RESTART PASS");
    end
  endtask

  integer mark, return_tick;
  initial begin
    repeat (8) @(posedge fclk_in);
    bridge_resetn = 1'b1;
    repeat (8) @(posedge axi_clk);
    axi_resetn = 1'b1;
    repeat (8) @(posedge axi_clk);
    axi_write(8'h08, 32'h00000001);
    if ($value$plusargs("HANDOFF_%d", return_tick)) begin
      check_handoff(return_tick);
      $finish;
    end
    if ($test$plusargs("RESTART_SWEEP")) begin
      sweep_restarts();
      $finish;
    end
    // A left word without its right word must not start any output.
    send_bits(45, 32'h4321_9876);
    #100000;
    if (pairs_out != 0 || want_right)
      $fatal(1, "output before the first real pair");

    check_stream();
    mark = fill_out;
    send_bits(13, 32'h4321_9876);
    #50003;
    check_stream();
    if (fill_out - mark < 2)
      $fatal(1, "no silence across the short clock loss");

    // Stop for 2 ms inside a right slot, leaving an unmatched left word.
    repeat (4) send_bits(64, 32'h1357_9bdf);
    send_bits(45, 32'h4321_9876);
    #2000000;
    if (run_pairs < 94 || run_pairs > 98)
      $fatal(1, "%d silent pairs in 2 ms", run_pairs);
    // 48 kHz from 25 MHz is 3125 clocks per 6 pairs.
    mark = (run_last - run_first)*6 - (run_pairs - 1)*3125;
    if (mark < -60 || mark > 60)
      $fatal(1, "silence rate: %d pairs over %d clocks",
             run_pairs, run_last - run_first);
    check_stream();

    mark = fill_out;
    #200000;
    if (fill_out - mark < 8)
      $fatal(1, "silence did not continue after the last stream");

    if (raw_rd != raw_wr)
      $fatal(1, "%d real pairs never reached the formatter", raw_wr - raw_rd);
    if (pairs_out <= 192)
      $fatal(1, "AES3 block wrap not exercised");
    if (accepted - drained >= 16)
      $fatal(1, "formatter has an undelivered transaction");
    check_trace();
    $display("STEREO RX PASS before and after codec restart: %d formatter beats", drained);
    $finish;
  end

  initial begin
    #60000000;
    $fatal(1, "timeout");
  end
endmodule
