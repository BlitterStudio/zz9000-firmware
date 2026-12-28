`timescale 1ns / 1ps

/*
 * Two production Xilinx I2S transmitters clocked by audio_clock: the one
 * under test takes the bridge's predicted LRCLK, the reference takes an ideal
 * boundary-aligned LRCLK.  Each has its own AXIS source of known words,
 * framed like the audio formatter's AES3 stream, and each serial output is
 * decoded by a model of the ADAU1701 input port: INPUT_BCLK is bclk_out,
 * INPUT_LRCLK is the codec's own OUTPUT_LRCLK, I2S with 16 bit clocks per
 * channel, sampled on the rising edge with 10 ns setup and hold.  Only the
 * bridge's ports are observed.
 *
 * One run sweeps the codec's LRCLK delay and the pad skew, stopping the codec
 * clocks mid-frame and restarting them at another frame phase between points.
 * The raw BCLK period is not a multiple of FCLK0, so the FCLK0 phase also
 * walks across its whole 10 ns range within every frame.  The model measures
 * the cores' launch timing, not routed path delays.
 *
 * Negative controls: +LATE_SETUP delays SDATA into the setup window and
 * expects the decoder to flag it; +DISCONNECT_TX_SCLK holds the serial clock
 * of the transmitter under test and expects it to stop consuming audio.
 */
module audio_clock_i2s_tx_tb;
  localparam real RAW_HALF_NS = 162.760417;  // 3.072 MHz
  localparam real FRAME_NS = 128.0 * RAW_HALF_NS;
  localparam integer ACQUIRE_FRAMES = 5;
  localparam integer CHECK_FRAMES = 12;
  localparam integer MIN_PAIRS = 6;
  localparam integer POINTS = 15;

  reg fclk_in = 1'b0;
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

  reg tx_valid = 1'b0;
  wire dut_ready;
  wire ref_ready;
  integer dut_index = 0;
  integer ref_index = 0;

  // Codec model
  reg codec_run = 1'b0;
  reg codec_framed = 1'b0;
  reg codec_bclk = 1'b0;
  reg codec_lrclk = 1'b1;
  reg ideal_lrclk = 1'b1;
  integer codec_count = 0;
  integer lrclk_falls = 0;
  real lrclk_delay_ns = 0.0;
  real bclk_pad_delay_ns = 0.0;
  real lrclk_in_delay_ns = 0.5;
  real sdata_pad_delay_ns = 0.0;
  real late_sdata_ns = 0.0;

  reg dut_bclk = 1'b0;
  reg dut_lrclk = 1'b1;
  reg input_glitch = 1'b0;
  wire bridge_lrclk = dut_lrclk & ~input_glitch;

  wire bclk_out;
  wire mclk_out;
  wire mreset_out;
  wire tx_lrclk_out;
  wire dut_sdata;
  wire ref_sdata;
  reg disconnect_tx_sclk = 1'b0;
  wire dut_sclk = disconnect_tx_sclk ? 1'b0 : bclk_out;

  reg codec_in_bclk = 1'b0;
  reg codec_in_sdata = 1'b0;
  reg codec_in_ref_sdata = 1'b0;

  audio_clock bridge (
    .bclk_in(dut_bclk), .fclk_in(fclk_in), .lrclk_in(bridge_lrclk),
    .resetn(bridge_resetn), .sdata_in(1'b0), .bclk_out(bclk_out),
    .mclk_out(mclk_out), .mreset_out(mreset_out), .tx_lrclk_out(tx_lrclk_out),
    .rx_lrclk_out(), .rx_sdata_out()
  );

  zz9000_ps_i2s_transmitter_0_0 dut_transmitter (
    .s_axi_ctrl_aclk(axi_clk), .s_axi_ctrl_aresetn(axi_resetn),
    .aud_mclk(mclk_out), .aud_mrst(mreset_out),
    .s_axis_aud_aclk(axi_clk), .s_axis_aud_aresetn(axi_resetn),
    .s_axi_ctrl_awvalid(axi_awvalid), .s_axi_ctrl_awready(axi_awready),
    .s_axi_ctrl_awaddr(axi_awaddr), .s_axi_ctrl_wvalid(axi_wvalid),
    .s_axi_ctrl_wready(axi_wready), .s_axi_ctrl_wdata(axi_wdata),
    .s_axi_ctrl_bvalid(axi_bvalid), .s_axi_ctrl_bready(axi_bready),
    .s_axi_ctrl_bresp(axi_bresp), .s_axi_ctrl_arvalid(1'b0),
    .s_axi_ctrl_arready(), .s_axi_ctrl_araddr(8'b0), .s_axi_ctrl_rvalid(),
    .s_axi_ctrl_rready(1'b0), .s_axi_ctrl_rdata(), .s_axi_ctrl_rresp(),
    .irq(), .lrclk_in(tx_lrclk_out), .sclk_in(dut_sclk),
    .sdata_0_out(dut_sdata), .s_axis_aud_tdata(aes_word(dut_index)),
    .s_axis_aud_tid({2'b0, dut_index[0]}), .s_axis_aud_tvalid(tx_valid),
    .s_axis_aud_tready(dut_ready)
  );

  zz9000_ps_i2s_transmitter_0_0 reference_transmitter (
    .s_axi_ctrl_aclk(axi_clk), .s_axi_ctrl_aresetn(axi_resetn),
    .aud_mclk(mclk_out), .aud_mrst(mreset_out),
    .s_axis_aud_aclk(axi_clk), .s_axis_aud_aresetn(axi_resetn),
    .s_axi_ctrl_awvalid(axi_awvalid), .s_axi_ctrl_awready(),
    .s_axi_ctrl_awaddr(axi_awaddr), .s_axi_ctrl_wvalid(axi_wvalid),
    .s_axi_ctrl_wready(), .s_axi_ctrl_wdata(axi_wdata), .s_axi_ctrl_bvalid(),
    .s_axi_ctrl_bready(axi_bready), .s_axi_ctrl_bresp(),
    .s_axi_ctrl_arvalid(1'b0), .s_axi_ctrl_arready(), .s_axi_ctrl_araddr(8'b0),
    .s_axi_ctrl_rvalid(), .s_axi_ctrl_rready(1'b0), .s_axi_ctrl_rdata(),
    .s_axi_ctrl_rresp(), .irq(), .lrclk_in(ideal_lrclk), .sclk_in(bclk_out),
    .sdata_0_out(ref_sdata), .s_axis_aud_tdata(aes_word(ref_index)),
    .s_axis_aud_tid({2'b0, ref_index[0]}), .s_axis_aud_tvalid(tx_valid),
    .s_axis_aud_tready(ref_ready)
  );

  audio_clock_i2s_codec_input dut_input (
    .bclk(codec_in_bclk), .lrclk(codec_lrclk), .sdata(codec_in_sdata)
  );

  audio_clock_i2s_codec_input reference_input (
    .bclk(codec_in_bclk), .lrclk(codec_lrclk), .sdata(codec_in_ref_sdata)
  );

  always #5 fclk_in = ~fclk_in;
  always #20 axi_clk = ~axi_clk;
  always #(RAW_HALF_NS) if (codec_run) codec_bclk = ~codec_bclk;

  /* Pad-to-pad insertion paths in and out of the FPGA. */
  always @(codec_bclk) dut_bclk <= #(bclk_pad_delay_ns) codec_bclk;
  always @(codec_lrclk) dut_lrclk <= #(lrclk_in_delay_ns) codec_lrclk;
  always @(bclk_out) codec_in_bclk <= #(bclk_pad_delay_ns) bclk_out;
  always @(dut_sdata)
    codec_in_sdata <= #(sdata_pad_delay_ns + late_sdata_ns) dut_sdata;
  always @(ref_sdata) codec_in_ref_sdata <= #(sdata_pad_delay_ns) ref_sdata;

  /* Frame boundaries are raw BCLK falls; the codec's LRCLK follows within
   * tSODM. */
  event boundary;
  real boundary_time;
  reg boundary_level;

  always @(negedge codec_bclk) begin
    if (codec_run && codec_framed) begin
      codec_count = codec_count + 1;
      if (codec_count >= 32) begin
        codec_count = 0;
        boundary_time = $realtime + bclk_pad_delay_ns;
        boundary_level = ~ideal_lrclk;
        ideal_lrclk = boundary_level;
        -> boundary;
        #(lrclk_delay_ns) codec_lrclk = ideal_lrclk;
        if (!ideal_lrclk)
          lrclk_falls = lrclk_falls + 1;
      end
    end
  end

  /* AES3 subframes as audio_formatter_v1_0 emits them for 16-bit PCM:
   * alternating channel IDs, block/channel preambles, a zero (valid) validity
   * bit and even parity.  Word N of the frame index identifies both channels,
   * so a swapped, dropped or repeated sample is visible after decoding. */
  function automatic [31:0] aes_word(input integer index);
    integer frame;
    reg [14:0] k;
    reg [3:0] preamble;
    reg [26:0] body;
    begin
      frame = index / 2;
      k = frame[14:0];
      if (index[0]) begin
        preamble = 4'b0011;
        body = {3'b000, 1'b0, k ^ 15'h3cc3, 8'h00};
      end else begin
        preamble = (frame % 192 == 0) ? 4'b0001 : 4'b0010;
        body = {3'b000, 1'b1, k ^ 15'h255a, 8'h00};
      end
      aes_word = {^body, body, preamble};
    end
  endfunction

  always @(posedge axi_clk) begin
    if (tx_valid && dut_ready)
      dut_index <= dut_index + 1;
    if (tx_valid && ref_ready)
      ref_index <= ref_index + 1;
  end

  /*
   * Master clock: nothing without BCLK, then per raw fall exactly four pulses,
   * the first rising 20-30 ns after the fall and 80 ns apart, including the
   * last burst before the codec clocks stop.  The first two raw falls after
   * power-up are exempt while the bridge releases its reset.
   */
  integer raw_falls = 0;
  integer burst = 0;
  integer sdata_edges = 0;
  integer tx_lrclk_edges = 0;
  real raw_fall_time = 0.0;
  real mclk_rise_time = 0.0;
  real mclk_edge_time = 0.0;
  real bclk_edge_time = 0.0;
  real bclk_fall_time = 0.0;
  real tx_lrclk_time = 0.0;
  real min_mclk_width = 1.0e9;
  real min_bclk_width = 1.0e9;
  real min_first_pulse = 1.0e9;
  real max_first_pulse = 0.0;
  real min_restart_pulse = 1.0e9;
  real max_restart_pulse = 0.0;
  real min_last_pulse = 1.0e9;
  real max_last_pulse = 0.0;
  reg restart_pulse_pending = 1'b0;
  reg checking = 1'b0;

  always @(negedge dut_bclk) begin
    if (raw_falls > 2 && burst != 4)
      $fatal(1, "%0d master pulses after the raw fall at %0.3f", burst,
             raw_fall_time);
    burst = 0;
    raw_falls = raw_falls + 1;
    raw_fall_time = $realtime;
  end

  always @(posedge mclk_out) begin : master_pulse
    real latency;
    if (raw_falls == 0)
      $fatal(1, "master clock pulse without BCLK at %0t", $time);
    if (raw_falls > 2) begin
      latency = $realtime - raw_fall_time;
      if (burst >= 4)
        $fatal(1, "extra master pulse %0.3f ns after the raw fall at %0t",
               latency, $time);
      if (burst == 0) begin
        if (latency < 19.9 || latency > 30.1)
          $fatal(1, "first master pulse %0.3f ns after the raw fall at %0t",
                 latency, $time);
        if (latency < min_first_pulse) min_first_pulse = latency;
        if (latency > max_first_pulse) max_first_pulse = latency;
        if (restart_pulse_pending) begin
          restart_pulse_pending = 1'b0;
          if (latency < min_restart_pulse) min_restart_pulse = latency;
          if (latency > max_restart_pulse) max_restart_pulse = latency;
        end
      end else if ($realtime - mclk_rise_time < 79.9 ||
                   $realtime - mclk_rise_time > 80.1) begin
        $fatal(1, "master pulses %0.3f ns apart at %0t",
               $realtime - mclk_rise_time, $time);
      end
    end
    burst = burst + 1;
    mclk_rise_time = $realtime;
  end

  always @(mclk_out) begin
    if (raw_falls > 2) begin
      if ($realtime - mclk_edge_time < 29.9)
        $fatal(1, "short master clock pulse of %0.3f ns at %0t",
               $realtime - mclk_edge_time, $time);
      if ($realtime - mclk_edge_time < min_mclk_width)
        min_mclk_width = $realtime - mclk_edge_time;
    end
    mclk_edge_time = $realtime;
  end

  /* The serial clock is half the raw BCLK and never shortens below one raw
   * period, also while it realigns to a new frame phase. */
  always @(bclk_out) begin
    if (raw_falls > 2) begin
      if ($realtime - bclk_edge_time < 300.0)
        $fatal(1, "short serial clock phase of %0.3f ns at %0t",
               $realtime - bclk_edge_time, $time);
      if (checking && $realtime - bclk_edge_time > 352.0)
        $fatal(1, "locked serial clock phase of %0.3f ns at %0t",
               $realtime - bclk_edge_time, $time);
      if ($realtime - bclk_edge_time < min_bclk_width)
        min_bclk_width = $realtime - bclk_edge_time;
    end
    bclk_edge_time = $realtime;
    if (bclk_out === 1'b0)
      bclk_fall_time = $realtime;
  end

  always @(tx_lrclk_out) begin
    tx_lrclk_time = $realtime;
    tx_lrclk_edges = tx_lrclk_edges + 1;
  end

  always @(dut_sdata) sdata_edges = sdata_edges + 1;

  /* Locked: the serial clock falls on every frame boundary and the predicted
   * LRCLK changes with it. */
  integer aligned_boundaries = 0;

  always @(boundary) begin : align
    real edge_time;
    reg level;
    if (checking) begin
      edge_time = boundary_time;
      level = boundary_level;
      #200;
      if (checking) begin
        if (bclk_fall_time - edge_time < -1.0 ||
            bclk_fall_time - edge_time > 45.0)
          $fatal(1, "serial clock fall %0.3f ns from the frame boundary at %0t",
                 bclk_fall_time - edge_time, $time);
        if (tx_lrclk_out !== level || tx_lrclk_time - edge_time < -80.0 ||
            tx_lrclk_time - edge_time > 80.0)
          $fatal(1, "TX LRCLK %b, last edge %0.3f ns from boundary %b at %0t",
                 tx_lrclk_out, tx_lrclk_time - edge_time, level, $time);
        aligned_boundaries = aligned_boundaries + 1;
      end
    end
  end

  task automatic axi_write(input reg [7:0] address, input reg [31:0] data);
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
        if (axi_awvalid && axi_awready) address_done = 1'b1;
        if (axi_wvalid && axi_wready) data_done = 1'b1;
        @(negedge axi_clk);
        if (address_done) axi_awvalid = 1'b0;
        if (data_done) axi_wvalid = 1'b0;
      end
      while (!axi_bvalid) @(posedge axi_clk);
      if (axi_bresp != 2'b00) $fatal(1, "AXI write response %02b", axi_bresp);
      @(negedge axi_clk);
      axi_bready = 1'b0;
    end
  endtask

  task automatic set_point(input real delay, input real skew);
    begin
      lrclk_delay_ns = delay;
      bclk_pad_delay_ns = (skew > 0.0) ? skew : 0.0;
      sdata_pad_delay_ns = (skew < 0.0) ? -skew : 0.0;
      lrclk_in_delay_ns = 0.5 + sdata_pad_delay_ns;
    end
  endtask

  task automatic codec_start(input reg framed, input integer phase_offset);
    begin
      codec_framed = framed;
      codec_count = phase_offset;
      lrclk_falls = 0;
      codec_lrclk = 1'b1;
      ideal_lrclk = 1'b1;
      restart_pulse_pending = 1'b1;
      codec_run = 1'b1;
    end
  endtask

  /* Stop mid-frame with BCLK left at the given level, for more than a frame.
   * The last burst must complete and nothing may follow it. */
  task automatic codec_stop(input reg level);
    begin
      while (codec_framed && codec_count != 12) @(negedge codec_bclk);
      if (level) @(posedge codec_bclk);
      else @(negedge codec_bclk);
      codec_run = 1'b0;
      #(1.5 * FRAME_NS);
      if (burst != 4)
        $fatal(1, "%0d master pulses after the last raw fall before the stop",
               burst);
      if (mclk_rise_time - raw_fall_time < min_last_pulse)
        min_last_pulse = mclk_rise_time - raw_fall_time;
      if (mclk_rise_time - raw_fall_time > max_last_pulse)
        max_last_pulse = mclk_rise_time - raw_fall_time;
    end
  endtask

  task automatic run_frames(input integer frames);
    integer target;
    begin
      target = lrclk_falls + frames;
      while (lrclk_falls < target) @(negedge codec_bclk);
    end
  endtask

  /* After at most ACQUIRE_FRAMES whole frames the bridge must be locked and
   * stay locked; decode both transmitters over CHECK_FRAMES frames. */
  task automatic check_locked(input reg glitch);
    integer dut_before;
    integer ref_before;
    integer sdata_before;
    integer boundaries_before;
    begin
      while (lrclk_falls < ACQUIRE_FRAMES + 1) @(negedge codec_bclk);
      while (codec_count != 8) @(negedge codec_bclk);
      dut_before = dut_index;
      ref_before = ref_index;
      sdata_before = sdata_edges;
      boundaries_before = aligned_boundaries;
      checking = 1'b1;
      reference_input.arm;
      if (!disconnect_tx_sclk)
        dut_input.arm;
      if (glitch) begin
        /* A short low pulse at the FPGA input only: the lock must hold. */
        run_frames(4);
        while (!(ideal_lrclk && codec_count == 16)) @(negedge codec_bclk);
        #2 input_glitch = 1'b1;
        repeat (2) @(negedge codec_bclk);
        #2 input_glitch = 1'b0;
      end
      run_frames(CHECK_FRAMES);
      checking = 1'b0;
      reference_input.armed = 1'b0;
      dut_input.armed = 1'b0;

      if (aligned_boundaries - boundaries_before < 2 * CHECK_FRAMES - 2)
        $fatal(1, "only %0d frame boundaries checked",
               aligned_boundaries - boundaries_before);
      if (reference_input.pairs < MIN_PAIRS || ref_index == ref_before)
        $fatal(1, "reference stream: %0d pairs, %0d words consumed",
               reference_input.pairs, ref_index - ref_before);
      if (disconnect_tx_sclk) begin
        if (dut_index != dut_before || sdata_edges != sdata_before)
          $fatal(1, "TX without a serial clock still consumed %0d words, %0d SDATA edges",
                 dut_index - dut_before, sdata_edges - sdata_before);
      end else if (dut_input.pairs < MIN_PAIRS || dut_index == dut_before ||
                   dut_input.transitions == 0) begin
        $fatal(1, "DUT stream: %0d pairs, %0d words consumed, %0d SDATA edges",
               dut_input.pairs, dut_index - dut_before, dut_input.transitions);
      end
    end
  endtask

  real delays [0:4];
  real skews [0:2];
  real min_setup = 1.0e9;
  real min_hold = 1.0e9;
  real min_lrclk_setup = 1.0e9;
  real min_lrclk_hold = 1.0e9;
  integer setup_point = 0;
  integer hold_point = 0;
  integer lrclk_setup_point = 0;
  integer lrclk_hold_point = 0;

  initial begin : test_sequence
    integer point;
    integer edges_before;

    delays[0] = 0.0;
    delays[1] = 5.0;
    delays[2] = 20.0;
    delays[3] = 35.0;
    delays[4] = 40.0;
    skews[0] = -0.4;
    skews[1] = 0.0;
    skews[2] = 0.4;
    disconnect_tx_sclk = $test$plusargs("DISCONNECT_TX_SCLK");

    repeat (8) @(posedge fclk_in);
    bridge_resetn = 1'b1;
    repeat (8) @(posedge axi_clk);
    axi_resetn = 1'b1;
    repeat (8) @(posedge axi_clk);
    axi_write(8'h08, 32'h00000001);
    tx_valid = 1'b1;
    #60000;

    /* BCLK running with LRCLK parked high must not produce a frame clock. */
    codec_start(1'b0, 0);
    wait (raw_falls > 2);
    edges_before = tx_lrclk_edges;
    #(4.0 * FRAME_NS);
    if (tx_lrclk_edges != edges_before)
      $fatal(1, "TX LRCLK toggled on a static LRCLK input");

    if (disconnect_tx_sclk) begin
      codec_stop(1'b0);
      codec_start(1'b1, 17);
      check_locked(1'b0);
      $display("STEREO TX missing-clock negative control PASS words=%0d",
               dut_index);
      $finish;
    end

    if ($test$plusargs("LATE_SETUP")) begin
      codec_stop(1'b0);
      codec_start(1'b1, 17);
      check_locked(1'b0);
      /* Move the earliest-launched transition 5 ns before its sample edge. */
      late_sdata_ns = dut_input.min_sdata_setup - 5.0;
      dut_input.strict = 1'b0;
      check_locked(1'b0);
      if (dut_input.timing_errors == 0 || dut_input.min_sdata_setup >= 10.0)
        $fatal(1, "late SDATA was not flagged (setup %0.3f ns)",
               dut_input.min_sdata_setup);
      $display("STEREO TX late-setup negative control PASS delay=%0.3f setup=%0.3f violations=%0d",
               late_sdata_ns, dut_input.min_sdata_setup,
               dut_input.timing_errors);
      $finish;
    end

    for (point = 0; point < POINTS; point = point + 1) begin
      codec_stop(point[0]);
      set_point(delays[point / 3], skews[point % 3]);
      codec_start(1'b1, (7 * point + 3) % 32);
      check_locked(point == 0);
      if (dut_input.min_sdata_setup < min_setup) begin
        min_setup = dut_input.min_sdata_setup;
        setup_point = point;
      end
      if (dut_input.min_sdata_hold < min_hold) begin
        min_hold = dut_input.min_sdata_hold;
        hold_point = point;
      end
      if (dut_input.min_lrclk_setup < min_lrclk_setup) begin
        min_lrclk_setup = dut_input.min_lrclk_setup;
        lrclk_setup_point = point;
      end
      if (dut_input.min_lrclk_hold < min_lrclk_hold) begin
        min_lrclk_hold = dut_input.min_lrclk_hold;
        lrclk_hold_point = point;
      end
      $display("point %0d delay=%0.1f skew=%0.1f pairs=%0d sdata setup=%0.3f hold=%0.3f lrclk setup=%0.3f hold=%0.3f",
               point, delays[point / 3], skews[point % 3], dut_input.pairs,
               dut_input.min_sdata_setup, dut_input.min_sdata_hold,
               dut_input.min_lrclk_setup, dut_input.min_lrclk_hold);
    end
    codec_stop(1'b0);

    $display("min SDATA setup %0.3f ns (delay=%0.1f skew=%0.1f), hold %0.3f ns (delay=%0.1f skew=%0.1f)",
             min_setup, delays[setup_point / 3], skews[setup_point % 3],
             min_hold, delays[hold_point / 3], skews[hold_point % 3]);
    $display("min LRCLK setup %0.3f ns (delay=%0.1f skew=%0.1f), hold %0.3f ns (delay=%0.1f skew=%0.1f)",
             min_lrclk_setup, delays[lrclk_setup_point / 3],
             skews[lrclk_setup_point % 3], min_lrclk_hold,
             delays[lrclk_hold_point / 3], skews[lrclk_hold_point % 3]);
    $display("master first pulse %0.3f..%0.3f ns, after restart %0.3f..%0.3f ns, last before stop %0.3f..%0.3f ns",
             min_first_pulse, max_first_pulse, min_restart_pulse,
             max_restart_pulse, min_last_pulse, max_last_pulse);
    $display("min master width %0.3f ns, min serial clock width %0.3f ns",
             min_mclk_width, min_bclk_width);
    $display("STEREO TX PASS points=%0d words=%0d", POINTS, dut_index);
    $finish;
  end

  initial begin
    #40000000;
    $fatal(1, "timeout");
  end
endmodule

/*
 * ADAU1701 serial input port in I2S mode, 16 bit clocks per channel, with
 * its 10 ns setup and hold requirement.  Armed, it decodes the known words
 * of the testbench's AXIS sources and requires consecutive frames; up to
 * four pairs may pass before the first known one.
 */
module audio_clock_i2s_codec_input (
  input wire bclk,
  input wire lrclk,
  input wire sdata
);
  reg armed = 1'b0;
  reg strict = 1'b1;
  integer pairs = 0;
  integer skipped = 0;
  integer words = 0;
  integer bits = 0;
  integer transitions = 0;
  integer timing_errors = 0;
  real min_sdata_setup = 1.0e9;
  real min_sdata_hold = 1.0e9;
  real min_lrclk_setup = 1.0e9;
  real min_lrclk_hold = 1.0e9;
  real sdata_time = 0.0;
  real lrclk_time = 0.0;
  real sample_time = 0.0;
  reg [15:0] shift = 16'b0;
  reg [15:0] left = 16'b0;
  reg [14:0] expected = 15'b0;
  reg previous_lrclk = 1'b1;
  reg have_left = 1'b0;

  task arm;
    begin
      pairs = 0;
      skipped = 0;
      words = 0;
      bits = 0;
      transitions = 0;
      timing_errors = 0;
      min_sdata_setup = 1.0e9;
      min_sdata_hold = 1.0e9;
      min_lrclk_setup = 1.0e9;
      min_lrclk_hold = 1.0e9;
      previous_lrclk = lrclk;
      have_left = 1'b0;
      armed = 1'b1;
    end
  endtask

  task automatic require_10ns(input real margin);
    begin
      if (margin < 10.0) begin
        timing_errors = timing_errors + 1;
        if (strict)
          $fatal(1, "%m: %0.3f ns setup/hold at %0t", margin, $time);
      end
    end
  endtask

  always @(sdata) begin
    if (armed) begin
      transitions = transitions + 1;
      if ($realtime - sample_time < min_sdata_hold)
        min_sdata_hold = $realtime - sample_time;
      require_10ns($realtime - sample_time);
    end
    sdata_time = $realtime;
  end

  always @(lrclk) begin
    if (armed) begin
      if ($realtime - sample_time < min_lrclk_hold)
        min_lrclk_hold = $realtime - sample_time;
      require_10ns($realtime - sample_time);
    end
    lrclk_time = $realtime;
  end

  always @(posedge bclk) begin : sample
    reg [15:0] word;
    reg [14:0] k;
    reg known;
    if (armed) begin
      if ($realtime - sdata_time < min_sdata_setup)
        min_sdata_setup = $realtime - sdata_time;
      require_10ns($realtime - sdata_time);
      if ($realtime - lrclk_time < min_lrclk_setup)
        min_lrclk_setup = $realtime - lrclk_time;
      require_10ns($realtime - lrclk_time);

      if (lrclk !== previous_lrclk) begin
        /* I2S: the first bit clock after an LRCLK edge still carries the
         * previous channel's LSB. */
        word = {shift[14:0], sdata};
        if (words > 0) begin
          if (bits != 15)
            $fatal(1, "%m: %0d bit clocks in a channel at %0t", bits + 1,
                   $time);
          if (!previous_lrclk) begin
            left = word;
            have_left = 1'b1;
          end else if (have_left) begin
            k = left[14:0] ^ 15'h255a;
            known = left[15] === 1'b1 && word === {1'b0, k ^ 15'h3cc3};
            if (pairs == 0 && !known) begin
              skipped = skipped + 1;
              if (skipped > 4)
                $fatal(1, "%m: no known frame, last %04x/%04x at %0t", left,
                       word, $time);
            end else if (!known || (pairs != 0 && k !== expected)) begin
              $fatal(1, "%m: decoded %04x/%04x, expected frame %0d at %0t",
                     left, word, expected, $time);
            end else begin
              expected = k + 15'd1;
              pairs = pairs + 1;
            end
          end
        end
        words = words + 1;
        bits = 0;
        previous_lrclk = lrclk;
      end else begin
        shift = {shift[14:0], sdata};
        bits = bits + 1;
      end
    end
    sample_time = $realtime;
  end
endmodule
