`timescale 1ns/1ps
/*
 * The three Zorro II write paths for direct-to-DDR writes (transmit window,
 * SD/USB window, frame buffer), through production MNTZorro pins with ZORRO2
 * selected. REG6 bits 2:1 select the path as the firmware does:
 *   +Z2_WRITE_FAST   01: DTACK when the write is posted to m00
 *   +Z2_WRITE_EARLY  11: DTACK when the address is decoded, if the post slot
 *                    is free; otherwise when the write is posted
 *   (neither)        00: safe, DTACK after the AXI handshake
 * The master drives the bus like a 68000: data after /AS, the data strobes
 * 140 ns after /AS (S4), /AS and the strobes held after DTACK.
 *   - every write reaches DDR once, in order, on its own byte lanes;
 *   - DTACK is one pulse, gated by DOE; the early one is held into the post
 *     and drops when /AS ends without it;
 *   - AW and W backpressure, apart and together, and a full response count:
 *     no DTACK ahead of a busy post slot;
 *   - ARM-answered writes, card registers, reads and other cards' cycles get
 *     no early DTACK;
 *   - an Amiga reset leaves a posted write to complete; a fabric reset that
 *     takes half of it posts it again, whole, once;
 *   - a command, a doorbell and a DDR read wait for the write responses.
 */
module z2_write_path_tb;
  localparam [31:0] BOARD = 32'h00200000;
  localparam [31:0] OTHER_CARD = 32'h00d00000;
  localparam [31:0] REGS = 32'h1100, DOORBELL = 32'h1108;
  localparam [31:0] RX_WINDOW = 32'h2000, TX_WINDOW = 32'h8000,
                    IO_WINDOW = 32'ha000, FRAME_BUFFER = 32'h10000,
                    BOARD_END = 32'h400000;
  localparam [31:0] TX_DDR = 32'h3ff10000, IO_DDR = 32'h3ff70000,
                    CARD_DDR = 32'h001f0000;
  localparam [31:0] ETH_TX = 32'h80;
  localparam [31:0] REQUEST = 32'h80000000, DOORBELL_PENDING = 32'h00080000;
  localparam integer SAFE = 0, FAST = 1, EARLY = 2;

  reg clk = 0;
  always #5 clk = ~clk;

  integer mode = SAFE;
  string name = "safe";

  // -- pins -----------------------------------------------------------------
  reg [22:0] za = 0;
  reg [15:0] zd = 0;
  reg drive_a = 0, drive_d = 0, zread = 0, doe = 0;
  wire [22:0] zaddr = drive_a ? za : 23'bz;
  wire [15:0] zdata = drive_d ? zd : 16'bz;
  reg nuds = 1, nlds = 1, nccs = 1, niorst = 1, ncfgin = 0;
  wire dtack, ovr;

  // -- AXI ------------------------------------------------------------------
  reg resetn = 0;               // the ARM side's reset, at power-on only
  reg aresetn = 0;              // the fabric reset of m00
  reg hold_aw = 0, hold_w = 0, hold_b = 0, hold_r = 0;
  integer b_allow = 0;          // responses let through while hold_b
  wire aw_ready = !hold_aw && aresetn;
  wire w_ready = !hold_w && aresetn;
  wire awvalid, wvalid, bready, arvalid;
  wire [31:0] awaddr, wdata, araddr;
  wire [3:0] wstrb;
  reg bvalid = 0, rvalid = 0, rlast = 0;
  reg [31:0] rdata = 0;
  reg [4:0] s_araddr = 0, s_awaddr = 0;
  reg s_arvalid = 0, s_awvalid = 0, s_wvalid = 0;
  reg [31:0] s_wdata = 0;
  wire s_arready, s_rvalid, s_awready, s_wready, s_bvalid;
  wire [31:0] s_rdata;

  MNTZorro_v0_1_S00_AXI dut (
    .ZORRO_ADDR(zaddr), .ZORRO_DATA(zdata), .ZORRO_NBGN(1'b1), .ZORRO_READ(zread),
    .ZORRO_NUDS(nuds), .ZORRO_NLDS(nlds), .ZORRO_NDS1(1'b1), .ZORRO_NDS0(1'b1),
    .ZORRO_NCCS(nccs), .ZORRO_NFCS(1'b1), .ZORRO_DOE(doe),
    .ZORRO_NIORST(niorst), .ZORRO_NCFGIN(ncfgin), .ZORRO_E7M(1'b0),
    .ZORRO_C28D(1'b0), .ZORRO_NDTACK(dtack), .ZORRO_NCINH(ovr),
    .m00_axi_aclk(clk), .m00_axi_aresetn(aresetn), .m00_axi_awready(aw_ready),
    .m00_axi_awvalid(awvalid), .m00_axi_awaddr(awaddr),
    .m00_axi_wready(w_ready), .m00_axi_wvalid(wvalid),
    .m00_axi_wdata(wdata), .m00_axi_wstrb(wstrb),
    .m00_axi_bresp(2'b00), .m00_axi_bvalid(bvalid), .m00_axi_bready(bready),
    .m00_axi_arready(1'b1), .m00_axi_arvalid(arvalid), .m00_axi_araddr(araddr),
    .m00_axi_rdata(rdata), .m00_axi_rresp(2'b00), .m00_axi_rlast(rlast), .m00_axi_rvalid(rvalid),
    .m01_axi_aclk(clk), .m01_axi_aresetn(resetn), .m01_axi_awready(1'b1),
    .m01_axi_wready(1'b1), .m01_axi_bresp(2'b00), .m01_axi_bvalid(1'b0),
    .video_control_vblank_in(2'b00), .source_sync_diagnostic(64'b0),
    .S_AXI_ACLK(clk), .S_AXI_ARESETN(resetn), .S_AXI_AWADDR(s_awaddr), .S_AXI_AWPROT(3'b0),
    .S_AXI_AWVALID(s_awvalid), .S_AXI_AWREADY(s_awready), .S_AXI_WDATA(s_wdata),
    .S_AXI_WSTRB(4'b1111), .S_AXI_WVALID(s_wvalid), .S_AXI_WREADY(s_wready),
    .S_AXI_BREADY(1'b1), .S_AXI_BVALID(s_bvalid),
    .S_AXI_ARADDR(s_araddr), .S_AXI_ARPROT(3'b0), .S_AXI_ARVALID(s_arvalid),
    .S_AXI_ARREADY(s_arready), .S_AXI_RREADY(1'b1), .S_AXI_RDATA(s_rdata),
    .S_AXI_RVALID(s_rvalid)
  );

  task fail(input string what);
    $fatal(1, "z2 %s write path: %s", name, what);
  endtask

  // -- m00 write slave ------------------------------------------------------
  // AW and W are taken on their own; a write is in DDR when it has both, and
  // it must be the next one the master drove. A fabric reset drops half a
  // write and the responses still owed, as the interconnect does.
  localparam integer LOG = 256;
  reg [31:0] exp_addr [0:LOG-1], exp_data [0:LOG-1];
  reg [3:0] exp_strb [0:LOG-1];
  integer sent = 0, w_done = 0, b_done = 0, owed = 0;
  reg [7:0] ddr [int unsigned];
  reg aw_got = 0, w_got = 0;
  reg [31:0] got_addr = 0, got_data = 0;
  reg [3:0] got_strb = 0;
  reg aw_wait = 0, w_wait = 0;
  reg [31:0] aw_was = 0, w_was = 0;
  reg [3:0] s_was = 0;

  function [31:0] lanes(input [3:0] s);
    lanes = {{8{s[3]}}, {8{s[2]}}, {8{s[1]}}, {8{s[0]}}};
  endfunction

  always @(posedge clk) begin
    if (!aresetn) begin
      bvalid <= 0; owed = 0; b_done = w_done; aw_got = 0; w_got = 0;
      aw_wait = 0; w_wait = 0;
    end else begin
      if (aw_wait && (!awvalid || awaddr !== aw_was)) fail("AW changed before its handshake");
      if (w_wait && (!wvalid || wdata !== w_was || wstrb !== s_was)) fail("W changed before its handshake");
      aw_wait = awvalid && !aw_ready; aw_was = awaddr;
      w_wait = wvalid && !w_ready; w_was = wdata; s_was = wstrb;

      if (bvalid && bready) begin
        bvalid <= 0; b_done = b_done + 1;
      end else if (!bvalid && owed > 0 && (!hold_b || b_allow > 0)) begin
        bvalid <= 1; owed = owed - 1;
        if (hold_b) b_allow = b_allow - 1;
      end
      if (awvalid && aw_ready) begin
        if (aw_got) fail("a second address before the data of the write ahead of it");
        aw_got = 1; got_addr = awaddr;
      end
      if (wvalid && w_ready) begin
        if (w_got) fail("a second data beat before the address of the write ahead of it");
        w_got = 1; got_data = wdata; got_strb = wstrb;
      end
      if (aw_got && w_got) begin
        if (w_done >= sent) fail($sformatf("an undriven write %h %h reached DDR", got_addr, got_data));
        if (got_addr !== exp_addr[w_done % LOG] || got_strb !== exp_strb[w_done % LOG] ||
            (got_data & lanes(got_strb)) !== exp_data[w_done % LOG])
          fail($sformatf("write %0d is %h %h strobes %b, driven %h %h strobes %b", w_done,
                         got_addr, got_data, got_strb, exp_addr[w_done % LOG],
                         exp_data[w_done % LOG], exp_strb[w_done % LOG]));
        for (int lane = 0; lane < 4; lane++)
          if (got_strb[lane]) ddr[got_addr + lane] = got_data[8 * lane +: 8];
        w_done = w_done + 1; owed = owed + 1;
        aw_got = 0; w_got = 0;
      end
    end
  end

  // -- m00 read slave: one beat from the DDR model ---------------------------
  reg r_busy = 0;
  reg [31:0] r_addr = 0;
  integer r_wait = 0;
  function [7:0] byte_at(input [31:0] a);
    byte_at = ddr.exists(a) ? ddr[a] : 8'h00;
  endfunction
  always @(posedge clk) begin
    rvalid <= 0; rlast <= 0;
    if (arvalid && !r_busy) begin
      if (w_done != b_done || awvalid || wvalid || aw_got || w_got)
        fail($sformatf("m00 read of %h overtook a write", araddr));
      r_busy <= 1; r_addr <= araddr; r_wait <= 4;
    end else if (r_busy && !hold_r) begin
      if (r_wait > 0) r_wait <= r_wait - 1;
      else begin
        rvalid <= 1; rlast <= 1; r_busy <= 0;
        rdata <= {byte_at(r_addr + 3), byte_at(r_addr + 2), byte_at(r_addr + 1), byte_at(r_addr)};
      end
    end
  end

  // -- the bus --------------------------------------------------------------
  // Knobs of one cycle; bus_defaults restores them.
  integer strobe_ns = 140;      // /AS to the write data strobes
  integer doe_ns = 30;          // /AS to DOE
  integer idle_ns = 90;         // after a cycle; /AS is high idle_ns + 65 ns or more
  bit no_strobe = 0;            // the cycle ends without a data strobe
  bit keep_doe = 0;             // DOE stays up past /AS: a DTACK left set shows
  bit no_answer = 0;            // another card's cycle

  integer rises = 0;            // DTACK pulses at the pin in this cycle
  bit seen = 0;
  time t_as = 0, t_ds = 0, t_rise = 0, t_drop = 0, t_post = 0;
  reg [15:0] pins = 0;
  integer phase = 0;
  always @(posedge dtack) begin rises = rises + 1; seen = 1; t_rise = $time; end
  always @(negedge dtack) t_drop = $time;
  always @(posedge awvalid) t_post = $time;

  task bus_defaults;
    strobe_ns = 140; doe_ns = 30; idle_ns = 90;
    no_strobe = 0; keep_doe = 0; no_answer = 0;
  endtask

  reg c_read, c_upper, c_lower;
  reg [15:0] c_value;
  task z_cycle(input [31:0] address, input bit rd, input [15:0] value,
               input bit upper, input bit lower);
    integer t;
    c_read = rd; c_value = value; c_upper = upper; c_lower = lower;
    phase = (phase + 3) % 10;
    #(phase);
    za = address[23:1]; drive_a = 1; zread = rd;
    if (!rd) begin zd = ~value; drive_d = 1; end
    #35;
    seen = 0; rises = 0; t_ds = 0; nccs = 0; t_as = $time;
    fork
      begin #(doe_ns) doe = 1; end
      begin #45 if (dtack) fail("DTACK from the cycle before"); end
      begin if (!c_read) begin #(strobe_ns - 35) zd = c_value; end end
      begin
        if (c_read) begin nuds = 0; nlds = 0; end
        else begin
          #(strobe_ns);
          if (!no_strobe) begin t_ds = $time; nuds = !c_upper; nlds = !c_lower; end
        end
      end
    join
    if (no_answer) begin
      #500;
      if (seen) fail($sformatf("DTACK in another card's cycle at %h", address));
    end else begin
      for (t = 0; t < 1000 && !seen && niorst; t = t + 1) #10;
      if (!seen && niorst) fail($sformatf("no DTACK at %h", address));
    end
    pins = zdata;
    // Hold write data and strobes for at least 140 ns, even with early DTACK.
    if (t_ds != 0 && $time - t_ds < 140) #(140 - ($time - t_ds));
    else #70;
    nccs = 1; nuds = 1; nlds = 1;
    if (!keep_doe) doe = 0;
    #30 drive_a = 0; drive_d = 0; zread = 0;
    if (keep_doe) begin
      #70;
      if (dtack) fail("DTACK still up 100 ns after /AS ended");
    end
    #(idle_ns);
    if (!no_answer && niorst && rises != 1) fail($sformatf("%0d DTACK pulses at %h", rises, address));
  endtask

  // -- writes to DDR --------------------------------------------------------
  function [31:0] ddr_of(input [31:0] offset);
    if (offset >= FRAME_BUFFER) ddr_of = CARD_DDR + offset;
    else if (offset >= IO_WINDOW) ddr_of = IO_DDR + (offset - IO_WINDOW);
    else ddr_of = TX_DDR + (offset - TX_WINDOW);
  endfunction

  // What DDR must get: the even byte (/UDS, D15:8) on the lower address.
  task expect_write(input [31:0] offset, input [15:0] value, input bit upper, input bit lower);
    reg [3:0] strb;
    strb = offset[1] ? {lower, upper, 2'b00} : {2'b00, lower, upper};
    exp_addr[sent % LOG] = ddr_of(offset) & 32'hfffffffc;
    exp_strb[sent % LOG] = strb;
    exp_data[sent % LOG] = {value[7:0], value[15:8], value[7:0], value[15:8]} & lanes(strb);
    sent = sent + 1;
  endtask

  task ddr_write(input [31:0] offset, input [15:0] value, input bit upper, input bit lower);
    expect_write(offset, value, upper, lower);
    z_cycle(BOARD + offset, 0, value, upper, lower);
  endtask

  // A write with the port free and nothing in the way: when DTACK may come.
  integer as_to_dtack = 0;
  task plain_write(input [31:0] offset, input [15:0] value, input bit upper, input bit lower);
    ddr_write(offset, value, upper, lower);
    // Compare the same bus cycle and clock phase across all three runs.
    if (as_to_dtack == 0) as_to_dtack = t_rise - t_as;
    if (mode == EARLY) begin
      if (t_rise >= t_ds) fail($sformatf("no DTACK ahead of the strobes at %h", offset));
      if (t_drop < t_ds + 70) fail("early DTACK gone before the S4 sample");
    end else begin
      if (t_rise <= t_ds) fail($sformatf("DTACK ahead of the strobes at %h", offset));
      if (t_rise != t_post + (mode == SAFE ? 10 : 0))
        fail($sformatf("DTACK %0d ns after the post at %h", t_rise - t_post, offset));
    end
    // then held for the Zorro II DTACK timeout
    if (t_drop < (mode == SAFE ? t_rise : t_post) + 20 || t_drop > (mode == SAFE ? t_rise : t_post) + 40)
      fail($sformatf("DTACK ends %0d ns after the post at %h", t_drop - t_post, offset));
  endtask

  task ddr_read(input [31:0] offset);
    reg [31:0] a;
    a = ddr_of(offset);
    z_cycle(BOARD + offset, 1, 0, 1, 1);
    if (pins !== {byte_at(a), byte_at(a + 1)})
      fail($sformatf("read of %h gives %h, DDR has %h", offset, pins, {byte_at(a), byte_at(a + 1)}));
  endtask

  task settle(input string what);
    #400;
    if (w_done != sent) fail($sformatf("%s: %0d writes driven, %0d in DDR", what, sent, w_done));
  endtask

  // Card registers and another card: DTACK only with or after the strobes.
  task register_write(input [31:0] offset);
    strobe_ns = 400;
    z_cycle(BOARD + offset, 0, 16'h0001, 1, 1);
    if (t_rise <= t_ds) fail($sformatf("DTACK for register %h ahead of the strobes", offset));
    strobe_ns = 140;
  endtask

  task other_card;
    no_answer = 1;
    z_cycle(OTHER_CARD, 0, 16'h5a5a, 1, 1);
    no_answer = 0;
  endtask

  // -- the ARM --------------------------------------------------------------
  task arm_read(input [4:0] address, output [31:0] value);
    @(negedge clk);
    s_araddr = address; s_arvalid = 1;
    do @(posedge clk); while (!s_arready);
    @(negedge clk); s_arvalid = 0;
    do @(posedge clk); while (!s_rvalid);
    value = s_rdata;
  endtask

  task arm_write(input [4:0] address, input [31:0] data);
    @(negedge clk);
    s_awaddr = address; s_wdata = data; s_awvalid = 1; s_wvalid = 1;
    do @(posedge clk); while (!s_awready || !s_wready);
    @(negedge clk); s_awvalid = 0; s_wvalid = 0;
    do @(posedge clk); while (!s_bvalid);
  endtask

  task status_expect(input [31:0] mask, input bit expected);
    reg [31:0] status;
    arm_read(5'h0c, status);
    if (((status & mask) != 0) !== expected)
      fail($sformatf("REG3=%h, mask %h expected %0d", status, mask, expected));
  endtask

  // The ARM's sequence for a forwarded write. The Zorro cycle must still be
  // waiting when the request is there.
  task arm_take_write(input [31:0] offset, input [15:0] value);
    reg [31:0] status, address, payload;
    do arm_read(5'h0c, status); while (!(status & REQUEST));
    #300;
    if (seen) fail($sformatf("DTACK for %h before the ARM answered", offset));
    arm_read(5'h00, address);
    arm_read(5'h04, payload);
    if (address != offset || payload[15:0] != value)
      fail($sformatf("ARM write request %h %h, want %h %h", address, payload, offset, value));
    arm_write(5'h00, REQUEST);
    do arm_read(5'h0c, status); while (status & REQUEST);
    arm_write(5'h00, 32'h0);
  endtask

  task arm_forwarded_write(input [31:0] offset);
    fork
      begin
        z_cycle(BOARD + offset, 0, 16'hbeef, 1, 1);
        if (t_rise <= t_ds) fail($sformatf("DTACK for %h ahead of the strobes", offset));
      end
      begin arm_take_write(offset, 16'hbeef); end
    join
  endtask

  // -- resets ----------------------------------------------------------------
  task configure;
    @(negedge clk);
    doe = 0; drive_a = 1; drive_d = 1; zread = 0;
    za = 23'h740024; zd = 16'h2000; // 0xe80048 -> base 0x00200000
    repeat (4) @(negedge clk); nccs = 0; nuds = 0; nlds = 0;
    repeat (20) @(negedge clk); nccs = 1; nuds = 1; nlds = 1;
    drive_a = 0; drive_d = 0;
    repeat (20) @(negedge clk);
    ncfgin = 1;
    repeat (16) @(negedge clk);
  endtask

  task amiga_reset_end;
    niorst = 1;
    #200;
    configure();
  endtask

  time t_fabric = 0;            // when the fabric reset last ended
  task fabric_reset_end;
    @(negedge clk);
    aresetn = 1; t_fabric = $time;
  endtask

  // ch 0 holds AW, 1 holds W, 2 both
  task hold_channels(input integer ch);
    hold_aw = (ch != 1); hold_w = (ch != 0);
  endtask
  task release_channels;
    hold_aw = 0; hold_w = 0;
  endtask

  // -- random backpressure for the burst -------------------------------------
  bit storm = 0;
  reg [31:0] noise = 32'h2545f491;
  function [31:0] xs(input [31:0] s);
    reg [31:0] x;
    x = s ^ (s << 13); x = x ^ (x >> 17); xs = x ^ (x << 5);
  endfunction
  always begin
    #70;
    if (storm) begin
      noise = xs(noise);
      hold_aw = noise[0] & noise[1]; hold_w = noise[2] & noise[3];
    end
  end

  reg [31:0] got, offset, r;
  integer i, ch;
  initial begin
    if ($test$plusargs("Z2_WRITE_FAST")) begin mode = FAST; name = "fast"; end
    if ($test$plusargs("Z2_WRITE_EARLY")) begin mode = EARLY; name = "early"; end
    repeat (6) @(negedge clk); resetn = 1; aresetn = 1;
    repeat (18) @(negedge clk); configure();

    // REG7: bit 26 says this Zorro II bitstream has the three paths; the
    // aperture size and the other capabilities are as they were.
    arm_read(5'h1c, got);
    if (got !== 32'h64400000) fail($sformatf("REG7 reads %h", got));
    arm_write(5'h18, mode == EARLY ? 32'h6 : mode == FAST ? 32'h2 : 32'h0);

    fork
      begin plain_write(FRAME_BUFFER, 16'h9876, 1, 1); end
      begin @(posedge dtack); #1; if (!ovr) fail("DTACK without bus override"); end
    join

    // words and both byte lanes in each window, then the window ends
    for (i = 0; i < 3; i = i + 1) begin
      offset = (i == 0) ? TX_WINDOW : (i == 1) ? IO_WINDOW : FRAME_BUFFER;
      plain_write(offset + 0, 16'h1a2b, 1, 0);
      plain_write(offset + 1, 16'h3c4d, 0, 1);
      plain_write(offset + 2, 16'h5e6f, 1, 0);
      plain_write(offset + 3, 16'h7081, 0, 1);
      plain_write(offset + 4, 16'h92a3, 1, 1);
      plain_write(offset + 6, 16'hb4c5, 1, 1);
      ddr_read(offset + 0); ddr_read(offset + 2); ddr_read(offset + 4); ddr_read(offset + 6);
    end
    plain_write(TX_WINDOW + 32'h1ffe, 16'ha1b2, 1, 1);
    plain_write(IO_WINDOW + 32'h5ffe, 16'he5f6, 1, 1);
    plain_write(BOARD_END - 2, 16'h0718, 1, 1);
    settle("lanes and windows");

    // strobes long after the decode, and DOE long after /AS
    strobe_ns = 600;
    plain_write(FRAME_BUFFER + 8, 16'h1111, 1, 1);
    doe_ns = 300;
    ddr_write(FRAME_BUFFER + 10, 16'h2222, 1, 1);
    if (t_rise < t_as + 300) fail("DTACK at the pin before DOE");
    if (mode == EARLY && t_rise != t_as + 300) fail("the early DTACK was not held for DOE");
    if (t_drop < t_post + 20) fail("DTACK did not last into the post");
    bus_defaults();
    settle("late strobes and DOE");

    // ARM-answered writes, card registers and other cards behind DDR writes,
    // as tight as the bus gets
    idle_ns = 0;
    plain_write(TX_WINDOW, 16'h0101, 1, 1);
    arm_forwarded_write(TX_WINDOW - 2);
    plain_write(TX_WINDOW + 2, 16'h0202, 1, 1);
    register_write(REGS);
    plain_write(TX_WINDOW + 4, 16'h0303, 1, 1);
    other_card();
    plain_write(TX_WINDOW + 6, 16'h0404, 1, 1);
    arm_forwarded_write(RX_WINDOW);
    arm_forwarded_write(32'h6000);
    arm_forwarded_write(ETH_TX);
    bus_defaults();
    settle("ARM, register and foreign cycles");

    // register and DDR reads get DTACK with their data
    z_cycle(BOARD + REGS, 1, 0, 1, 1);
    if (pins !== 16'h5a39) fail($sformatf("register read gives %h", pins));
    hold_r = 1;
    fork
      begin ddr_read(FRAME_BUFFER + 4); end
      begin #700; if (seen) fail("read DTACK before the data"); hold_r = 0; end
    join

    // a tight burst under random AW and W backpressure
    idle_ns = 0; storm = 1;
    r = 32'h9e3779b9;
    for (i = 0; i < 48; i = i + 1) begin
      r = xs(r);
      offset = (i % 3 == 0) ? TX_WINDOW : (i % 3 == 1) ? IO_WINDOW : FRAME_BUFFER;
      offset = offset + {r[9:2], 1'b0};
      ddr_write(offset, r[31:16], r[1:0] != 2'b01, r[1:0] != 2'b10);
    end
    storm = 0; #100; release_channels(); bus_defaults();
    settle("tight burst");

    // AW, W and both held back
    for (ch = 0; ch < 3; ch = ch + 1) begin
      hold_channels(ch);
      if (mode == SAFE) begin
        fork
          begin ddr_write(FRAME_BUFFER + 16 + 4 * ch, 16'h3300 + ch[15:0], 1, 1); end
          begin #700; if (seen) fail("DTACK before the AXI handshake"); release_channels(); end
        join
      end else begin
        ddr_write(FRAME_BUFFER + 16 + 4 * ch, 16'h3300 + ch[15:0], 1, 1);
        if (mode == EARLY ? t_rise >= t_ds : t_rise != t_post) fail("the write into a free port waited");
        fork
          begin ddr_write(FRAME_BUFFER + 18 + 4 * ch, 16'h4400 + ch[15:0], 1, 1); end
          begin #700; if (seen) fail("DTACK with the post slot busy"); release_channels(); end
        join
        if (t_rise != t_post) fail("the waiting write got no DTACK with its post");
      end
      settle("backpressure");
    end
    if (mode != SAFE) begin
      // busy at the decode, free before the strobes: DTACK with the post
      hold_w = 1;
      ddr_write(FRAME_BUFFER + 32, 16'h5501, 1, 1);
      strobe_ns = 600;
      fork
        begin ddr_write(FRAME_BUFFER + 34, 16'h5502, 1, 1); end
        begin #300; hold_w = 0; end
      join
      if (t_rise != t_post || t_rise <= t_ds) fail("DTACK ahead of the post after a busy decode");
      bus_defaults();
      settle("slot freed after the decode");
    end

    // the response count full
    hold_b = 1;
    for (i = 0; i < 15; i = i + 1)
      ddr_write(FRAME_BUFFER + 64 + 2 * i, 16'h6600 + i[15:0], 1, 1);
    fork
      begin ddr_write(FRAME_BUFFER + 96, 16'h66ff, 1, 1); end
      begin #800; if (seen) fail("DTACK with 15 responses owed"); b_allow = 1; end
    join
    if (mode != SAFE && t_rise != t_post) fail("DTACK away from the post after a full count");
    hold_b = 0;
    settle("full response count");
    #400;

    // a command, a DDR read and a doorbell behind unanswered writes
    hold_b = 1;
    ddr_write(TX_WINDOW + 16, 16'h7701, 1, 1);
    fork
      begin z_cycle(BOARD + ETH_TX, 0, 16'h0040, 1, 1); end
      begin #700; status_expect(REQUEST, 0); hold_b = 0; arm_take_write(ETH_TX, 16'h0040); end
    join
    #400; hold_b = 1;
    ddr_write(FRAME_BUFFER + 100, 16'h7702, 1, 1);
    fork
      begin ddr_read(FRAME_BUFFER + 100); end
      begin #700; if (seen) fail("read DTACK with a write unanswered"); hold_b = 0; end
    join
    #400; hold_b = 1;
    ddr_write(IO_WINDOW + 16, 16'h7703, 1, 1);
    fork
      begin z_cycle(BOARD + DOORBELL, 0, 16'h0001, 1, 1); end
      begin
        #700;
        if (seen) fail("doorbell DTACK with a write unanswered");
        status_expect(DOORBELL_PENDING, 0);
        hold_b = 0;
      end
    join
    status_expect(DOORBELL_PENDING, 1);
    arm_write(5'h00, 32'h20000000); arm_write(5'h00, 32'h0);
    settle("ordering");

    // an Amiga reset with the write posted: it still completes, once
    for (ch = 0; ch < 3; ch = ch + 1) begin
      hold_channels(ch);
      fork
        begin ddr_write(FRAME_BUFFER + 128 + 2 * ch, 16'h8800 + ch[15:0], 1, 1); end
        begin @(posedge awvalid); #150; niorst = 0; ncfgin = 0; end
      join
      #200; release_channels();
      settle("Amiga reset with a posted write");
      amiga_reset_end();
      plain_write(FRAME_BUFFER + 140 + 2 * ch, 16'h8900 + ch[15:0], 1, 1);
      settle("after an Amiga reset");
    end

    // a fabric reset with AW, W or both unaccepted: posted again, once
    for (ch = 0; ch < 3; ch = ch + 1) begin
      hold_channels(ch);
      fork
        begin ddr_write(FRAME_BUFFER + 160 + 2 * ch, 16'h9900 + ch[15:0], 1, 1); end
        begin
          @(posedge awvalid); #400;
          if (mode == SAFE && seen) fail("DTACK before the AXI handshake");
          @(negedge clk); aresetn = 0; release_channels();
          #300; fabric_reset_end();
        end
      join
      settle("fabric reset with a half accepted write");
      if (mode == SAFE && t_rise <= t_fabric) fail("safe DTACK ahead of the repeated write");
      plain_write(FRAME_BUFFER + 170 + 2 * ch, 16'h9a00 + ch[15:0], 1, 1);
      settle("after a fabric reset");
    end

    if (mode != SAFE) begin
      // the next cycle arrives while the lost write still waits
      hold_channels(2);
      ddr_write(FRAME_BUFFER + 180, 16'haa01, 1, 1);
      @(negedge clk); aresetn = 0; release_channels();
      fork
        begin ddr_write(FRAME_BUFFER + 182, 16'haa02, 1, 1); end
        begin #700; if (seen) fail("DTACK while m00 is in reset"); fabric_reset_end(); end
      join
      if (t_rise != t_post) fail("DTACK away from the post behind a repeated write");
      settle("write behind a lost one");
    end

    if (mode == EARLY) begin
      // a fabric reset between the early DTACK and the post: the cycle ends
      // as usual, the write follows once and brings no second DTACK
      keep_doe = 1;
      fork
        begin ddr_write(FRAME_BUFFER + 184, 16'haa03, 1, 1); end
        begin @(posedge dtack); @(negedge clk); aresetn = 0; end
      join
      if (w_done != sent - 1) fail("a write reached DDR during the fabric reset");
      rises = 0;
      fabric_reset_end();
      settle("early DTACK across a fabric reset");
      if (rises != 0) fail("a DTACK after the cycle had ended");
      doe = 0; bus_defaults();
    end

    // No strobe: only the early path answers. None may write or stay selected.
    no_strobe = 1; keep_doe = 1; idle_ns = 0; no_answer = mode != EARLY;
    z_cycle(BOARD + FRAME_BUFFER + 186, 0, 16'hbb01, 1, 1);
    z_cycle(BOARD + TX_WINDOW + 20, 0, 16'hbb02, 1, 1);
    if (ovr) fail("override left asserted after abandoned write");
    doe = 0; bus_defaults();
    register_write(REGS);
    ddr_read(TX_WINDOW + 16);
    plain_write(FRAME_BUFFER + 188, 16'hbb03, 1, 1);
    settle("abandoned cycles");

    if (mode == EARLY) begin
      // an Amiga reset between the early DTACK and the strobes
      no_strobe = 1; keep_doe = 1;
      fork
        begin z_cycle(BOARD + FRAME_BUFFER + 190, 0, 16'hbb04, 1, 1); end
        begin @(posedge dtack); #20; niorst = 0; ncfgin = 0; end
      join
      bus_defaults(); doe = 0;
      amiga_reset_end();
      plain_write(FRAME_BUFFER + 192, 16'hbb05, 1, 1);
      settle("Amiga reset after an early DTACK");
    end

    ddr_read(FRAME_BUFFER + 174);
    plain_write(FRAME_BUFFER + 200, 16'hcc01, 1, 1);
    settle("end");
    $display("RESULT PASS z2 %s write path: %0d writes, /AS to DTACK %0d ns", name, w_done, as_to_dtack);
    $finish;
  end

  initial begin
    #400000;
    fail($sformatf("watchdog: %0d writes driven, %0d in DDR", sent, w_done));
  end
endmodule
