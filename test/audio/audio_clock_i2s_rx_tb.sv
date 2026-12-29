`timescale 1ns / 1ps

/*
 * Integration test for stereo capture and the exact encrypted Xilinx
 * i2s_receiver_v1_0_2 used by the Vivado 2018.3 generated design.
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
  reg axis_tready = 1'b1;

  integer checked_pairs = 0;
  integer next_pair = 0;
  reg [15:0] last_left;
  reg have_left = 0;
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

  // Observe the actual Xilinx subframes across a mid-slot clock loss.
  // Short bins let this bench cover complete bins within the 50 us gap.
  reg [12:0] probe_control = 0;
  wire [31:0] probe_data;
  audio_capture_probe #(.BIN_TICKS(250)) probe (
    .clk(axi_clk), .resetn(axi_resetn), .codec_bclk(raw_bclk),
    .codec_reset_n(bridge_resetn), .rx_data(axis_tdata), .rx_id(axis_tid),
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

  task automatic send_bits(input integer bits, input reg [31:0] pair);
    integer i;
    reg [63:0] frame;
    begin
      // I2S: the first bit following a WS edge is the old slot's last
      // padding bit. Nonzero padding catches incorrect slot selection.
      frame = {1'b1, pair[31:16], 15'h5555, 1'b1, pair[15:0], 15'h2aaa};
      for (i = 0; i < bits; i = i+1) begin
        #162.760 raw_bclk = 1'b1;
        #162.760 raw_bclk = 1'b0;
        raw_lrclk <= #(ADAU_DATA_DELAY_NS) i >= 32;
        raw_sdata <= #(ADAU_DATA_DELAY_NS) frame[63-i];
      end
    end
  endtask

  always @(posedge axi_clk) begin
    if (axis_tvalid && axis_tready) begin
      if (axis_tid === 0) begin
        if (checking && have_left) $fatal(1, "two left words");
        last_left = axis_tdata[27:12];
        have_left = 1;
      end else if (axis_tid === 1) begin
        if (checking && !have_left) $fatal(1, "two right words");
        if (!checking && have_left && {last_left, axis_tdata[27:12]} === FIRST_PAIR)
          checking = 1;
        if (checking) begin
          if ({last_left, axis_tdata[27:12]} !== pattern(next_pair))
            $fatal(1, "pair %d: got %h %h, expected %h",
                   next_pair, last_left, axis_tdata[27:12], pattern(next_pair));
          checked_pairs = checked_pairs + 1;
          next_pair = (next_pair + 1) % 18;
        end
        have_left = 0;
      end else
        $fatal(1, "bad channel %d", axis_tid);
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

  initial begin
    repeat (8) @(posedge fclk_in);
    bridge_resetn = 1'b1;
    repeat (8) @(posedge axi_clk);
    axi_resetn = 1'b1;
    repeat (8) @(posedge axi_clk);
    axi_write(8'h08, 32'h00000001);
    check_stream();
    send_bits(13, 32'h4321_9876);
    #50003;
    check_stream();
    check_trace();
    $display("STEREO RX PASS before and after codec restart");
    $finish;
  end

  initial begin
    #30000000;
    $fatal(1, "timeout");
  end
endmodule
