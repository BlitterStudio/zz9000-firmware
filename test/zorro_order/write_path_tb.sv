`timescale 1ns/1ps
/*
 * The two Zorro III memory write paths of a release build (no bus probe),
 * through production MNTZorro. slv_reg6[1] selects the path as the firmware
 * does: clear is the safe path, set the fast one.
 *   - on either path every write reaches DDR once, in order, with its own
 *     address, data and strobes: longwords, words, the Ethernet and SD/USB
 *     windows, cycles that end as early as the bus allows, and a read
 *     afterwards;
 *   - safe: DTACK comes after AXI has taken the write, however long that
 *     takes. Fast: DTACK comes with the post and does not wait, the write
 *     arrives when AXI takes it, and the next write waits for that;
 *   - with an AXI port that takes a write at once, the fast path answers
 *     exactly two clocks earlier;
 *   - the two strobe pairs of a longword need not arrive together: the fast
 *     path takes all four when they are less than one clock apart, the safe
 *     path when they are less than two;
 *   - a change of path applies to a cycle the fabric has not taken up yet,
 *     in either direction, and leaves alone a cycle that waits for its
 *     strobes or for AXI;
 *   - a fabric reset that takes a write before its handshake, or between
 *     its address and its data handshake: on the safe path the waiting
 *     cycle posts it again and only then gets its DTACK, on the fast path
 *     it is posted again after the cycle. Once either way;
 *   - an Amiga reset leaves the path as it is;
 *   - with the path, the backpressure on either AXI channel and fabric
 *     resets all changing at random under a stream of writes, no write is
 *     lost, doubled or reordered, and every cycle is one of the two paths.
 * The bench tells the paths apart by what it sees: when a cycle gets its
 * DTACK, DDR has the write (safe) or all but that one (fast).
 * The result line prints /FCS to DTACK at the pins for both paths.
 *
 * All of it runs on the main board alone and again on the second board of a
 * release build, Zorro III Fast RAM, with both boards configured through
 * autoconfig on the pins. Then, on either path, the two together: writes
 * that alternate between them, the first and last longword of the Fast RAM
 * window and the last of the main one, and cycles for other cards.
 *
 * +TRACE prints when each safe write got its DTACK and when DDR took it.
 * Built with WRITE_PATH_REFERENCE against an RTL copy from before the fast
 * path, the bench stops after the safe part, so that run_verilator.sh can
 * compare the two traces (REFERENCE_RTL).
 */
module write_path_tb;
  localparam [31:0] BOARD = 32'h48000000;
  localparam [31:0] MEM = 32'h51000;      // offset in each board
  localparam [31:0] SAFE = 32'h0, FAST = 32'h2;   // slv_reg6
  localparam integer CLK = 10;
  // Zorro III Fast RAM, which autoconfig offers once the firmware has set
  // slv_reg6[0]. An offset with FRAM set is an offset into that board. Its
  // DDR is where the firmware keeps it (Z3_FASTRAM_DDR_ADDRESS in memorymap.h).
  localparam [31:0] FRAM = 32'h80000000;
  localparam [31:0] FRAM_BASE = 32'h50000000;
  localparam [31:0] FRAM_DDR = 32'h2fe00000;
  localparam [31:0] FRAM_SIZE = 32'h10000000;
  localparam [31:0] MAIN_SIZE = 32'h08000000;
  reg [31:0] ready = 0;                   // slv_reg6[0]
  reg [31:0] area = MEM;                  // the test region the cases run in
  string board = "";                      // "Fast RAM " in that part, for the RESULT lines
  function [31:0] bus_addr(input [31:0] off);
    bus_addr = off[31] ? FRAM_BASE + off[30:0] : BOARD + off;
  endfunction
  function [31:0] phys(input [31:0] off);   // of card memory
    phys = off[31] ? FRAM_DDR + off[30:0] : `ARM_MEMORY_START + off;
  endfunction

  reg clk = 0;
  always #5 clk = ~clk;

  reg [22:0] za = 0; reg za_oe = 0;
  reg [15:0] zd = 0; reg zd_oe = 0;
  wire [22:0] zaddr = za_oe ? za : 23'bz;
  wire [15:0] zdata = zd_oe ? zd : 16'bz;
  reg zread = 1, nfcs = 1, doe = 0, nds_hi = 1, nds_lo = 1, niorst = 1;
  reg ncfgin = 1;               // low: the card may answer autoconfig
  wire dtack, datadir, addrdir;

  wire [31:0] araddr, awaddr, wdata;
  wire [3:0] arlen, wstrb;
  wire arvalid, awvalid, wvalid, bready;
  reg [31:0] rdata = 0;
  reg rvalid = 0, rlast = 0, bvalid = 0;
  reg aresetn = 1;              // the fabric reset
  reg hold = 0;                 // stall the m00 write address and data channels
  reg hold_aw = 0, hold_w = 0;  // or one of them
  wire aw_ready = !hold && !hold_aw && aresetn;
  wire w_ready = !hold && !hold_w && aresetn;

  MNTZorro_v0_1_S00_AXI dut (
    .ZORRO_ADDR(zaddr), .ZORRO_DATA(zdata), .ZORRO_NBGN(1'b1), .ZORRO_READ(zread),
    .ZORRO_NUDS(nds_hi), .ZORRO_NLDS(nds_hi), .ZORRO_NDS1(nds_lo), .ZORRO_NDS0(nds_lo),
    .ZORRO_NCCS(1'b1), .ZORRO_NFCS(nfcs), .ZORRO_DOE(doe),
    .ZORRO_NIORST(niorst), .ZORRO_NCFGIN(ncfgin), .ZORRO_E7M(1'b0),
    .ZORRO_C28D(1'b0), .ZORRO_NDTACK(dtack),
    .ZORRO_DATADIR(datadir), .ZORRO_ADDRDIR(addrdir),
    .m00_axi_aclk(clk), .m00_axi_aresetn(aresetn),
    .m00_axi_awready(aw_ready), .m00_axi_awvalid(awvalid), .m00_axi_awaddr(awaddr),
    .m00_axi_wready(w_ready), .m00_axi_wvalid(wvalid), .m00_axi_wdata(wdata), .m00_axi_wstrb(wstrb),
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

  function [31:0] mem(input [31:0] a);
    mem = ((a & 32'hfffffffc) * 32'h9e3779b1) ^ 32'h5a5a1234;
  endfunction
  function [31:0] swapped(input [31:0] r);
    swapped = {r[7:0], r[15:8], r[23:16], r[31:24]};
  endfunction
  function [31:0] xs(input [31:0] s);
    reg [31:0] x;
    begin
      x = s ^ (s << 13); x = x ^ (x >> 17); xs = x ^ (x << 5);
    end
  endfunction

  // -- m00 read slave: one beat, six clocks later -----------------------------
  reg r_busy = 0; reg [31:0] r_addr = 0; integer r_wait = 0;
  integer n_reads_ddr = 0;
  always @(posedge clk) begin
    rvalid <= 0; rlast <= 0;
    if (arvalid && !r_busy) begin
      r_busy <= 1; r_addr <= araddr; r_wait <= 6;
      n_reads_ddr = n_reads_ddr + 1;
    end else if (r_busy) begin
      if (r_wait > 0) r_wait <= r_wait - 1;
      else begin rvalid <= 1; rlast <= 1; rdata <= mem(r_addr); r_busy <= 0; end
    end
  end

  // -- m00 write slave: every write it takes, in order -------------------------
  // The address and the data channel are taken on their own; a write is in
  // DDR when it has both. A fabric reset drops half a write and the
  // responses still owed, as the interconnect does.
  localparam integer LOG = 4096;
  integer w_count = 0, w_owed = 0;
  reg [31:0] log_addr [0:LOG-1], log_data [0:LOG-1];
  reg [3:0] log_strb [0:LOG-1];
  reg trace = 0;
  integer trace_base = 0;       // writes before the part being traced
  time t_fall = 0;
  reg aw_got = 0, w_got = 0;
  reg [31:0] got_addr = 0, got_data = 0;
  reg [3:0] got_strb = 0;
  always @(posedge clk) begin
    bvalid <= 0;
    if (!aresetn) begin
      w_owed = 0; aw_got = 0; w_got = 0;
    end else begin
      if (w_owed > 0 && !bvalid) begin bvalid <= 1; w_owed = w_owed - 1; end
      if (awvalid && aw_ready) begin
        if (aw_got) fail("a second address before the data of the write ahead of it");
        aw_got = 1; got_addr = awaddr;
      end
      if (wvalid && w_ready) begin
        if (w_got) fail("a second data beat before the address of the write ahead of it");
        w_got = 1; got_data = wdata; got_strb = wstrb;
      end
      if (aw_got && w_got) begin
        log_addr[w_count % LOG] = got_addr; log_data[w_count % LOG] = got_data; log_strb[w_count % LOG] = got_strb;
        if (trace) $display("T ddr %0d %0d", w_count - trace_base, $time - t_fall);
        w_count = w_count + 1; w_owed = w_owed + 1;
        aw_got = 0; w_got = 0;
      end
    end
  end

  // -- the bus, as this bench drives it ---------------------------------------------
  integer c_dtack = 0;          // /FCS to DTACK of the last cycle at the pins, ns
  reg [31:0] pins = 0;
  integer phase = 0;
  integer skew = 0;             // ns the lower strobes come after the upper ones
  integer ds_late = 0;          // ns the strobes come later than usual

  // One cycle. strobes: 2'b11 a longword, 2'b10 the upper word, 2'b01 the
  // lower. The master ends the cycle react ns after DTACK, but holds its
  // strobes 40 ns at least, and starts the next address phase gap ns later.
  task cycle(input [31:0] a, input rd, input [31:0] value, input [1:0] strobes,
             input integer react, input integer gap);
    integer t, lag;
    time t_ds;
    begin
      lag = (skew < 0) ? -skew : skew;
      phase = (phase + 3) % 10;
      #(phase);
      za = {a[23:2], 1'b0}; zd = {a[31:24], 8'h00}; za_oe = 1; zd_oe = 1; zread = rd;
      #30 nfcs = 0; t_fall = $time;
      #30 begin za_oe = 0; zd_oe = 0; end
      if (!rd) begin za = {value[15:0], 7'b0}; zd = value[31:16]; za_oe = 1; zd_oe = 1; end
      #10 doe = 1;
      #(5 + ds_late);
      t_ds = $time;
      if (skew >= 0) begin
        nds_hi = !strobes[1];
        #(lag) nds_lo = !strobes[0];
      end else begin
        nds_lo = !strobes[0];
        #(lag) nds_hi = !strobes[1];
      end
      for (t = 0; t < 4000 && !dtack; t = t + 1) #1;
      if (!dtack) fail("no DTACK");
      c_dtack = $time - t_fall;
      pins = {zdata, zaddr[22:7]};
      #(react);
      if ($time - t_ds < 40) #(40 - ($time - t_ds));
      nds_hi = 1; nds_lo = 1; doe = 0; nfcs = 1; za_oe = 0; zd_oe = 0;
      #(gap);
    end
  endtask

  // -- writes: what was driven against what DDR got ----------------------------
  integer sent = 0, checked = 0;
  reg [31:0] exp_addr [0:LOG-1], exp_data [0:LOG-1];
  reg [3:0] exp_strb [0:LOG-1];
  // While a memory write is on the bus, want_count is the number of writes
  // driven so far, this one included. At its DTACK a safe cycle has its
  // write in DDR. A fast cycle has not, because DTACK goes out in the clock
  // that posts the write, but it has every write before it. Anything else
  // is neither path.
  integer want_count = -1, safe_seen = 0, fast_seen = 0;
  reg last_fast = 0;            // the path the last write was seen on
  always @(posedge dtack) if (want_count >= 0) begin
    if (w_count == want_count) begin
      safe_seen = safe_seen + 1; last_fast = 0;
    end else if (w_count == want_count - 1) begin
      fast_seen = fast_seen + 1; last_fast = 1;
    end else
      fail($sformatf("write %0d has its DTACK with %0d writes in DDR", want_count - 1, w_count));
  end

  task write_to(input [31:0] off, input [31:0] phys, input [31:0] value, input [1:0] strobes,
                input integer react, input integer gap);
    begin
      exp_addr[sent % LOG] = phys; exp_data[sent % LOG] = swapped(value);
      exp_strb[sent % LOG] = {strobes[0], strobes[0], strobes[1], strobes[1]};
      sent = sent + 1;
      want_count = sent;
      cycle(bus_addr(off), 0, value, strobes, react, gap);
      want_count = -1;
      if (trace) $display("T dtack %0d %0d", sent - 1 - trace_base, c_dtack);
    end
  endtask
  task write(input [31:0] off, input [31:0] value, input [1:0] strobes,
             input integer react, input integer gap);
    begin
      write_to(off, phys(off), value, strobes, react, gap);
    end
  endtask

  task settle(input string what);
    integer k;
    begin
      #300;
      if (w_count != sent)
        fail($sformatf("%s: %0d writes reached DDR, %0d driven", what, w_count, sent));
      for (k = checked; k < sent && k < w_count; k = k + 1)
        if (log_addr[k % LOG] !== exp_addr[k % LOG] || log_data[k % LOG] !== exp_data[k % LOG] ||
            log_strb[k % LOG] !== exp_strb[k % LOG])
          fail($sformatf("%s: write %0d reached DDR as %h %h strobes %b, driven %h %h strobes %b", what, k,
                         log_addr[k % LOG], log_data[k % LOG], log_strb[k % LOG],
                         exp_addr[k % LOG], exp_data[k % LOG], exp_strb[k % LOG]));
      checked = sent;
    end
  endtask

  task read_checked(input [31:0] off, input string what);
    begin
      cycle(bus_addr(off), 1, 0, 2'b11, 10, 60);
      if (pins !== swapped(mem(phys(off))))
        fail($sformatf("%s: read %h, want %h", what, pins, swapped(mem(phys(off)))));
    end
  endtask

  task set_path(input [31:0] bits);
    begin
      @(negedge clk) dut.slv_reg6 = bits | ready;
      repeat (3) @(posedge clk);
    end
  endtask

  // One board through autoconfig on the pins: the card says what it is (its
  // type byte and its size byte), then takes the upper half of its address.
  task autoconfig(input [31:0] base, input [15:0] type_byte, input [15:0] size_byte);
    begin
      skew = 0; ds_late = 0;
      cycle(32'hff000000, 1, 0, 2'b11, 10, 60);
      if (pins[31:16] !== type_byte) fail($sformatf("autoconfig: type %h, want %h", pins[31:16], type_byte));
      cycle(32'hff000100, 1, 0, 2'b11, 10, 60);
      if (pins[31:16] !== size_byte) fail($sformatf("autoconfig: size %h, want %h", pins[31:16], size_byte));
      cycle(32'hff000044, 0, {base[31:16], 16'h0}, 2'b11, 10, 60);
    end
  endtask
  // Without the ready bit the bench sets the main board's address itself and
  // there is no second board. With it, both go through autoconfig: the main
  // board (128 MB, linked to the next), then Fast RAM (256 MB).
  task configure;
    begin
      if (!ready[0]) begin
        dut.z3_ram_low = BOARD;
        dut.z3_confdone = 1;
        dut.zorro_state = 9;    // CONFIGURED: derives the window bounds
      end else begin
        autoconfig(BOARD, 16'h9fff, 16'hbfff);
        autoconfig(FRAM_BASE, 16'hafff, 16'h4fff);
      end
      repeat (20) @(posedge clk);
    end
  endtask
  task zorro_reset;
    begin
      niorst = 0; #300 niorst = 1; #300;
      configure;
    end
  endtask

  // sixteen longwords from a clock edge on, the partial writes, the windows
  // and the shortest cycles; the mean /FCS to DTACK of the longwords, in ns
  task path_writes(input [31:0] bits, input string what, output integer dtack_ns);
    integer i, sum;
    begin
      set_path(bits);
      phase = 0;
      @(posedge clk);
      sum = 0;
      for (i = 0; i < 16; i = i + 1) begin
        write(area + i * 4, 32'h13570000 + i * 32'h01010101 + bits, 2'b11, 15, 50);
        sum = sum + c_dtack;
        if (last_fast != (bits == FAST)) fail({what, ": the write took the other path"});
      end
      write(area + 32'h100, 32'hcafe0000, 2'b10, 15, 50);
      write(area + 32'h104, 32'h0000f00d, 2'b01, 15, 50);
      write_to(32'h2040, (`RX_FRAME_ADDRESS - 32'h2000) + 32'h2040, 32'h0e7e0001, 2'b11, 15, 50);
      write_to(32'h8040, (`TX_FRAME_ADDRESS - 32'h8000) + 32'h8040, 32'h0e7e0002, 2'b11, 15, 50);
      write_to(32'ha040, (`USB_BLOCK_STORAGE_ADDRESS - 32'ha000) + 32'ha040, 32'h05b00003, 2'b11, 15, 50);
      for (i = 0; i < 4; i = i + 1)
        write(area + 32'h200 + i * 4, 32'h600dd00d ^ (i * 32'h11111111), 2'b11, 0, 20);
      read_checked(area + 32'h20c, {what, ": read afterwards"});
      settle(what);
      dtack_ns = sum / 16;
    end
  endtask

  // Longwords whose strobe pairs arrive up to limit ns apart, either pair
  // first, ten of each so that every phase against the clock comes up.
  task skewed_writes(input integer limit, input string what);
    integer s, i;
    begin
      for (s = -limit; s <= limit; s = s + 1) begin
        skew = s;
        for (i = 0; i < 10; i = i + 1)
          write(area + 32'h400 + i * 4, 32'h5ce70000 + (s + 32) * 32'h00000101 + i * 32'h01000000,
                2'b11, 15, 50);
      end
      skew = 0;
      settle(what);
    end
  endtask

  // A fabric reset after one of the two channels has taken its half of a
  // write and before the other has. aw_first: the address went first.
  integer had;
  task reset_between_channels(input aw_first, input [31:0] off, input [31:0] value, input string what);
    begin
      had = w_count;
      if (aw_first) hold_w = 1; else hold_aw = 1;
      fork
        write(off, value, 2'b11, 15, 50);
        begin
          wait (aw_first ? aw_got : w_got);
          repeat (3) @(posedge clk);
          @(negedge clk) aresetn = 0;
          repeat (3) @(negedge clk);
          aresetn = 1;
          repeat (6) @(negedge clk);
          if (w_count != had) fail({what, ": half a write reached DDR"});
          hold_aw = 0; hold_w = 0;
        end
      join
      settle(what);
    end
  endtask

  // The path changes from one to the other around a cycle, at every phase
  // against the clock. A change before /FCS falls, or 5 ns after, reaches
  // the fabric before it takes the cycle up, and the cycle uses the new
  // path. With strobes that come 100 ns late, a change 100 ns after /FCS
  // finds the cycle waiting for them, and it stays on the old path: it is
  // seen on that path, and over the ten phases it gets its DTACK exactly
  // when ten such cycles without a change do.
  task switch_checks(input [31:0] from, input [31:0] to, input string what);
    integer i, late_plain, late_changed;
    begin
      late_plain = 0; late_changed = 0;
      ds_late = 100;
      for (i = 0; i < 10; i = i + 1) begin
        set_path(from);
        write(area + 32'h5c0 + i * 4, 32'h5c070000 + i, 2'b11, 15, 50);
        late_plain = late_plain + c_dtack;
      end
      ds_late = 0;
      for (i = 0; i < 10; i = i + 1) begin
        set_path(from);
        dut.slv_reg6 = to | ready;
        write(area + 32'h500 + i * 4, 32'h5c170000 + i, 2'b11, 15, 50);
        if (last_fast != (to == FAST))
          fail({what, ": a change before /FCS did not reach the cycle"});

        set_path(from);
        fork
          write(area + 32'h540 + i * 4, 32'h5c270000 + i, 2'b11, 15, 50);
          begin @(negedge nfcs); #5 dut.slv_reg6 = to | ready; end
        join
        if (last_fast != (to == FAST))
          fail({what, ": a change 5 ns after /FCS did not reach the cycle"});

        set_path(from);
        ds_late = 100;
        fork
          write(area + 32'h580 + i * 4, 32'h5c370000 + i, 2'b11, 15, 50);
          begin @(negedge nfcs); #100 dut.slv_reg6 = to | ready; end
        join
        ds_late = 0;
        late_changed = late_changed + c_dtack;
        if (last_fast != (from == FAST))
          fail({what, ": a change moved a cycle that was waiting for its strobes"});
      end
      if (late_changed != late_plain)
        fail($sformatf("%s: ten cycles that waited for their strobes took %0d ns to DTACK with a change, %0d without",
                       what, late_changed, late_plain));
      settle(what);
    end
  endtask

  // -- random load -------------------------------------------------------------------
  reg storm = 0, storm_resets = 0;
  reg [31:0] r_hold = 32'h2026c0de, r_path = 32'h0badcafe, r_reset = 32'h5eed1234, r_main = 32'h13572468;
  always begin
    wait (storm);
    r_hold = xs(r_hold);
    repeat (1 + r_hold[7:4] % 10) @(negedge clk);
    case (r_hold[9:8])
      2'd0: hold = 1;
      2'd1: hold_aw = 1;
      2'd2: hold_w = 1;
      default: begin hold_aw = 1; @(negedge clk); hold_w = 1; end
    endcase
    repeat (r_hold[2:0]) @(negedge clk);
    hold = 0; hold_aw = 0; hold_w = 0;
  end
  always begin
    wait (storm);
    r_path = xs(r_path);
    #(30 + r_path[12:4] % 370);
    @(negedge clk) dut.slv_reg6 = dut.slv_reg6 ^ FAST;
  end
  always begin
    wait (storm_resets);
    r_reset = xs(r_reset);
    repeat (40 + r_reset[13:4] % 400) @(negedge clk);
    aresetn = 0;
    repeat (1 + r_reset[1:0]) @(negedge clk);
    aresetn = 1;
  end

  // mix: each write goes to either board at random
  task random_writes(input integer count, input bit reads, input bit mix, input string what);
    integer i;
    reg [1:0] strobes;
    reg [31:0] a;
    begin
      safe_seen = 0; fast_seen = 0;
      for (i = 0; i < count; i = i + 1) begin
        r_main = xs(r_main);
        strobes = (r_main[3:0] == 0) ? 2'b10 : (r_main[3:0] == 1) ? 2'b01 : 2'b11;
        a = area + 32'h1000 + (r_main[15:6] << 2);
        if (mix && r_main[27]) a = a ^ FRAM;
        write(a, xs(r_main ^ i), strobes,
              (r_main[19:16] == 0) ? 0 : 5 + r_main[18:16] * 5, 20 + r_main[23:20] * 8);
        if (reads && i % 16 == 15)
          read_checked(a, {what, ": read between writes"});
      end
      if (safe_seen < count / 8 || fast_seen < count / 8)
        fail($sformatf("%s: %0d safe and %0d fast cycles of %0d", what, safe_seen, fast_seen, count));
    end
  endtask

  // -- the two boards together -----------------------------------------------------------
  integer n_others = 0;
  // a cycle for an address of neither board: no DTACK, and nothing read or
  // written
  task other_card(input [31:0] a, input rd, input string what);
    integer t, ars0;
    begin
      settle(what);
      ars0 = n_reads_ddr;
      za = {a[23:2], 1'b0}; zd = {a[31:24], 8'h00}; za_oe = 1; zd_oe = 1; zread = rd;
      #30 nfcs = 0;
      #30 begin za_oe = 0; zd_oe = 0; end
      if (!rd) begin za = {16'hbeef, 7'b0}; zd = 16'hdead; za_oe = 1; zd_oe = 1; end
      #10 doe = 1;
      #5 nds_hi = 0; nds_lo = 0;
      for (t = 0; t < 80; t = t + 1) begin
        #10;
        if (dtack || dut.dtack) begin fail($sformatf("%s: DTACK for %h, another card's", what, a)); t = 80; end
        else if (datadir) begin fail($sformatf("%s: data driven for %h, another card's", what, a)); t = 80; end
      end
      nds_hi = 1; nds_lo = 1; doe = 0; nfcs = 1; za_oe = 0; zd_oe = 0;
      #100;
      settle(what);
      if (n_reads_ddr != ars0) fail($sformatf("%s: a DDR read for %h, another card's", what, a));
      n_others = n_others + 1;
    end
  endtask

  task two_boards(input [31:0] bits, input string what);
    integer i, c;
    reg [31:0] a, b;
    reg [31:0] ends [0:2];
    begin
      set_path(bits);
      // the same offset on both boards, turn and turn about, as fast as the
      // bus goes
      for (i = 0; i < 32; i = i + 1) begin
        a = (area & ~FRAM) + 32'h700 + i * 4;
        b = a | FRAM;
        write(a, 32'ha1000000 + i * 32'h00010101, 2'b11, 0, 20);
        write(b, 32'hfa000000 + i * 32'h00010101, (i % 5 == 4) ? 2'b10 : 2'b11, 0, 20);
        if (i % 8 == 7) begin
          read_checked(b, {what, ": Fast RAM between main writes"});
          read_checked(a, {what, ": main between Fast RAM writes"});
        end
      end
      // one board's write behind the other's stalled one
      for (i = 0; i < 6; i = i + 1) begin
        a = ((area & ~FRAM) + 32'h800 + i * 4) | (i[0] ? FRAM : 32'h0);
        hold = (i % 3 == 0); hold_aw = (i % 3 == 1); hold_w = (i % 3 == 2);
        fork
          begin
            write(a, 32'h57a11000 + i, 2'b11, 15, 50);
            write(a ^ FRAM, 32'h57a12000 + i, 2'b11, 15, 50);
          end
          begin #600; hold = 0; hold_aw = 0; hold_w = 0; end
        join
        settle(what);
      end
      // a fabric reset over a stalled write of one board, the other's behind it
      for (i = 0; i < 2; i = i + 1) begin
        a = ((area & ~FRAM) + 32'h840 + i * 4) | (i[0] ? FRAM : 32'h0);
        had = w_count;
        hold = 1;
        fork
          begin
            write(a, 32'h4e5e7000 + i, 2'b11, 15, 50);
            write(a ^ FRAM, 32'h4e5e8000 + i, 2'b11, 15, 50);
          end
          begin
            wait (awvalid);
            repeat (4) @(posedge clk);
            @(negedge clk) aresetn = 0;
            repeat (3) @(negedge clk);
            aresetn = 1;
            repeat (20) @(negedge clk);
            if (w_count != had) fail({what, ": a write reached DDR through a stalled port"});
            hold = 0;
          end
        join
        settle(what);
      end
      // the ends of the windows
      ends[0] = FRAM;                           // first of Fast RAM
      ends[1] = FRAM | (FRAM_SIZE - 4);         // its last
      ends[2] = MAIN_SIZE - 4;                  // the last of the main board
      for (i = 0; i < 3; i = i + 1)
        for (c = 1; c < 4; c = c + 1) begin
          write(ends[i], 32'he4d50000 + i * 16 + c, c[1:0], 15, 50);
          read_checked(ends[i], {what, ": at the end of a window"});
        end
      settle(what);
      for (i = 0; i < 2; i = i + 1) begin
        other_card(FRAM_BASE + FRAM_SIZE, i[0], what);
        other_card(BOARD - 4, i[0], what);
      end
      write(ends[0], 32'h0f0f0001, 2'b11, 15, 50);
      settle(what);
    end
  endtask

  // -- the safe path, on the board `area` is in ------------------------------------
  integer d_safe, d_fast;
  task safe_part;
    begin
    trace_base = sent;
    @(posedge clk);
    phase = 0;
    trace = $test$plusargs("TRACE");
    path_writes(SAFE, "safe path", d_safe);

    // AXI does not take the write for a while
    hold = 1;
    had = w_count;
    fork
      write(area + 32'h300, 32'h5afe0001, 2'b11, 15, 50);
      begin
        #400;
        if (dtack) fail("safe path: DTACK while AXI has not taken the write");
        if (w_count != had) fail("a stalled write reached DDR");
        // the path changes under the waiting cycle, which stays on its own
        dut.slv_reg6 = FAST | ready;
        #100;
        if (dtack) fail("a safe cycle took the fast path when the path changed under it");
        @(negedge clk) hold = 0;
      end
    join
    if (c_dtack < 400) fail($sformatf("safe path: DTACK %0d ns after /FCS under a 500 ns stall", c_dtack));
    settle("safe path, stalled");

    // A fabric reset takes a write that AXI has not accepted. The bus cycle
    // is still waiting, posts it again and then gets its DTACK.
    set_path(SAFE);
    hold = 1;
    had = w_count;
    fork
      write(area + 32'h310, 32'h5afe1234, 2'b11, 15, 50);
      begin
        wait (awvalid);
        repeat (4) @(posedge clk);
        @(negedge clk) aresetn = 0;
        repeat (3) @(negedge clk);
        aresetn = 1;
        repeat (6) @(negedge clk);
        if (dtack) fail("safe path: DTACK for a write the fabric reset took");
        if (w_count != had) fail("a write reached DDR through a stalled port");
        hold = 0;
      end
    join
    settle("safe path, fabric reset");
    write(area + 32'h314, 32'h0badf00d, 2'b11, 15, 50);
    settle("safe path, write after a fabric reset");
    reset_between_channels(1, area + 32'h318, 32'h5afea001, "safe path, fabric reset after the address");
    reset_between_channels(0, area + 32'h31c, 32'h5afed001, "safe path, fabric reset after the data");
    skewed_writes(2 * CLK - 1, "safe path, strobes up to 19 ns apart");
    trace = 0;
    end
  endtask

  // -- the fast path and the path changing -------------------------------------------
  task fast_part;
    begin
    path_writes(FAST, "fast path", d_fast);
    if (d_safe != d_fast + 2 * CLK)
      fail($sformatf("/FCS to DTACK: safe %0d ns, fast %0d ns, want two clocks between them", d_safe, d_fast));
    skewed_writes(CLK - 1, "fast path, strobes up to 9 ns apart");

    hold = 1;
    had = w_count;
    write(area + 32'h304, 32'hfa570002, 2'b11, 15, 50);
    if (c_dtack > d_fast + CLK) fail($sformatf("fast path: DTACK %0d ns after /FCS under a stall", c_dtack));
    if (w_count != had) fail("a stalled write reached DDR");
    fork
      write(area + 32'h308, 32'hfa570003, 2'b11, 15, 50);   // waits for the one ahead of it
      begin
        #300;
        if (dtack) fail("fast path: DTACK for a write while the one ahead of it is not in DDR");
        if (w_count != had) fail("a stalled write reached DDR");
        @(negedge clk) hold = 0;
      end
    join
    settle("fast path, stalled");

    // A fabric reset takes a write that AXI has not accepted. The cycle had
    // its DTACK and is over; the write still reaches DDR, once.
    hold = 1;
    had = w_count;
    write(area + 32'h320, 32'hfab01234, 2'b11, 15, 50);
    if (w_count != had) fail("a stalled write reached DDR");
    @(negedge clk) aresetn = 0;
    repeat (3) @(negedge clk);
    aresetn = 1;
    repeat (3) @(negedge clk);
    hold = 0;
    settle("fast path, fabric reset");
    write(area + 32'h324, 32'h0badf00d, 2'b11, 15, 50);
    settle("fast path, write after a fabric reset");
    reset_between_channels(1, area + 32'h328, 32'hfa57a001, "fast path, fabric reset after the address");
    reset_between_channels(0, area + 32'h32c, 32'hfa57d001, "fast path, fabric reset after the data");

    switch_checks(SAFE, FAST, "safe to fast");
    switch_checks(FAST, SAFE, "fast to safe");
    set_path(FAST);

    // an Amiga reset leaves the path as it is
    zorro_reset;
    hold = 1;
    write(area + 32'h330, 32'hfa57a51a, 2'b11, 15, 50);
    if (c_dtack > d_fast + CLK) fail("the fast path was gone after an Amiga reset");
    @(negedge clk) hold = 0;
    settle("after an Amiga reset");

    // the path and the AXI backpressure change at random
    storm = 1;
    random_writes(600, 1, 0, "random path and backpressure");
    storm = 0;
    repeat (40) @(negedge clk);
    hold = 0; hold_aw = 0; hold_w = 0;
    settle("random path and backpressure");

    // and so does the fabric reset
    storm = 1; storm_resets = 1;
    random_writes(1200, 0, 0, "random path, backpressure and fabric resets");
    storm = 0; storm_resets = 0;
    repeat (500) @(negedge clk);
    hold = 0; hold_aw = 0; hold_w = 0; aresetn = 1;
    settle("random path, backpressure and fabric resets");
    end
  endtask

  // from here on both boards, configured through autoconfig
  task add_fast_ram;
    begin
      ready = 1;
      ncfgin = 0;
      set_path(SAFE);
      zorro_reset;
      area = FRAM | MEM;
      board = "Fast RAM ";
    end
  endtask

  task check_errors;
    begin
      if (errors != 0) begin
        $display("RESULT FAIL z3 %swrite paths: %0d error(s)", board, errors);
        $fatal(1, "write path test failed");
      end
    end
  endtask

  integer writes0;
  initial begin
    dut.slv_reg0 = 0;
    dut.slv_reg4 = 3;
    dut.slv_reg6 = SAFE;
    repeat (20) @(posedge clk);
    configure;

    safe_part;
`ifdef WRITE_PATH_REFERENCE
    add_fast_ram;
    safe_part;
    if (errors != 0) $fatal(1, "the reference RTL fails the safe path checks");
    $display("RESULT REFERENCE safe path, /FCS to DTACK ns: %0d", d_safe);
    $finish;
`endif
    fast_part;
    check_errors;
    $display("RESULT PASS z3 write paths, /FCS to DTACK ns: safe %0d, fast %0d", d_safe, d_fast);

    add_fast_ram;
    safe_part;
    fast_part;
    check_errors;
    $display("RESULT PASS z3 Fast RAM write paths, /FCS to DTACK ns: safe %0d, fast %0d", d_safe, d_fast);

    writes0 = sent;
    two_boards(SAFE, "both boards, safe path");
    two_boards(FAST, "both boards, fast path");
    storm = 1;
    random_writes(600, 1, 1, "both boards, random path and backpressure");
    storm = 0;
    repeat (40) @(negedge clk);
    hold = 0; hold_aw = 0; hold_w = 0;
    settle("both boards, random path and backpressure");
    storm = 1; storm_resets = 1;
    random_writes(1200, 0, 1, "both boards, random path, backpressure and fabric resets");
    storm = 0; storm_resets = 0;
    repeat (500) @(negedge clk);
    hold = 0; hold_aw = 0; hold_w = 0; aresetn = 1;
    settle("both boards, random path, backpressure and fabric resets");
    check_errors;
    $display("RESULT PASS z3 write paths with both boards: %0d writes, alternating and at random, the first and last longwords, %0d cycles of other cards left alone",
             sent - writes0, n_others);
    $finish;
  end

  initial begin #200000000 $display("RESULT FAIL timeout"); $fatal(1, "timeout"); end
endmodule
