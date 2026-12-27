`timescale 1ns/1ps
/*
 * The Zorro III bus probe (ZORRO_BUS_PROBE, docs/zorro-bus-probe.md) through
 * production MNTZorro:
 *   - its counters, minima, maxima and histograms against the times this
 *     bench takes at the pins, for memory writes, memory reads and every
 *     answered cycle;
 *   - a clear, and an Amiga reset clearing the control word;
 *   - the probe counts cycles on the safe write path like any other;
 *   - the stock write path, which is the fast path the firmware selects with
 *     slv_reg6[1], and each experimental one: every write reaches
 *     DDR once with its own address, data and strobes, also when the master
 *     ends the cycle as early as it may; the gated path asserts DTACK with
 *     the strobes and not before, the early path before them;
 *   - the DTACK delay adds exactly its clocks;
 *   - with the firmware's early write selected as well (slv_reg6[2], the
 *     level fastest), gate, early and delay still decide the timing of a
 *     write with the port free, as they do without it;
 *   - a posted write that the fabric reset takes before its handshake, after
 *     the bus cycle had its DTACK, reaches DDR once when the reset ends.
 * The result line prints /FCS to DTACK at the pins for each write path.
 */
module bus_probe_tb;
  localparam [31:0] BOARD = 32'h48000000;
  localparam [31:0] REGS = 32'h1000, MEM = 32'h51000;   // offsets in the board
  localparam [31:0] CAP = 32'h500, CTRL = 32'h504, CYCLES = 32'h508, GAPS = 32'h50c,
    SUM_STROBE = 32'h510, SUM_DTACK = 32'h514, SUM_LOW = 32'h518, SUM_GAP = 32'h51c,
    MIN = 32'h520, MAX = 32'h524, HIST = 32'h800;
  localparam [15:0] RUN = 16'h0001, CLEAR = 16'h0002, CLASS_WR = 16'h0000,
    CLASS_RD = 16'h0004, CLASS_ANY = 16'h0008, GATE = 16'h0010,
    EARLY_ACK = 16'h0040;
  // slv_reg6: the firmware's choice of write path and read-ahead
  localparam [31:0] R6_FAST = 32'h2, R6_EARLY = 32'h4, R6_AHEAD = 32'h8;
  localparam integer CLK = 10;

  reg clk = 0;
  always #5 clk = ~clk;

  reg [22:0] za = 0; reg za_oe = 0;
  reg [15:0] zd = 0; reg zd_oe = 0;
  wire [22:0] zaddr = za_oe ? za : 23'bz;
  wire [15:0] zdata = zd_oe ? zd : 16'bz;
  reg zread = 1, nfcs = 1, doe = 0, nds_hi = 1, nds_lo = 1, niorst = 1;
  wire dtack, datadir, addrdir;

  wire [31:0] araddr, awaddr, wdata;
  wire [3:0] arlen, wstrb;
  wire arvalid, awvalid, wvalid, bready;
  reg [31:0] rdata = 0;
  reg rvalid = 0, rlast = 0, bvalid = 0;
  reg aresetn = 1;              // the fabric reset
  reg hold = 0;                 // stall the m00 write address and data channels

  MNTZorro_v0_1_S00_AXI dut (
    .ZORRO_ADDR(zaddr), .ZORRO_DATA(zdata), .ZORRO_NBGN(1'b1), .ZORRO_READ(zread),
    .ZORRO_NUDS(nds_hi), .ZORRO_NLDS(nds_hi), .ZORRO_NDS1(nds_lo), .ZORRO_NDS0(nds_lo),
    .ZORRO_NCCS(1'b1), .ZORRO_NFCS(nfcs), .ZORRO_DOE(doe),
    .ZORRO_NIORST(niorst), .ZORRO_NCFGIN(1'b1), .ZORRO_E7M(1'b0),
    .ZORRO_C28D(1'b0), .ZORRO_NDTACK(dtack),
    .ZORRO_DATADIR(datadir), .ZORRO_ADDRDIR(addrdir),
    .m00_axi_aclk(clk), .m00_axi_aresetn(aresetn),
    .m00_axi_awready(!hold), .m00_axi_awvalid(awvalid), .m00_axi_awaddr(awaddr),
    .m00_axi_wready(!hold), .m00_axi_wvalid(wvalid), .m00_axi_wdata(wdata), .m00_axi_wstrb(wstrb),
    .m00_axi_bresp(2'b00), .m00_axi_bvalid(bvalid), .m00_axi_bready(bready),
    .m00_axi_arready(1'b1), .m00_axi_araddr(araddr), .m00_axi_arlen(arlen), .m00_axi_arvalid(arvalid),
    .m00_axi_rdata(rdata), .m00_axi_rresp(2'b00), .m00_axi_rlast(rlast), .m00_axi_rvalid(rvalid),
    .m01_axi_aclk(clk), .m01_axi_aresetn(1'b1), .m01_axi_awready(1'b1),
    .m01_axi_wready(1'b1), .m01_axi_bresp(2'b00), .m01_axi_bvalid(1'b0),
    .video_control_vblank_in(2'b00), .source_sync_diagnostic(64'd0),
    .S_AXI_ACLK(clk), .S_AXI_ARESETN(1'b1), .S_AXI_AWADDR(0), .S_AXI_AWPROT(3'b0),
    .S_AXI_AWVALID(1'b0), .S_AXI_WDATA(0), .S_AXI_WSTRB(0), .S_AXI_WVALID(1'b0),
    .S_AXI_BREADY(1'b1), .S_AXI_ARADDR(0), .S_AXI_ARPROT(3'b0),
    .S_AXI_ARVALID(1'b0), .S_AXI_RREADY(1'b1)
  );

  integer errors = 0;
  task fail(input string what);
    begin
      errors = errors + 1;
      if (errors <= 40) $display("FAIL at %0t: %s", $time, what);
    end
  endtask

  // DDR: every word changes when gen does, which is the ARM writing memory;
  // the last full write from the bus is kept as well
  reg [31:0] gen = 0;
  reg ovr_valid = 0; reg [31:0] ovr_addr = 0, ovr_data = 0;
  function [31:0] memg(input [31:0] a, input [31:0] g);
    memg = ((a & 32'hfffffffc) * 32'h9e3779b1) ^ 32'h5a5a1234 ^ (g * 32'h01000193);
  endfunction
  function [31:0] mem(input [31:0] a);
    mem = (ovr_valid && (a & 32'hfffffffc) == ovr_addr) ? ovr_data : memg(a, gen);
  endfunction
  function [31:0] swapped(input [31:0] r);
    swapped = {r[7:0], r[15:8], r[23:16], r[31:24]};
  endfunction

  // -- m00 read slave: the first beat six clocks later, then one a clock ----------
  reg r_busy = 0; reg [31:0] r_addr = 0; integer r_wait = 0, r_left = 0, ar_count = 0;
  always @(posedge clk) begin
    rvalid <= 0; rlast <= 0;
    if (!aresetn) begin
      r_busy <= 0;
    end else if (arvalid && !r_busy) begin
      r_busy <= 1; r_addr <= araddr; r_wait <= 6; r_left <= arlen; ar_count = ar_count + 1;
    end else if (r_busy) begin
      if (r_wait > 0) r_wait <= r_wait - 1;
      else begin
        rvalid <= 1; rlast <= (r_left == 0); rdata <= mem(r_addr); r_addr <= r_addr + 4;
        if (r_left == 0) r_busy <= 0; else r_left <= r_left - 1;
      end
    end
  end

  // -- m00 write slave: the last write and how many there were ------------------
  integer w_count = 0, w_owed = 0;
  reg [31:0] w_addr = 0, w_data = 0;
  reg [3:0] w_strb = 0;
  always @(posedge clk) begin
    bvalid <= 0;
    if (w_owed > 0 && !bvalid) begin bvalid <= 1; w_owed = w_owed - 1; end
    if (awvalid && !hold && aresetn) begin
      w_count = w_count + 1; w_owed = w_owed + 1;
      w_addr = awaddr; w_data = wdata; w_strb = wstrb;
      if (wstrb == 4'hf) begin ovr_valid = 1; ovr_addr = awaddr; ovr_data = wdata; end
    end
  end

  // -- the bus, as this bench drives it ---------------------------------------------
  // times of the last cycle at the pins, in ns
  integer c_dtack = 0, c_low = 0, c_strobe = 0;
  integer c_dtack_reg = 0;      // /FCS to the dtack register, which DOE gates at the pin
  reg c_dtack_first = 0;        // DTACK was there before the strobes
  time t_fall = 0, t_rise = 0;
  always @(posedge dut.dtack) c_dtack_reg = $time - t_fall;
  reg [31:0] pins = 0;
  integer phase = 0;

  // One cycle. strobes: 2'b11 a longword, 2'b10 the upper word, 2'b01 the
  // lower. The master ends the cycle react ns after DTACK, but holds its
  // strobes 40 ns at least, and starts the next address phase gap ns later.
  task cycle(input [31:0] a, input rd, input [31:0] value, input [1:0] strobes,
             input integer react, input integer gap);
    integer t;
    time t_ds;
    begin
      phase = (phase + 3) % 10;
      #(phase);
      za = {a[23:2], 1'b0}; zd = {a[31:24], 8'h00}; za_oe = 1; zd_oe = 1; zread = rd;
      #30 nfcs = 0; t_fall = $time;
      #30 begin za_oe = 0; zd_oe = 0; end
      if (!rd) begin za = {value[15:0], 7'b0}; zd = value[31:16]; za_oe = 1; zd_oe = 1; end
      #10 doe = 1;
      #5 begin c_dtack_first = dtack; nds_hi = !strobes[1]; nds_lo = !strobes[0]; end
      t_ds = $time;
      c_strobe = t_ds - t_fall;
      for (t = 0; t < 4000 && !dtack; t = t + 1) #1;
      if (!dtack) fail("no DTACK");
      c_dtack = $time - t_fall;
      pins = {zdata, zaddr[22:7]};
      #(react);
      if ($time - t_ds < 40) #(40 - ($time - t_ds));
      nds_hi = 1; nds_lo = 1; doe = 0; nfcs = 1; za_oe = 0; zd_oe = 0;
      t_rise = $time;
      c_low = t_rise - t_fall;
      #(gap);
    end
  endtask

  task reg_read(input [31:0] off, output [31:0] value);
    begin
      cycle(BOARD + REGS + off, 1, 0, 2'b11, 10, 80);
      value = pins;
    end
  endtask
  task control(input [15:0] value);
    begin
      cycle(BOARD + REGS + CTRL, 0, {value, 16'h0000}, 2'b10, 10, 80);
    end
  endtask
  task expect_reg(input [31:0] off, input [31:0] want, input string what);
    reg [31:0] got;
    begin
      reg_read(off, got);
      if (got !== want) fail($sformatf("%s: got %h want %h", what, got, want));
    end
  endtask

  // what the bench saw of the cycles the probe should have counted
  integer n = 0, n_gap = 0, s_strobe = 0, s_dtack = 0, s_low = 0, s_gap = 0;
  integer lo_low = 0, hi_low = 0;
  reg counted = 0;              // the last cycle belongs to the class
  time counted_rise = 0;
  always @(negedge nfcs) if (counted) begin
    counted = 0;
    if ($time - counted_rise < 255 * CLK) begin
      n_gap = n_gap + 1; s_gap = s_gap + ($time - counted_rise);
    end
  end
  task note;                    // the cycle just driven is in the class
    begin
      n = n + 1; s_strobe = s_strobe + c_strobe; s_dtack = s_dtack + c_dtack; s_low = s_low + c_low;
      if (n == 1 || c_low < lo_low) lo_low = c_low;
      if (n == 1 || c_low > hi_low) hi_low = c_low;
      counted = 1; counted_rise = t_rise;
    end
  endtask
  task forget;
    begin
      n = 0; n_gap = 0; s_strobe = 0; s_dtack = 0; s_low = 0; s_gap = 0; counted = 0;
    end
  endtask

  // The probe's figures against the bench's. A time between two bus inputs
  // is exact to a clock; DTACK is seen a clock after the register and the
  // inputs two clocks after the pin, so /FCS to DTACK reads one to two
  // clocks short.
  task compare(input string what);
    reg [31:0] v, vmin, vmax;
    integer i, h, total, low, high;
    begin
      reg_read(CYCLES, v);
      if (v != n) fail($sformatf("%s: %0d cycles counted, %0d driven", what, v, n));
      reg_read(GAPS, v);
      if (v != n_gap) fail($sformatf("%s: %0d gaps counted, %0d driven", what, v, n_gap));
      reg_read(SUM_LOW, v);
      if (v * CLK > s_low + n * CLK || v * CLK < s_low - n * CLK)
        fail($sformatf("%s: /FCS low %0d clocks against %0d ns", what, v, s_low));
      reg_read(SUM_STROBE, v);
      if (v * CLK > s_strobe + n * CLK || v * CLK < s_strobe - n * CLK)
        fail($sformatf("%s: strobe %0d clocks against %0d ns", what, v, s_strobe));
      reg_read(SUM_GAP, v);
      if (v * CLK > s_gap + n_gap * CLK || v * CLK < s_gap - n_gap * CLK)
        fail($sformatf("%s: gap %0d clocks against %0d ns", what, v, s_gap));
      reg_read(SUM_DTACK, v);
      if (v * CLK > s_dtack - n * CLK / 2 || v * CLK < s_dtack - n * CLK * 5 / 2)
        fail($sformatf("%s: DTACK %0d clocks against %0d ns", what, v, s_dtack));
      reg_read(MIN, vmin);
      reg_read(MAX, vmax);
      low = vmin[15:8]; high = vmax[15:8];
      if (n != 0 &&
          (low * CLK > lo_low + CLK || low * CLK < lo_low - CLK || high * CLK > hi_low + CLK || high * CLK < hi_low - CLK))
        fail($sformatf("%s: /FCS low from %0d to %0d clocks against %0d to %0d ns", what, low, high, lo_low, hi_low));
      for (h = 0; h < 4; h = h + 1) begin
        total = 0;
        for (i = 0; i < 64; i = i + 1) begin
          reg_read(HIST + (h * 64 + i) * 4, v);
          total = total + v;
          if (h == 0 && v != 0 && (i < low || i > high))
            fail($sformatf("%s: /FCS low histogram has %0d clocks, outside %0d to %0d", what, i, low, high));
        end
        if (total != (h == 3 ? n_gap : n))
          fail($sformatf("%s: histogram %0d holds %0d cycles", what, h, total));
      end
    end
  endtask

  task arm(input [15:0] bits);
    begin
      control(bits | RUN | CLEAR);
      #3000;                    // the clear wipes the histograms
      forget;
    end
  endtask

  // -- the write paths -------------------------------------------------------------
  integer writes_seen = 0;
  task write_checked(input [31:0] off, input [31:0] value, input [1:0] strobes,
                     input integer react, input integer gap, input string what);
    reg [3:0] want;
    begin
      writes_seen = w_count;
      cycle(BOARD + off, 0, value, strobes, react, gap);
      #60;                      // an early-acknowledged write is posted after the cycle
      want = {strobes[0], strobes[0], strobes[1], strobes[1]};
      if (w_count != writes_seen + 1) fail($sformatf("%s: %0d writes reached DDR", what, w_count - writes_seen));
      else if (w_addr !== `ARM_MEMORY_START + off || w_data !== swapped(value) || w_strb !== want)
        fail($sformatf("%s: DDR got %h %h strobes %b, want %h %h strobes %b", what, w_addr, w_data, w_strb,
                       `ARM_MEMORY_START + off, swapped(value), want));
    end
  endtask

  // sixteen longwords, three partial writes and four that end as early as
  // the bus allows; the mean /FCS to DTACK of the longwords, in ns, and how
  // many of them had DTACK before their strobes
  integer reg_ns = 0;           // the same mean for the dtack register
  task write_path(input [15:0] bits, input string what, output integer dtack_ns, output integer first);
    integer i, sum, sum_reg;
    begin
      control(bits);
      sum = 0; first = 0; sum_reg = 0;
      for (i = 0; i < 16; i = i + 1) begin
        write_checked(MEM + i * 4, 32'h13570000 + i * 32'h01010101 + bits, 2'b11, 15, 50, what);
        sum = sum + c_dtack;
        sum_reg = sum_reg + c_dtack_reg;
        if (c_dtack_first) first = first + 1;
      end
      reg_ns = sum_reg / 16;
      write_checked(MEM + 32'h100, 32'hcafe0000, 2'b10, 15, 50, {what, ", upper word"});
      write_checked(MEM + 32'h104, 32'h0000f00d, 2'b01, 15, 50, {what, ", lower word"});
      for (i = 0; i < 4; i = i + 1)
        write_checked(MEM + 32'h200 + i * 4, 32'h600dd00d ^ (i * 32'h11111111), 2'b11, 0, 20,
                      {what, ", shortest cycle"});
      expect_reg(MEM - REGS + 32'h20c, swapped(mem(`ARM_MEMORY_START + MEM + 32'h20c)), {what, ": read afterwards"});
      dtack_ns = sum / 16;
    end
  endtask

  // -- memory read-ahead ---------------------------------------------------------------
  // a read that must show what DDR holds now
  task read_fresh(input [31:0] off, input integer gap, input string what);
    begin
      cycle(BOARD + off, 1, 0, 2'b11, 10, gap);
      if (pins !== swapped(mem(`ARM_MEMORY_START + off)))
        fail($sformatf("%s: read %h at %h, DDR holds %h", what, pins, off, swapped(mem(`ARM_MEMORY_START + off))));
    end
  endtask

  integer hit_ns = 0, miss_ns = 0;
  task read_ahead(input [31:0] r6, input string what);
    integer i, n0, hits, misses, sum_hit, sum_miss;
    reg [31:0] a, old;
    begin
      dut.slv_reg6 = r6;
      repeat (4) @(posedge clk);
      control(16'h0000);
      gen = gen + 1;

      // forty longwords going up: three lines of sixteen
      a = MEM + 32'h1000;
      n0 = ar_count; hits = 0; misses = 0; sum_hit = 0; sum_miss = 0;
      for (i = 0; i < 40; i = i + 1) begin
        writes_seen = ar_count;
        read_fresh(a + i * 4, 60 + (i % 3) * 40, {what, ": going up"});
        if (ar_count == writes_seen) begin hits = hits + 1; sum_hit = sum_hit + c_dtack; end
        else begin misses = misses + 1; sum_miss = sum_miss + c_dtack; end
      end
      if (ar_count - n0 != 3 || misses != 3)
        fail($sformatf("%s: %0d DDR reads for forty longwords going up, want 3", what, ar_count - n0));
      hit_ns = sum_hit / hits; miss_ns = sum_miss / misses;
      if (hit_ns + 50 > miss_ns)
        fail($sformatf("%s: an answer from the line takes %0d ns, one from DDR %0d ns", what, hit_ns, miss_ns));

      // the same address again, and one below, go to DDR
      gen = gen + 1;
      read_fresh(a + 39 * 4, 60, {what, ": the same address again"});
      gen = gen + 1;
      read_fresh(a + 37 * 4, 60, {what, ": an address below"});

      // An answer from the line is as old as the line: with nothing in
      // between it is what DDR held when the line was read.
      a = MEM + 32'h2000;
      read_fresh(a, 60, {what, ": first of a line"});
      old = swapped(memg(`ARM_MEMORY_START + a + 4, gen));
      gen = gen + 1;
      n0 = ar_count;
      cycle(BOARD + a + 4, 1, 0, 2'b11, 10, 60);
      if (ar_count != n0 || pins !== old)
        fail($sformatf("%s: the second longword of a line was not answered from it", what));
      // ... but not sixteen microseconds later
      #20000;
      read_fresh(a + 8, 60, {what, ": an old line"});

      // a write to the card retires the line, wherever it goes
      a = MEM + 32'h3000;
      read_fresh(a, 60, {what, ": before a write"});
      cycle(BOARD + MEM + 32'h400, 0, 32'h0a0b0c0d, 2'b11, 15, 60);
      gen = gen + 1;
      read_fresh(a + 4, 60, {what, ": after a write elsewhere"});
      // ... and a write into the line is read back
      cycle(BOARD + a + 12, 0, 32'h76543210, 2'b11, 15, 60);
      read_fresh(a + 8, 60, {what, ": below a write into the line"});
      read_fresh(a + 12, 60, {what, ": a write into the line"});
      if (pins !== 32'h76543210) fail($sformatf("%s: the bench lost the write it checks", what));
      ovr_valid = 0;

      // so do a register read and a register write
      a = MEM + 32'h4000;
      read_fresh(a, 60, {what, ": before a register read"});
      reg_read(CAP, v);
      gen = gen + 1;
      read_fresh(a + 4, 60, {what, ": after a register read"});
      read_fresh(a + 8, 60, {what, ": before a register write"});
      control(16'h0000);
      gen = gen + 1;
      read_fresh(a + 12, 60, {what, ": after a register write"});

      // and the interrupt line, in both directions
      a = MEM + 32'h5000;
      @(posedge clk) dut.slv_reg5 = 32'h2;
      repeat (3) @(posedge clk);
      read_fresh(a, 60, {what, ": before an interrupt"});
      @(posedge clk) dut.slv_reg5 = 32'h3;
      repeat (3) @(posedge clk);
      gen = gen + 1;
      read_fresh(a + 4, 60, {what, ": after the interrupt line rose"});
      read_fresh(a + 8, 60, {what, ": before the interrupt ends"});
      @(posedge clk) dut.slv_reg5 = 32'h2;
      repeat (3) @(posedge clk);
      gen = gen + 1;
      read_fresh(a + 12, 60, {what, ": after the interrupt line fell"});

      // a fabric reset
      a = MEM + 32'h6000;
      read_fresh(a, 60, {what, ": before a fabric reset"});
      @(posedge clk) aresetn = 0;
      repeat (3) @(posedge clk);
      aresetn = 1;
      repeat (3) @(posedge clk);
      gen = gen + 1;
      read_fresh(a + 4, 60, {what, ": after a fabric reset"});

      // a line stops at a 4 KB boundary of DDR
      a = MEM + 32'h7ff0;
      n0 = ar_count;
      for (i = 0; i < 8; i = i + 1)
        read_fresh(a + i * 4, 60, {what, ": across a 4 KB boundary"});
      if (ar_count - n0 != 2)
        fail($sformatf("%s: %0d DDR reads across a 4 KB boundary, want 2", what, ar_count - n0));

      // every other longword of a line is answered from it as well
      a = MEM + 32'h7000;
      n0 = ar_count;
      for (i = 0; i < 8; i = i + 1)
        read_fresh(a + i * 8, 60, {what, ": every other longword"});
      if (ar_count - n0 != 1)
        fail($sformatf("%s: %0d DDR reads for every other longword of a line, want 1", what, ar_count - n0));

      // words of one longword, then the next longword
      a = MEM + 32'h8000;
      cycle(BOARD + a, 1, 0, 2'b10, 10, 60);
      if (pins !== swapped(mem(`ARM_MEMORY_START + a))) fail({what, ": upper word"});
      cycle(BOARD + a, 1, 0, 2'b01, 10, 60);
      if (pins !== swapped(mem(`ARM_MEMORY_START + a))) fail({what, ": lower word"});
      read_fresh(a + 4, 60, {what, ": after two words"});

      // the windows below card memory are not read ahead
      n0 = ar_count;
      cycle(BOARD + 32'h8000, 1, 0, 2'b11, 10, 60);
      cycle(BOARD + 32'h8004, 1, 0, 2'b11, 10, 60);
      if (ar_count - n0 != 2) fail({what, ": the transmit window was read ahead"});

      // reads and writes in turn, as a copy within the card does
      a = MEM + 32'h9000;
      for (i = 0; i < 12; i = i + 1) begin
        gen = gen + 1;
        read_fresh(a + i * 4, 40, {what, ": copy, read"});
        cycle(BOARD + a + 32'h800 + i * 4, 0, 32'hc0de0000 + i, 2'b11, 0, 20);
      end
      ovr_valid = 0;
    end
  endtask

  integer i, d_stock, d_gate, d_early, d_delay, f_stock, f_gate, f_early, f_delay;
  integer d_early1, f_early1, r_early, r_early1;
  integer d_gate2, d_early2, d_delay2, f_gate2, f_early2, f_delay2, r_early2;
  integer hit0, miss0, hit1;
  reg [31:0] v;
  initial begin
    dut.slv_reg0 = 0;
    dut.slv_reg4 = 3;
    dut.slv_reg6 = 0;           // the safe write path, as at power-up
    repeat (20) @(posedge clk);
    dut.z3_ram_low = BOARD;
    dut.z3_confdone = 1;
    dut.zorro_state = 9;        // CONFIGURED: derives the window bounds
    repeat (20) @(posedge clk);

    expect_reg(CAP, 32'h5a425001, "capability");
    expect_reg(CTRL, 32'h00000000, "control after power-up");

    // memory writes on the safe path
    arm(CLASS_WR);
    for (i = 0; i < 12; i = i + 1) begin
      cycle(BOARD + MEM + i * 4, 0, 32'h5afe0000 + i, 2'b11, 10 + (i % 4) * 20, 40 + (i % 5) * 30);
      note;
    end
    cycle(BOARD + MEM, 0, 32'h5afe2222, 2'b11, 10, 3000);   // its gap is too long to count
    note;
    control(CLASS_WR);
    compare("memory writes, safe path");

    // the rest runs on the fast path, the probe's stock path
    dut.slv_reg6 = 2;
    repeat (4) @(posedge clk);

    // memory writes, with reads and register cycles in between that the
    // class leaves out
    arm(CLASS_WR);
    for (i = 0; i < 24; i = i + 1) begin
      cycle(BOARD + MEM + i * 4, 0, 32'h11110000 + i, 2'b11, 10 + (i % 4) * 20, 40 + (i % 5) * 30);
      note;
      if (i % 6 == 5) cycle(BOARD + MEM + i * 4, 1, 0, 2'b11, 10, 60);
      if (i % 8 == 7) reg_read(CAP, v);
    end
    cycle(BOARD + MEM, 0, 32'h22220000, 2'b11, 10, 3000);   // its gap is too long to count
    note;
    control(CLASS_WR);          // stop; this cycle still counts the one before
    expect_reg(CTRL, {16'h0000, CLASS_WR}, "control stopped");
    compare("memory writes");

    // memory reads
    arm(CLASS_RD);
    for (i = 0; i < 12; i = i + 1) begin
      cycle(BOARD + MEM + i * 4, 1, 0, 2'b11, 10 + (i % 3) * 20, 50 + (i % 4) * 20);
      if (pins !== swapped(mem(`ARM_MEMORY_START + MEM + i * 4))) fail("memory read data");
      note;
      if (i % 4 == 3) cycle(BOARD + MEM + i * 4, 0, 32'h33330000 + i, 2'b11, 10, 60);
    end
    control(CLASS_RD);
    compare("memory reads");

    // every answered cycle, but not the write that armed the probe
    arm(CLASS_ANY);
    for (i = 0; i < 10; i = i + 1) begin
      case (i % 3)
        0: cycle(BOARD + MEM + i * 4, 0, 32'h44440000 + i, 2'b11, 10, 60);
        1: cycle(BOARD + MEM + i * 4, 1, 0, 2'b11, 10, 60);
        default: cycle(BOARD + REGS + CAP, 1, 0, 2'b11, 10, 60);
      endcase
      note;
    end
    control(CLASS_ANY);
    compare("every cycle");

    // a clear empties everything
    arm(CLASS_WR);
    control(CLASS_WR);
    compare("after a clear");
    expect_reg(MIN, 32'hffffffff, "minima after a clear");
    expect_reg(MAX, 32'h00000000, "maxima after a clear");

    // the write paths
    write_path(16'h0000, "stock path", d_stock, f_stock);
    write_path(GATE, "DTACK from the strobes", d_gate, f_gate);
    write_path(EARLY_ACK, "early DTACK", d_early, f_early);
    r_early = reg_ns;
    // the release early path has DTACK a clock sooner than the probe's
    dut.slv_reg6 = R6_FAST | R6_EARLY;
    repeat (4) @(posedge clk);
    write_path(16'h0000, "the early path", d_early1, f_early1);
    r_early1 = reg_ns;
    dut.slv_reg6 = R6_FAST;
    repeat (4) @(posedge clk);
    if (f_early1 != 16 || d_early1 > d_early)
      fail($sformatf("the early path: %0d of 16 writes had DTACK before their strobes, %0d ns against %0d",
                     f_early1, d_early1, d_early));
    // means over sixteen cycles of differing phase: a nanosecond either way
    if (r_early - r_early1 < CLK - 1 || r_early - r_early1 > CLK + 1)
      fail($sformatf("the dtack register: the probe's early path %0d ns, the release one %0d ns",
                     r_early, r_early1));
    write_path(16'h0500, "five clocks later", d_delay, f_delay);
    if (!(d_stock > d_gate && d_gate >= d_early))
      fail($sformatf("DTACK not earlier: stock %0d, from the strobes %0d, early %0d ns", d_stock, d_gate, d_early));
    if (f_stock != 0 || f_gate != 0 || f_early != 16)
      fail($sformatf("DTACK before the strobes in %0d stock, %0d gated and %0d early writes of 16", f_stock, f_gate, f_early));
    if (d_delay != d_stock + 5 * CLK)
      fail($sformatf("delay of five clocks: %0d ns against %0d ns stock", d_delay, d_stock));

    // the same three paths with the release early write selected: the probe's
    // figures from above are what they must measure (a nanosecond or two of
    // phase either way)
    dut.slv_reg6 = R6_FAST | R6_EARLY | R6_AHEAD;
    repeat (4) @(posedge clk);
    write_path(GATE, "DTACK from the strobes, early write selected", d_gate2, f_gate2);
    write_path(EARLY_ACK, "early DTACK, early write selected", d_early2, f_early2);
    r_early2 = reg_ns;
    write_path(16'h0500, "five clocks later, early write selected", d_delay2, f_delay2);
    dut.slv_reg6 = R6_FAST;
    repeat (4) @(posedge clk);
    if (f_gate2 != f_gate || d_gate2 > d_gate + 2 || d_gate2 < d_gate - 2)
      fail($sformatf("gate with the early write selected: %0d ns and %0d writes with DTACK before the strobes, want %0d and %0d",
                     d_gate2, f_gate2, d_gate, f_gate));
    if (f_early2 != f_early || r_early2 > r_early + 2 || r_early2 < r_early - 2)
      fail($sformatf("early with the early write selected: dtack register %0d ns, %0d writes with DTACK before the strobes, want %0d and %0d",
                     r_early2, f_early2, r_early, f_early));
    if (f_delay2 != f_delay || d_delay2 > d_delay + 2 || d_delay2 < d_delay - 2)
      fail($sformatf("delay with the early write selected: %0d ns and %0d writes with DTACK before the strobes, want %0d and %0d",
                     d_delay2, f_delay2, d_delay, f_delay));

    // the read-ahead line, with each write path
    read_ahead(R6_FAST | R6_AHEAD, "read-ahead");
    hit0 = hit_ns; miss0 = miss_ns;
    read_ahead(R6_AHEAD, "read-ahead on the safe path");
    read_ahead(R6_FAST | R6_EARLY | R6_AHEAD, "read-ahead with the early path");
    hit1 = hit_ns;
    // without its bit nothing is read ahead
    dut.slv_reg6 = R6_FAST;
    repeat (4) @(posedge clk);
    i = ar_count;
    read_fresh(MEM + 32'ha000, 60, "no read-ahead");
    read_fresh(MEM + 32'ha004, 60, "no read-ahead");
    if (ar_count - i != 2) fail("read-ahead without its bit");

    // The fabric reset takes a posted write that AXI has not accepted. The
    // bus cycle had its DTACK and is over; the write still reaches DDR, once.
    control(16'h0000);
    hold = 1;
    writes_seen = w_count;
    cycle(BOARD + MEM + 32'h300, 0, 32'hfab01234, 2'b11, 15, 50);
    if (w_count != writes_seen) fail("a stalled write reached DDR");
    @(posedge clk) aresetn = 0;
    repeat (3) @(posedge clk);
    aresetn = 1;
    repeat (3) @(posedge clk);
    hold = 0;
    #100;
    if (w_count != writes_seen + 1) fail($sformatf("after a fabric reset %0d writes reached DDR", w_count - writes_seen));
    else if (w_addr !== `ARM_MEMORY_START + MEM + 32'h300 || w_data !== swapped(32'hfab01234) || w_strb !== 4'hf)
      fail("the write posted again after a fabric reset is not the one that was lost");
    write_checked(MEM + 32'h304, 32'h0badf00d, 2'b11, 15, 50, "write after a fabric reset");

    // an Amiga reset puts the stock path back
    control(EARLY_ACK | GATE | RUN);
    niorst = 0; #300 niorst = 1; #300;
    dut.z3_ram_low = BOARD;
    dut.z3_confdone = 1;
    dut.zorro_state = 9;
    repeat (20) @(posedge clk);
    expect_reg(CTRL, 32'h00000000, "control after an Amiga reset");

    if (errors != 0) begin
      $display("RESULT FAIL z3 bus probe: %0d error(s)", errors);
      $fatal(1, "bus probe test failed");
    end
    $display("RESULT PASS z3 bus probe, /FCS to DTACK ns: stock %0d, from the strobes %0d, early %0d",
             d_stock, d_gate, d_early);
    $display("RESULT PASS z3 bus probe paths decide with the release early write selected, ns: from the strobes %0d, early %0d (register), five clocks later %0d",
             d_gate2, r_early2, d_delay2);
    $display("INFO the dtack register for early writes: %0d ns after /FCS on the probe's path, %0d on the release one; reads from DDR %0d ns, from the line %0d and %0d ns",
             r_early, r_early1, miss0, hit0, hit1);
    $finish;
  end

  initial begin #20000000 $display("RESULT FAIL timeout"); $fatal(1, "timeout"); end
endmodule
