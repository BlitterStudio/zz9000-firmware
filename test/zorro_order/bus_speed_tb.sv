`timescale 1ns/1ps
/*
 * The early write path (slv_reg6[2]) and the read-ahead line for card memory
 * (slv_reg6[3]) of a release build (no bus probe), through production
 * MNTZorro. write_path_tb covers the safe and fast paths these two sit on.
 * The bench decides what is right from the pins, the m00 ports and the dtack
 * register, which it reads only to time DTACK. (The model of the ARM also
 * sees the card's two request flags, as the ARM does.)
 *
 * Early writes:
 *   - every write reaches DDR once, in order, with its own address, data and
 *     strobes; DTACK rises on the first edge after the one that saw /FCS
 *     fall, and only while every earlier write is in DDR and the fabric is
 *     out of reset; otherwise the cycle takes the safe or fast path;
 *   - AXI stalls on either or both channels, fabric resets at every point of
 *     a cycle, cycles the master abandons before any strobe (which write
 *     nothing), bytes and words, the shortest cycles back to back, strobe
 *     pairs that arrive apart (the tolerance is measured), path changes
 *     before /FCS, just after it and mid-cycle, and random storms of all of
 *     it.
 * Read-ahead. DDR changes under the bench's control, as the ARM writes it,
 * and the bench keeps what every longword held and until when. Every answered
 * read of card memory must be a value DDR held at some moment not earlier
 * than
 *   - the DDR read the answer comes from (this cycle's, or the last burst),
 *   - any answer given before it,
 *   - the last write to the card that reached DDR, and
 *   - the last event that retires the line, after which the next read must
 *     also read DDR again: a write cycle to the card, a read of the card
 *     below board offset 0x10000 (registers and every window), a change of
 *     the interrupt line, a Zorro or fabric reset, the read-ahead being
 *     turned off. For the last two of these the limit is the clock edge: the
 *     change acts on the second edge from the bench's write of the card's
 *     register, and an answer the line gives on that edge or a later one is
 *     wrong.
 * An answer without a DDR read of its own is, in addition, above the last
 * address the line answered, inside the line, and no older than
 * MPF_MAX_AGE. Data is on the pins a clock before the dtack register rises.
 * The early path takes data strobes of EARLY_STROBE_NS.
 * At the pins: every read that gets DTACK has had the data drivers on, with
 * the data it ends with, for a clock at least; a write gets DTACK when both
 * DOE is up and the dtack register is set, with no delay of its own. With
 * DOE anywhere from 10 to 100 ns after /FCS, DTACK then stays at the pin for
 * HOLD_NS at least.
 * Two limits are recorded so that a change shows: an Amiga reset between an
 * early DTACK and the post of that write takes the whole write, and a write
 * that finds the port busy is a fast write, with the fast path's tolerance
 * for strobe pairs that arrive apart.
 * The bench runs in three parts, one a run. Without a plusarg every case
 * runs on the main board alone. With +FRAM they all run on the second board
 * of a release build, Zorro III Fast RAM, with both boards configured through
 * autoconfig on the pins. With +BOARDS the two boards together: traffic that
 * alternates between them, a line of one that must not answer the other, the
 * ends of both windows, cycles for other cards, and Fast RAM traffic as a
 * program makes it (68040 and 68060 cache line fills between single writes
 * and byte and word accesses).
 * +ONLY=pins, rxwrite, retire, reset or busy runs that case alone, for
 * instance against a copy of mntzorro.v it should fail on.
 */
module bus_speed_tb;
  localparam [31:0] BOARD = 32'h48000000;
  localparam [31:0] MEM = 32'h50000;            // the test region in each board
  localparam [31:0] REGS = 32'h1000;
  // A second board, Zorro III Fast RAM, which autoconfig offers once the
  // firmware has set slv_reg6[0]. An offset with FRAM set is an offset into
  // that board, one without it into the main board. Its DDR is where the
  // firmware keeps it (Z3_FASTRAM_DDR_ADDRESS in memorymap.h).
  localparam [31:0] FRAM = 32'h80000000;
  localparam [31:0] FRAM_DDR = 32'h2fe00000;
  localparam [31:0] FRAM_SIZE = 32'h10000000;
  localparam [31:0] MAIN_SIZE = 32'h08000000;
  reg [31:0] fram_base = 32'h50000000;          // where autoconfig puts it
  reg [31:0] ready = 0;                         // slv_reg6[0]
  reg [31:0] area = MEM;                        // the test region the cases run in
  string board = "";                            // "Fast RAM " in that part, for the RESULT lines
  function [31:0] bus_addr(input [31:0] off);
    bus_addr = off[31] ? fram_base + off[30:0] : BOARD + off;
  endfunction
  localparam [31:0] SAFE = 32'h0, FAST = 32'h2, EARLY = 32'h4, AHEAD = 32'h8;   // slv_reg6
  localparam integer CLK = 10;
  localparam integer MAX_AGE = 1600;            // MPF_MAX_AGE, clocks
  localparam integer MARGIN = 30;               // ns from an event to the retired line
  localparam integer EARLY_STROBE_NS = 30;      // the shortest strobes the early path takes
  localparam integer HOLD_NS = 60;              // DTACK at the pin: longer than the A4000's 40 ns samples

  reg clk = 0;
  always #5 clk = ~clk;
  integer edges = 0;                             // clock edges so far

  reg [22:0] za = 0; reg za_oe = 0;
  reg [15:0] zd = 0; reg zd_oe = 0;
  wire [22:0] zaddr = za_oe ? za : 23'bz;
  wire [15:0] zdata = zd_oe ? zd : 16'bz;
  reg zread = 1, nfcs = 1, doe = 0, nuds = 1, nlds = 1, nds1 = 1, nds0 = 1, niorst = 1;
  reg ncfgin = 1;                                // low: the card may answer autoconfig
  wire dtack, datadir, addrdir, int6;

  wire [31:0] araddr, awaddr, wdata;
  wire [3:0] arlen, wstrb;
  wire arvalid, awvalid, wvalid, bready;
  reg [31:0] rdata = 0;
  reg rvalid = 0, rlast = 0, bvalid = 0;
  reg aresetn = 1;                              // the fabric reset
  reg hold = 0, hold_aw = 0, hold_w = 0, hold_b = 0, hold_ar = 0;
  wire aw_ready = !hold && !hold_aw && aresetn;
  wire w_ready = !hold && !hold_w && aresetn;
  reg r_busy = 0;
  wire ar_ready = !r_busy && !hold_ar && aresetn;

  MNTZorro_v0_1_S00_AXI dut (
    .ZORRO_ADDR(zaddr), .ZORRO_DATA(zdata), .ZORRO_NBGN(1'b1), .ZORRO_READ(zread),
    .ZORRO_NUDS(nuds), .ZORRO_NLDS(nlds), .ZORRO_NDS1(nds1), .ZORRO_NDS0(nds0),
    .ZORRO_NCCS(1'b1), .ZORRO_NFCS(nfcs), .ZORRO_DOE(doe),
    .ZORRO_NIORST(niorst), .ZORRO_NCFGIN(ncfgin), .ZORRO_E7M(1'b0),
    .ZORRO_C28D(1'b0), .ZORRO_NDTACK(dtack), .ZORRO_INT6(int6),
    .ZORRO_DATADIR(datadir), .ZORRO_ADDRDIR(addrdir),
    .m00_axi_aclk(clk), .m00_axi_aresetn(aresetn),
    .m00_axi_awready(aw_ready), .m00_axi_awvalid(awvalid), .m00_axi_awaddr(awaddr),
    .m00_axi_wready(w_ready), .m00_axi_wvalid(wvalid), .m00_axi_wdata(wdata), .m00_axi_wstrb(wstrb),
    .m00_axi_bresp(2'b00), .m00_axi_bvalid(bvalid), .m00_axi_bready(bready),
    .m00_axi_arready(ar_ready), .m00_axi_araddr(araddr), .m00_axi_arlen(arlen), .m00_axi_arvalid(arvalid),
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
      if (errors == 200) begin
        $display("RESULT FAIL z3 early write path and read-ahead: giving up after %0d errors", errors);
        $fatal(1, "bus speed test failed");
      end
    end
  endtask

  string phase_name = "";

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
  // a value no longword has held before
  reg [31:0] serial = 0;
  function [31:0] uniq(input dummy);
    begin
      serial = serial + 1;
      uniq = (serial * 32'h9e3779b1) ^ 32'hc3a5c85c;
    end
  endfunction

  // -- DDR under the test regions: what every longword held, and until when ----
  // The test region of each board, and the 4 KB at both ends of the Fast RAM
  // window and at the end of the main one.
  localparam [31:0] DBASE = `ARM_MEMORY_START + MEM;
  localparam integer WORDS = 12288, EDGE = 1024, DEPTH = 24;
  localparam integer MODEL = 2 * WORDS + 3 * EDGE;
  reg [31:0] cur [0:MODEL-1];
  real born [0:MODEL-1];
  reg [31:0] h_val [0:MODEL*DEPTH-1];
  real h_born [0:MODEL*DEPTH-1];
  real h_till [0:MODEL*DEPTH-1];
  integer h_n [0:MODEL-1];

  function [31:0] region_base(input integer r);
    case (r)
      0: region_base = DBASE;
      1: region_base = FRAM_DDR + MEM;
      2: region_base = FRAM_DDR;
      3: region_base = FRAM_DDR + FRAM_SIZE - 4 * EDGE;
      default: region_base = `ARM_MEMORY_START + MAIN_SIZE - 4 * EDGE;
    endcase
  endfunction
  function integer region_words(input integer r);
    region_words = r < 2 ? WORDS : EDGE;
  endfunction
  // Where the model keeps a DDR longword, or -1: the regions one after the
  // other. (Written out: a loop here is unrolled into every copy of every task
  // that touches DDR, and the model takes far longer to compile.)
  function integer word_of(input [31:0] a);
    if (a - DBASE < 4 * WORDS) word_of = (a - DBASE) >> 2;
    else if (a - (FRAM_DDR + MEM) < 4 * WORDS) word_of = WORDS + ((a - (FRAM_DDR + MEM)) >> 2);
    else if (a - FRAM_DDR < 4 * EDGE) word_of = 2 * WORDS + ((a - FRAM_DDR) >> 2);
    else if (a - (FRAM_DDR + FRAM_SIZE - 4 * EDGE) < 4 * EDGE)
      word_of = 2 * WORDS + EDGE + ((a - (FRAM_DDR + FRAM_SIZE - 4 * EDGE)) >> 2);
    else if (a - (`ARM_MEMORY_START + MAIN_SIZE - 4 * EDGE) < 4 * EDGE)
      word_of = 2 * WORDS + 2 * EDGE + ((a - (`ARM_MEMORY_START + MAIN_SIZE - 4 * EDGE)) >> 2);
    else word_of = -1;
  endfunction
  reg [31:0] ovr_a = 0, ovr_d = 0;               // one longword outside them, rewritten
  // Loop bounds in variables, here and at the other n_ counts, keep the model
  // from unrolling a task's body once for each turn.
  integer depth = DEPTH, n_arm_words = 32;
  function [31:0] ddr_rd(input [31:0] a);
    integer w;
    begin
      w = word_of(a);
      ddr_rd = w >= 0 ? cur[w] : (ovr_a != 0 && a == ovr_a) ? ovr_d : mem(a);
    end
  endfunction
  task automatic ddr_wr(input [31:0] a, input [31:0] d, input [3:0] strb);
    integer w, h;
    begin
      w = word_of(a);
      if (w >= 0) begin
        h = w * DEPTH + h_n[w] % DEPTH;
        h_val[h] = cur[w]; h_born[h] = born[w]; h_till[h] = $realtime;
        h_n[w] = h_n[w] + 1;
        if (strb[0]) cur[w][7:0] = d[7:0];
        if (strb[1]) cur[w][15:8] = d[15:8];
        if (strb[2]) cur[w][23:16] = d[23:16];
        if (strb[3]) cur[w][31:24] = d[31:24];
        born[w] = $realtime;
      end
    end
  endtask
  // the earliest moment from l on at which DDR held v at a, or -1
  function real moment(input [31:0] a, input [31:0] v, input real l);
    integer w, k, h;
    real m;
    begin
      w = word_of(a);
      moment = -1.0;
      if (cur[w] === v) moment = born[w] > l ? born[w] : l;
      for (k = 0; k < depth && k < h_n[w]; k = k + 1) begin
        h = w * DEPTH + (h_n[w] - 1 - k) % DEPTH;
        if (h_val[h] === v && h_till[h] > l) begin
          m = h_born[h] > l ? h_born[h] : l;
          if (moment < 0 || m < moment) moment = m;
        end
      end
    end
  endfunction
  // the ARM writes card memory
  task arm_write(input [31:0] off);
    begin
      ddr_wr(phys(off), uniq(0), 4'hf);
    end
  endtask
  task arm_lines(input [31:0] off);              // a line and the one after it
    integer i;
    begin
      for (i = 0; i < n_arm_words; i = i + 1) arm_write(off + i * 4);
    end
  endtask

  // -- events after which the line answers nothing ------------------------------
  localparam integer EVS = 512;
  real ev [0:EVS-1];
  integer ev_n = 0;
  task event_now;
    begin
      ev[ev_n % EVS] = $realtime;
      ev_n = ev_n + 1;
    end
  endtask
  // the latest event at or before t
  function real ev_before(input real t);
    integer k;
    reg done;
    begin
      ev_before = 0.0; done = 0;
      for (k = 1; k <= ev_n && k <= EVS && !done; k = k + 1)
        if (ev[(ev_n - k) % EVS] <= t) begin ev_before = ev[(ev_n - k) % EVS]; done = 1; end
    end
  endfunction
  always @(int6) event_now;
  always @(negedge aresetn) event_now;
  always @(negedge niorst) event_now;

  // An interrupt change and the read-ahead being turned off act on an exact
  // edge: the card takes the bench's register on one and acts on the next.
  integer rev_edge [0:EVS-1];                    // that edge,
  real rev_t [0:EVS-1];                          // and its time
  integer rev_n = 0;
  reg ra_seen = 0;
  reg [1:0] irq_seen = 0;
  always @(posedge clk) begin
    edges = edges + 1;
    if ((ra_seen && !dut.slv_reg6[3]) ||
        (irq_seen[1] && dut.slv_reg5[1] && dut.slv_reg5[0] != irq_seen[0])) begin
      rev_edge[rev_n % EVS] = edges + 1;
      rev_t[rev_n % EVS] = $realtime + CLK;
      rev_n = rev_n + 1;
    end
    ra_seen = dut.slv_reg6[3];
    irq_seen = dut.slv_reg5[1:0];
  end
  // whether the latest such edge up to edge h came after time since
  function bit retired_since(input integer h, input real since);
    integer k;
    reg done;
    begin
      retired_since = 0; done = 0;
      for (k = 1; k <= rev_n && k <= EVS && !done; k = k + 1)
        if (rev_edge[(rev_n - k) % EVS] <= h) begin
          retired_since = rev_t[(rev_n - k) % EVS] > since;
          done = 1;
        end
    end
  endfunction

  // -- m00 read slave: bursts, a latency to the first beat and gaps after it ---
  integer r_lat = 6, r_gap = 0;                  // clocks
  reg r_rand = 0;                                // latency and gaps at random
  reg [31:0] r_addr = 0, r_seed = 32'h600df00d;
  integer r_left = 0, r_cnt = 0;
  integer mem_ars = 0;                           // reads of card memory taken
  integer all_ars = 0;                           // and all reads
  real fill_t = 0;                               // the last one: when,
  reg [31:0] fill_a = 0;                         // from where,
  integer fill_n = 0;                            // how many longwords,
  reg [31:0] line_last = 0;                      // and the last address it answered
  always @(posedge clk) begin
    rvalid <= 0; rlast <= 0;
    if (!aresetn) begin
      r_busy <= 0;
    end else if (arvalid && ar_ready) begin
      r_busy <= 1; r_addr <= araddr; r_left <= arlen;
      all_ars = all_ars + 1;
      r_seed = xs(r_seed);
      r_cnt <= r_rand ? r_seed[4:0] : r_lat;
      if (araddr[11:0] + 4 * (arlen + 1) > 4096) fail($sformatf("a burst across 4 KB at %h, %0d beats", araddr, arlen + 1));
      // a line stays inside the window of the board it is read from
      if (araddr >= `ARM_MEMORY_START && araddr < `ARM_MEMORY_START + MAIN_SIZE &&
          araddr + 4 * (arlen + 1) > `ARM_MEMORY_START + MAIN_SIZE)
        fail($sformatf("a burst past the main window at %h, %0d beats", araddr, arlen + 1));
      if (araddr >= FRAM_DDR && araddr < FRAM_DDR + FRAM_SIZE && araddr + 4 * (arlen + 1) > FRAM_DDR + FRAM_SIZE)
        fail($sformatf("a burst past the Fast RAM window at %h, %0d beats", araddr, arlen + 1));
      if ((araddr >= `ARM_MEMORY_START + 32'h10000 && araddr < `ARM_MEMORY_START + MAIN_SIZE) ||
          (araddr >= FRAM_DDR && araddr < FRAM_DDR + FRAM_SIZE)) begin
        mem_ars = mem_ars + 1;
        fill_t = $realtime; fill_a = araddr; fill_n = arlen + 1; line_last = araddr - 4;
      end
    end else if (r_busy) begin
      if (r_cnt > 0) r_cnt <= r_cnt - 1;
      else begin
        rvalid <= 1; rlast <= (r_left == 0); rdata <= ddr_rd(r_addr); r_addr <= r_addr + 4;
        r_seed = xs(r_seed);
        r_cnt <= r_rand ? (r_seed[7:5] == 0 ? r_seed[4:0] : 0) : r_gap;
        if (r_left == 0) r_busy <= 0; else r_left <= r_left - 1;
      end
    end
  end

  // -- m00 write slave: every write it takes, checked against the bus ----------
  localparam integer LOG = 1024;
  integer sent = 0;                              // card writes driven
  integer w_count = 0, w_owed = 0;               // and taken by DDR
  reg [31:0] exp_addr [0:LOG-1], exp_data [0:LOG-1];
  reg [3:0] exp_strb [0:LOG-1];
  real t_last_wr = 0;
  reg measuring = 0;                             // count torn writes, do not fail them
  integer torn = 0, wrong = 0;
  reg aw_got = 0, w_got = 0;
  reg [31:0] got_addr = 0, got_data = 0;
  reg [3:0] got_strb = 0;
  always @(posedge clk) begin
    bvalid <= 0;
    if (!aresetn) begin
      w_owed = 0; aw_got = 0; w_got = 0;
    end else begin
      if (w_owed > 0 && !bvalid && !hold_b) begin bvalid <= 1; w_owed = w_owed - 1; end
      if (awvalid && aw_ready) begin
        if (aw_got) fail("a second address before the data of the write ahead of it");
        aw_got = 1; got_addr = awaddr;
      end
      if (wvalid && w_ready) begin
        if (w_got) fail("a second data beat before the address of the write ahead of it");
        w_got = 1; got_data = wdata; got_strb = wstrb;
      end
      if (aw_got && w_got) begin
        if (w_count >= sent)
          fail($sformatf("%s: a write nobody drove reached DDR: %h %h %b", phase_name, got_addr, got_data, got_strb));
        else if (measuring) begin
          if (got_strb !== exp_strb[w_count % LOG]) torn = torn + 1;
          if (got_addr !== exp_addr[w_count % LOG] || got_data !== exp_data[w_count % LOG] ||
              got_strb !== exp_strb[w_count % LOG]) wrong = wrong + 1;
        end else if (got_addr !== exp_addr[w_count % LOG] || got_data !== exp_data[w_count % LOG] ||
                     got_strb !== exp_strb[w_count % LOG])
          fail($sformatf("%s: write %0d reached DDR as %h %h strobes %b, driven %h %h strobes %b", phase_name,
                         w_count, got_addr, got_data, got_strb, exp_addr[w_count % LOG],
                         exp_data[w_count % LOG], exp_strb[w_count % LOG]));
        ddr_wr(got_addr, got_data, got_strb);
        t_last_wr = $realtime;
        w_count = w_count + 1; w_owed = w_owed + 1;
        aw_got = 0; w_got = 0;
      end
    end
  end

  // -- the ARM answering the windows below 0x2000 -------------------------------
  reg [31:0] arm_data = 0;
  initial forever begin
    @(negedge clk);
    if (dut.zorro_ram_read_request) begin
      repeat (3) @(negedge clk);
      arm_data = uniq(0);
      dut.slv_reg1 = arm_data;
      dut.slv_reg0[30] = 1;
      while (dut.zorro_ram_read_request) @(negedge clk);
      dut.slv_reg0[30] = 0;
    end
    if (dut.zorro_ram_write_request) begin
      repeat (3) @(negedge clk);
      dut.slv_reg0[31] = 1;
      while (dut.zorro_ram_write_request) @(negedge clk);
      dut.slv_reg0[31] = 0;
    end
  end

  // -- the bus, as this bench drives it ----------------------------------------------
  integer react = 10, gap = 40;                  // ns: DTACK to the end, and to the next address
  integer ds_late = 0;                           // ns the strobes come later than usual
  integer skew = 0;                              // ns the DS1/DS0 pair comes after UDS/LDS
  reg probe = 0;                                 // a read with DOE as soon as the address is taken
  integer phase = 0;
  real t_fcs = 0, t_doe = 0;
  integer n_data_first = 0;                      // reads whose data was checked against DTACK
  integer e_fcs = 0;
  reg in_write = 0, in_read = 0, strobes_on = 0, no_early = 0;
  integer want = -1, prior = 0;                  // writes driven with this one, and before it
  integer dtack_edges = 0;                       // clock edges from /FCS to the dtack register
  integer n_safe = 0, n_fast = 0, n_early = 0;
  integer kind = -1;                             // how the last write was answered
  localparam integer K_SAFE = 0, K_FAST = 1, K_EARLY = 2;
  reg [31:0] pins = 0;

  integer doe_at = 40;                           // ns from /FCS to DOE
  integer d_edge = 0;                            // the edge the dtack register first rose on in a cycle
  real t_reg = 0;                                // and when

  // -- DTACK and the data drivers at the pins -------------------------------------
  // Since when the card has driven the data it drives now. The pins change on
  // clock edges and with DOE only.
  reg drv_on = 0;
  reg [31:0] drv_val = 0;
  real drv_since = 0;
  task automatic drv_sample(input real at);
    begin
      if (!(datadir && addrdir)) drv_on = 0;
      else if (!drv_on || {zdata, zaddr[22:7]} !== drv_val) begin
        drv_on = 1; drv_val = {zdata, zaddr[22:7]}; drv_since = at;
      end
    end
  endtask
  always @(posedge clk) begin : drv_edge
    real t;
    t = $realtime;
    #0.2;
    drv_sample(t);
  end
  always @(doe) begin : drv_doe
    real t;
    t = $realtime;
    #0.2;
    drv_sample(t);
  end
  localparam integer P_ANY = 0, P_WANT = 1, P_ARM = 2;
  integer pin_mode = P_ANY;                      // a read's data, when a case knows it
  reg [31:0] pin_want = 0;
  integer n_pin_reads = 0, n_pin_held = 0, n_pin_writes = 0;
  real pin_lead = 1000000.0;                     // shortest data to DTACK at the pins, ns
  always @(posedge dut.dtack) begin
    // the first rise: the card raises it again 256 clocks later for a master
    // that was not looking
    if (d_edge <= e_fcs) d_edge = edges;
    t_reg = $realtime;
  end
  // how long DTACK is at the pin, for a master that holds its cycle past it
  reg hold_check = 0;
  real t_pin = 0, pin_hold = 1000000.0;
  integer n_holds = 0;
  always @(negedge dtack) if (hold_check) begin
    n_holds = n_holds + 1;
    if ($realtime - t_pin < pin_hold) pin_hold = $realtime - t_pin;
    if ($realtime - t_pin < HOLD_NS - 0.01)
      fail($sformatf("%s: DTACK at the pin for %0.1f ns, want %0d", phase_name, $realtime - t_pin, HOLD_NS));
  end
  always @(posedge dtack) begin : pin_dtack
    real t, due;
    t = $realtime;
    t_pin = t;
    #0.3;
    if (zread) begin
      n_pin_reads = n_pin_reads + 1;
      if (t_reg < t_doe) n_pin_held = n_pin_held + 1;
      if (!drv_on)
        fail({phase_name, ": DTACK at the pin for a read with the data drivers off"});
      else begin
        if (t - drv_since < pin_lead) pin_lead = t - drv_since;
        if (t - drv_since < CLK - 0.01)
          fail($sformatf("%s: DTACK at the pin %0.1f ns after the data, want %0d", phase_name, t - drv_since, CLK));
        if (pin_mode != P_ANY && drv_val !== (pin_mode == P_ARM ? arm_data : pin_want))
          fail($sformatf("%s: DTACK at the pin with %h driven, want %h", phase_name, drv_val,
                         pin_mode == P_ARM ? arm_data : pin_want));
      end
    end else begin
      n_pin_writes = n_pin_writes + 1;
      due = t_reg > t_doe ? t_reg : t_doe;
      if (t - due > 0.01 || due - t > 0.01)
        fail($sformatf("%s: write DTACK at the pin at %0.1f, register %0.1f, DOE %0.1f", phase_name, t, t_reg, t_doe));
    end
  end

  // The data pins in the middle of every clock: the registers that drive them
  // change on clock edges only. (Verilator raises no event on a driven inout.)
  reg [31:0] pins_mid = 0;
  real t_mid = 0;
  always @(negedge clk) begin pins_mid = {zdata, zaddr[22:7]}; t_mid = $realtime; end

  // A DTACK register that rises while /FCS is high is the tail of a cycle
  // the master has given up; DOE keeps it off the pin.
  always @(posedge dut.dtack) if (!nfcs) begin
    dtack_edges = edges - e_fcs;
    if (in_write) begin
      if (!strobes_on) begin
        if (dtack_edges != 3)
          fail($sformatf("%s: DTACK before the strobes, %0d edges after /FCS", phase_name, dtack_edges));
        if (no_early) fail({phase_name, ": early DTACK with the early path off"});
        if (w_count != prior)
          fail($sformatf("%s: early DTACK with %0d of %0d earlier writes in DDR", phase_name, w_count, prior));
        if (!aresetn) fail({phase_name, ": early DTACK while the fabric is in reset"});
        kind = K_EARLY; n_early = n_early + 1;
      end else if (want >= 0) begin
        if (w_count == want) begin kind = K_SAFE; n_safe = n_safe + 1; end
        else if (w_count == want - 1) begin kind = K_FAST; n_fast = n_fast + 1; end
        else fail($sformatf("%s: write %0d has its DTACK with %0d writes in DDR", phase_name, want - 1, w_count));
      end else
        fail({phase_name, ": DTACK after strobes that were never driven"});
    end
    if (in_read) begin : data_first
      reg [31:0] before_;
      reg driven;
      before_ = pins_mid;
      driven = doe && t_mid > t_doe;            // the sample saw the card drive
      #0.2;                                     // before the master can let go
      if (driven && {zdata, zaddr[22:7]} !== before_) begin
        fail($sformatf("%s: read data %h reached the pins with DTACK, not a clock before", phase_name,
                       {zdata, zaddr[22:7]}));
      end
      if (driven) n_data_first = n_data_first + 1;
    end
  end

  task address_phase(input [31:0] a, input rd);
    begin
      phase = (phase + 3) % 10;
      @(negedge clk);
      // a probed read lets go of the address 8 ns after /FCS, which then has
      // to fall right after a negative edge
      if (probe && rd) #0.5;
      else #(phase + 0.5);
      za = {a[23:2], 1'b0}; zd = {a[31:24], 8'h00}; za_oe = 1; zd_oe = 1; zread = rd;
      #30 nfcs = 0; t_fcs = $realtime; e_fcs = edges;
      if (!rd) event_now;                        // a write cycle to the card
    end
  endtask

  task end_cycle;
    begin
      nuds = 1; nlds = 1; nds1 = 1; nds0 = 1; strobes_on = 0;
      doe = 0; nfcs = 1; za_oe = 0; zd_oe = 0;
    end
  endtask

  // One cycle. s: the strobes {UDS, LDS, DS1, DS0}. The master ends the cycle
  // react ns after DTACK, but holds each of its strobes strobe_min ns at least.
  integer strobe_min = 40;
  task bus(input [31:0] a, input rd, input [31:0] value, input [3:0] s);
    integer t, lag, rel;
    real t_ds;
    reg [31:0] seen;
    begin
      lag = skew < 0 ? -skew : skew;
      address_phase(a, rd);
      if (rd && probe) begin
        #8 za_oe = 0; zd_oe = 0; doe = 1; t_doe = $realtime;
      end else begin
        rel = doe_at < 30 ? doe_at : 30;         // the address goes, then DOE
        #(rel) za_oe = 0; zd_oe = 0;
        if (!rd) begin za = {value[15:0], 7'b0}; zd = value[31:16]; za_oe = 1; zd_oe = 1; end
        pause(doe_at - rel);
        doe = 1; t_doe = $realtime;
      end
      #(5 + ds_late);
      t_ds = $realtime; strobes_on = 1;
      // the pair that comes last, when the write has strobes in it
      if ((skew >= 0 && |s[1:0]) || (skew < 0 && |s[3:2])) t_ds = t_ds + lag;
      if (skew >= 0) begin
        nuds = !s[3]; nlds = !s[2];
        if (lag != 0) #(lag);
        nds1 = !s[1]; nds0 = !s[0];
      end else begin
        nds1 = !s[1]; nds0 = !s[0];
        if (lag != 0) #(lag);
        nuds = !s[3]; nlds = !s[2];
      end
      for (t = 0; t < 200000 && !dtack; t = t + 1) #1;
      if (!dtack) fail({phase_name, ": no DTACK"});
      seen = {zdata, zaddr[22:7]};
      pins = seen;
      pause(react);
      if ($realtime - t_ds < strobe_min) #(strobe_min - ($realtime - t_ds));
      if (rd && {zdata, zaddr[22:7]} !== seen)
        fail($sformatf("%s: read data changed after DTACK, %h to %h", phase_name, seen, {zdata, zaddr[22:7]}));
      end_cycle;
      pause(gap);
    end
  endtask
  task pause(input integer ns);                  // there is no zero delay to wait
    begin
      if (ns > 0) #(ns);
    end
  endtask

  // The master gives the cycle up `after` ns after /FCS, before any strobe.
  task abandoned(input [31:0] a, input rd, input integer after);
    reg [31:0] v;
    begin
      v = uniq(0);
      address_phase(a, rd);
      if (!rd) ev_n = ev_n - 1;                  // nothing is written
      if (after <= 30) #(after);
      else begin
        #30 za_oe = 0; zd_oe = 0;
        if (!rd) begin za = {v[15:0], 7'b0}; zd = v[31:16]; za_oe = 1; zd_oe = 1; end
        if (after <= 40) #(after - 30);
        else begin
          #10 doe = 1; t_doe = $realtime;
          #(after - 40);
        end
      end
      end_cycle;
      pause(gap);
    end
  endtask

  // -- writes ---------------------------------------------------------------------------
  function [31:0] phys(input [31:0] off);
    if (off[31]) phys = FRAM_DDR + off[30:0];
    else if (off >= 32'ha000 && off < 32'h10000) phys = (`USB_BLOCK_STORAGE_ADDRESS - 32'ha000) + off;
    else if (off >= 32'h8000 && off < 32'ha000) phys = (`TX_FRAME_ADDRESS - 32'h8000) + off;
    else if (off >= 32'h2000 && off < 32'h8000) phys = (`RX_FRAME_ADDRESS - 32'h2000) + off;
    else phys = `ARM_MEMORY_START + off;
  endfunction

  // a write of card memory or of one of the windows that go to DDR
  task wr_value(input [31:0] off, input [31:0] value, input [3:0] s);
    begin
      exp_addr[sent % LOG] = phys(off); exp_data[sent % LOG] = swapped(value);
      exp_strb[sent % LOG] = {s[0], s[1], s[2], s[3]};
      prior = sent; sent = sent + 1; want = sent;
      in_write = 1; kind = -1;
      bus(bus_addr(off), 0, value, s);
      in_write = 0; want = -1;
    end
  endtask
  task wr(input [31:0] off, input [3:0] s);
    begin
      wr_value(off, uniq(0), s);
    end
  endtask
  task wr_abandoned(input [31:0] off, input integer after);
    begin
      prior = sent; want = -1; in_write = 1;
      abandoned(bus_addr(off), 0, after);
      in_write = 0;
    end
  endtask

  task settle(input string what);
    integer k;
    begin
      for (k = 0; k < 400 && w_count != sent; k = k + 1) @(posedge clk);
      repeat (40) @(posedge clk);
      if (w_count != sent) begin
        fail($sformatf("%s: %0d writes reached DDR, %0d driven", what, w_count, sent));
        w_count = sent;
      end
    end
  endtask

  // -- reads ----------------------------------------------------------------------------
  real prev_m = 0;                               // the moment of the oldest answer still possible
  integer n_hit = 0, n_own = 0, n_reads = 0;
  reg last_hit = 0;

  // a longword, word or byte of card memory
  task rd_s(input [31:0] off, input [3:0] s);
    integer ars0;
    reg own;
    reg [31:0] a, v;
    real le, l, m, start;
    begin
      a = phys(off);
      ars0 = mem_ars;
      in_read = 1;
      bus(bus_addr(off), 1, 0, s);
      in_read = 0;
      start = t_fcs;
      n_reads = n_reads + 1;
      v = swapped(pins);
      own = mem_ars != ars0 && fill_a == a;
      last_hit = !own;
      le = ev_before(start - MARGIN);
      if (mem_ars == 0 || a < fill_a || a >= fill_a + 4 * fill_n)
        fail($sformatf("%s: %h answered without a DDR read of it (last: %h, %0d longwords)", phase_name, a, fill_a, fill_n));
      if (own) n_own = n_own + 1;
      else begin
        n_hit = n_hit + 1;
        if (a == line_last || a < line_last)
          fail($sformatf("%s: %h answered from the line at or below %h", phase_name, a, line_last));
        if (fill_t < le)
          fail($sformatf("%s: %h answered from a line read at %0.1f, retired at %0.1f", phase_name, a, fill_t, le));
        // DTACK follows the hit by one edge
        if (retired_since(d_edge - 1, fill_t))
          fail($sformatf("%s: %h answered from the line on or after the edge that retires it", phase_name, a));
        if (start - fill_t > MAX_AGE * CLK)
          fail($sformatf("%s: %h answered from a line %0.1f ns old", phase_name, a, start - fill_t));
      end
      if (w_count != sent)
        fail($sformatf("%s: read answered with %0d of %0d writes in DDR", phase_name, w_count, sent));
      l = fill_t;
      if (le > l) l = le;
      if (prev_m > l) l = prev_m;
      if (t_last_wr > l) l = t_last_wr;
      m = moment(a, v, l);
      if (m < 0)
        fail($sformatf("%s: %h answered %h, which DDR did not hold since %0.1f (now %h; fill %0.1f, event %0.1f, prev %0.1f, write %0.1f, %s)",
                       phase_name, a, v, l, ddr_rd(a), fill_t, le, prev_m, t_last_wr, own ? "own read" : "line"));
      else prev_m = m;
      line_last = a;
    end
  endtask
  task rd(input [31:0] off);
    begin
      rd_s(off, 4'hf);
    end
  endtask
  // a read that must have its own DDR read, or must come from the line
  task rd_from(input [31:0] off, input hit, input string what);
    begin
      rd(off);
      if (last_hit != hit)
        fail($sformatf("%s, %s: %h %s the line", phase_name, what, off, hit ? "not answered from" : "answered from"));
    end
  endtask
  // one of the windows from 0x2000 to 0x10000: its own data from DDR, and the
  // line is retired
  task rd_window(input [31:0] off, input [3:0] s);
    reg [31:0] a;
    begin
      if (off >= 32'h2000 && off < 32'h6000) a = (`RX_BACKLOG_ADDRESS - 32'h2000) + off + 32'h1800;  // slot 3
      else if (off >= 32'h6000 && off < 32'h8000) a = (`BOOT_ROM_ADDRESS - 32'h6000) + off;
      else a = phys(off);
      in_read = 1;
      bus(BOARD + off, 1, 0, s);
      in_read = 0;
      event_now;
      if (pins !== swapped(ddr_rd(a)))
        fail($sformatf("%s: window read at %h gave %h, want %h", phase_name, off, pins, swapped(ddr_rd(a))));
    end
  endtask
  // a window below 0x2000 the ARM answers
  task rd_arm(input [31:0] off);
    begin
      in_read = 1;
      bus(BOARD + off, 1, 0, 4'hf);
      in_read = 0;
      event_now;
      if (pins !== arm_data) fail($sformatf("%s: ARM-answered read gave %h, want %h", phase_name, pins, arm_data));
    end
  endtask
  task wr_arm(input [31:0] off);
    begin
      bus(BOARD + off, 0, uniq(0), 4'hf);
    end
  endtask
  task reg_read(input [31:0] off);
    begin
      bus(BOARD + REGS + off, 1, 0, 4'hf);
      event_now;
    end
  endtask
  task reg_write(input [31:0] off, input [31:0] value);
    begin
      bus(BOARD + REGS + off, 0, value, 4'hf);
    end
  endtask

  // -- the things that happen to the card ----------------------------------------------
  reg int_level = 0;
  task int_toggle;                               // the ARM raises or drops the interrupt
    begin
      int_level = !int_level;
      dut.slv_reg5 = {30'b0, 1'b1, int_level};
      repeat (4) @(posedge clk);
    end
  endtask
  task set_path(input [31:0] bits);
    begin
      @(negedge clk);
      if (dut.slv_reg6[3] && !bits[3]) event_now;
      dut.slv_reg6 = bits | ready;
      repeat (3) @(posedge clk);
    end
  endtask
  task fabric_reset(input integer width);        // ns
    begin
      aresetn = 0;
      #(width);
      aresetn = 1;
    end
  endtask
  // Without the ready bit the bench sets the main board's address itself and
  // there is no second board. With it, both go through autoconfig on the pins,
  // the main board first, then Fast RAM: the card says what it is (its type
  // byte: 128 MB linked to the next, then 256 MB; its size byte), and takes
  // the upper half of its address.
  integer n_autoconfig = 6;                      // three cycles a board
  task configure;
    integer c, skew_, late_;
    reg probe_, second;
    reg [15:0] want_byte;
    begin
      if (!ready[0]) begin
        dut.z3_ram_low = BOARD;
        dut.z3_confdone = 1;
        dut.zorro_state = 9;     // CONFIGURED: derives the window bounds
      end else begin
        probe_ = probe; skew_ = skew; late_ = ds_late;
        probe = 0; skew = 0; ds_late = 0;
        for (c = 0; c < n_autoconfig; c = c + 1) begin
          second = c >= 3;
          bus(c % 3 == 0 ? 32'hff000000 : c % 3 == 1 ? 32'hff000100 : 32'hff000044, c % 3 != 2,
              second ? {fram_base[31:16], 16'h0} : {BOARD[31:16], 16'h0}, c % 3 == 2 ? 4'b1100 : 4'hf);
          want_byte = c % 3 == 0 ? (second ? 16'hafff : 16'h9fff) : (second ? 16'h4fff : 16'hbfff);
          if (c % 3 != 2 && pins[31:16] !== want_byte)
            fail($sformatf("autoconfig cycle %0d: the card says %h, want %h", c, pins[31:16], want_byte));
        end
        probe = probe_; skew = skew_; ds_late = late_;
      end
      repeat (20) @(posedge clk);
    end
  endtask
  task zorro_reset;
    begin
      niorst = 0;
      #300 niorst = 1;
      #300;
      configure;
    end
  endtask

  // -- random load ------------------------------------------------------------------------
  reg storm_hold = 0, storm_paths = 0, storm_resets = 0, storm_arm = 0, storm_int = 0;
  reg [31:0] path_toggle = 0;                    // slv_reg6 bits the storm flips
  reg [31:0] s_hold = 32'h2026c0de, s_path = 32'h0badcafe, s_reset = 32'h5eed1234,
             s_arm = 32'h1234abcd, s_int = 32'h77aa3311;
  reg [31:0] stream = MEM;                       // where the reads are
  always begin
    wait (storm_hold);
    s_hold = xs(s_hold);
    repeat (1 + s_hold[7:4] % 10) @(negedge clk);
    case (s_hold[11:8] % 5)
      0: hold = 1;
      1: hold_aw = 1;
      2: hold_w = 1;
      3: hold_b = 1;
      default: begin hold_aw = 1; @(negedge clk); hold_w = 1; end
    endcase
    repeat (s_hold[2:0] + (s_hold[15:12] == 0 ? 60 : 0)) @(negedge clk);
    hold = 0; hold_aw = 0; hold_w = 0; hold_b = 0;
  end
  always begin
    wait (storm_paths);
    s_path = xs(s_path);
    #(30 + s_path[14:4] % 900);
    @(negedge clk);
    if (storm_paths) begin : flip
      reg [31:0] bit_;
      case (s_path[17:16])
        0: bit_ = FAST;
        1: bit_ = EARLY;
        default: bit_ = (s_path[20:18] == 0) ? AHEAD : FAST;
      endcase
      bit_ = bit_ & path_toggle;
      if (bit_ == AHEAD && dut.slv_reg6[3]) event_now;
      dut.slv_reg6 = dut.slv_reg6 ^ bit_;
    end
  end
  always begin
    wait (storm_resets);
    s_reset = xs(s_reset);
    #(400 + s_reset[15:4] % 8000);
    if (storm_resets) fabric_reset(10 + s_reset[1:0] * 10 + (s_reset[23:21] == 0 ? 700 : 0));
  end
  always begin
    wait (storm_arm);
    s_arm = xs(s_arm);
    #(10 + s_arm[10:4]);
    // mostly in and just ahead of the lines being read
    arm_write(s_arm[31:29] == 0 ? area + {18'b0, s_arm[23:12], 2'b0} : stream - 16 + {25'b0, s_arm[16:12], 2'b0});
  end
  always begin
    wait (storm_int);
    s_int = xs(s_int);
    #(500 + s_int[15:4]);
    @(negedge clk);                              // clear of the edge that takes it
    if (storm_int) begin
      int_level = !int_level;
      dut.slv_reg5 = {30'b0, 1'b1, int_level};
    end
  end
  task storm_off;
    begin
      storm_hold = 0; storm_paths = 0; storm_resets = 0; storm_arm = 0; storm_int = 0;
      #20000;
      hold = 0; hold_aw = 0; hold_w = 0; hold_b = 0; aresetn = 1;
      react = 10; gap = 40; ds_late = 0; skew = 0;
    end
  endtask

  // -- early writes -------------------------------------------------------------------------
  // whether a directed write took the path asked of it
  task expect_kind(input integer want_kind, input string what);
    begin
      if (kind != want_kind)
        fail($sformatf("%s, %s: answered as %0d, want %0d (0 safe, 1 fast, 2 early)", phase_name, what, kind, want_kind));
    end
  endtask

  task early_basics(input [31:0] bits);
    integer i, s;
    begin
      phase_name = $sformatf("early basics, slv_reg6 %0h", bits);
      set_path(bits);
      for (i = 0; i < 16; i = i + 1) begin
        wr(area + i * 4, 4'hf);
        expect_kind(K_EARLY, "longword");
      end
      // every combination of the four strobes, alone and with the pairs apart
      for (s = 1; s < 16; s = s + 1) begin
        skew = 0; wr(area + 32'h100 + s * 4, s); expect_kind(K_EARLY, "bytes");
        skew = 9; wr(area + 32'h140 + s * 4, s);
        skew = -9; wr(area + 32'h180 + s * 4, s);
      end
      skew = 0;
      // the windows below card memory are not early
      no_early = 1;
      wr(32'h2040, 4'hf);
      wr(32'h8040, 4'hf);
      wr(32'ha040, 4'hf);
      wr_arm(32'h0100);
      reg_write(32'h34, 32'h12345678);
      no_early = 0;
      // the shortest cycles, back to back
      react = 0;
      for (i = 0; i < 64; i = i + 1) begin
        gap = (i < 32) ? 0 : i % 4 * 5;
        wr(area + 32'h200 + i * 4, (i % 5 == 4) ? 4'h3 : 4'hf);
        expect_kind(K_EARLY, "shortest cycle");
      end
      react = 10; gap = 40;
      for (i = 0; i < 4; i = i + 1) rd(area + 32'h200 + i * 4);
      settle(phase_name);
    end
  endtask

  // AXI holds one or both channels, or the response
  task early_stalls(input [31:0] bits);
    integer c, had;
    begin
      phase_name = $sformatf("early stalls, slv_reg6 %0h", bits);
      set_path(bits);
      for (c = 0; c < 3; c = c + 1) begin
        had = w_count;
        hold = (c == 0); hold_aw = (c == 1); hold_w = (c == 2);
        wr(area + 32'h400 + c * 16, 4'hf);       // the port is free when it starts
        expect_kind(K_EARLY, "stalled write");
        if (w_count != had) fail({phase_name, ": a stalled write reached DDR"});
        fork
          wr(area + 32'h404 + c * 16, 4'hf);     // waits for the one ahead of it
          begin
            #600;
            if (dtack || dut.dtack) fail({phase_name, ": DTACK for a write behind a stalled one"});
            hold = 0; hold_aw = 0; hold_w = 0;
          end
        join
        expect_kind(bits[1] ? K_FAST : K_SAFE, "write behind a stalled one");
        rd(area + 32'h404 + c * 16);
        rd(area + 32'h400 + c * 16);
        settle(phase_name);

        // a read and a doorbell behind a stalled early write
        had = w_count;
        hold = (c == 0); hold_aw = (c == 1); hold_w = (c == 2);
        wr(area + 32'h408 + c * 16, 4'hf);
        fork
          rd(area + 32'h408 + c * 16);
          begin
            #600;
            if (dut.dtack) fail({phase_name, ": read answered while the write ahead of it is stalled"});
            hold = 0; hold_aw = 0; hold_w = 0;
          end
        join
        hold = (c == 0); hold_aw = (c == 1); hold_w = (c == 2);
        wr(area + 32'h40c + c * 16, 4'hf);
        fork
          reg_write(32'h108, 32'h00010001);     // the doorbell
          begin
            #600;
            if (dut.dtack) fail({phase_name, ": doorbell answered while the write ahead of it is stalled"});
            hold = 0; hold_aw = 0; hold_w = 0;
          end
        join
        settle(phase_name);
      end
      // the response held: the next write is still early, the read waits
      hold_b = 1;
      wr(area + 32'h440, 4'hf);
      wr(area + 32'h444, 4'hf);
      expect_kind(K_EARLY, "write with a response owed");
      fork
        rd(area + 32'h440);
        begin
          #600;
          if (dut.dtack) fail({phase_name, ": read answered with a write response owed"});
          hold_b = 0;
        end
      join
      // more writes than the fabric counts responses for
      hold_b = 1;
      fork
        begin : many
          integer i;
          for (i = 0; i < 20; i = i + 1) wr(area + 32'h480 + i * 4, 4'hf);
        end
        begin #6000; hold_b = 0; end
      join
      rd(area + 32'h480);
      settle(phase_name);
    end
  endtask

  // a fabric reset at every point around an early write and the one after it
  task early_resets(input [31:0] bits);
    integer off, w, stall, width, n;
    begin
      phase_name = $sformatf("early and fabric resets, slv_reg6 %0h", bits);
      set_path(bits);
      n = 0;
      for (stall = 0; stall < 2; stall = stall + 1)
        for (w = 0; w < 3; w = w + 1)
          for (off = -30; off <= 220; off = off + 5) begin
            width = (w == 0) ? 10 : (w == 1) ? 30 : 400;
            ds_late = 60;                        // the strobes 105 ns after /FCS
            if (stall) hold = 1;                 // posted, not yet taken
            fork
              begin
                wr(area + 32'h800 + (n % 256) * 4, (n % 7 == 3) ? 4'b0110 : 4'hf);
                wr(area + 32'hc00 + (n % 256) * 4, 4'hf);
              end
              begin
                @(posedge za_oe);
                pause(30 + off);
                fabric_reset(width);
                #60;
                hold = 0;
              end
            join
            ds_late = 0;
            settle(phase_name);
            n = n + 1;
          end
      // a long reset the write waits out, the master already on its next cycle
      ds_late = 0;
      fork
        begin
          wr(area + 32'h700, 4'hf);
          wr(area + 32'h704, 4'hf);
        end
        begin
          @(posedge strobes_on);
          fabric_reset(1);
          aresetn = 0;
          #900;
          if (dut.dtack) fail({phase_name, ": DTACK for a write behind one that waits out a fabric reset"});
          aresetn = 1;
        end
      join
      settle(phase_name);
      // one channel has taken its half when the reset comes
      for (w = 0; w < 2; w = w + 1) begin
        if (w == 0) hold_w = 1; else hold_aw = 1;
        fork
          wr(area + 32'h708 + w * 4, 4'hf);
          begin
            wait (w == 0 ? aw_got : w_got);
            repeat (3) @(posedge clk);
            @(negedge clk) fabric_reset(30);
            #60;
            hold_aw = 0; hold_w = 0;
          end
        join
        expect_kind(K_EARLY, "half taken");
        settle(phase_name);
      end
      // and with the fabric in reset when the cycle starts, it is not early
      aresetn = 0;
      no_early = 1;
      fork
        wr(area + 32'h710, 4'hf);
        begin #400 aresetn = 1; end
      join
      no_early = 0;
      settle(phase_name);
      rd(area + 32'h710);
    end
  endtask

  task early_abandoned(input [31:0] bits);
    integer i, c, after;
    begin
      phase_name = $sformatf("abandoned writes, slv_reg6 %0h", bits);
      set_path(bits);
      for (i = 0; i < 24; i = i + 1) begin
        after = (i % 8 == 0) ? 30 : (i % 8 == 1) ? 40 : (i % 8 == 2) ? 55 : (i % 8 == 3) ? 75 :
                (i % 8 == 4) ? 100 : (i % 8 == 5) ? 140 : (i % 8 == 6) ? 250 : 600;
        gap = (i / 8 == 1) ? 0 : 40;
        wr_abandoned(area + 32'h900 + i * 4, after);
        if (i / 8 == 2) begin
          // a cycle abandoned while the fabric resets
          fork
            wr_abandoned(area + 32'h980 + i * 4, after);
            begin @(negedge nfcs); #20 fabric_reset(30); end
          join
        end
        wr(area + 32'h9c0 + i * 4, 4'hf);
        if (i / 8 == 0 && bits[2]) expect_kind(K_EARLY, "after an abandoned cycle");
        wr_abandoned(area + 32'h900 + i * 4, after);
        settle(phase_name);
        rd(area + 32'h900 + i * 4);
      end
      // abandoned behind a stalled write
      gap = 40;
      hold = 1;
      fork
        begin
          wr(area + 32'ha00, 4'hf);              // on the safe path it waits
          wr_abandoned(area + 32'ha04, 300);
        end
        #900 hold = 0;
      join
      wr(area + 32'ha08, 4'hf);
      settle(phase_name);
      rd(area + 32'ha04);
    end
  endtask

  // how far apart the two strobe pairs of a longword may arrive
  integer tolerance = -1;
  integer shortest = -1;                         // strobe time the early path needs, ns
  task measure_skew;
    integer s, i, dir, bad, t0;
    reg bad2;
    begin
      bad2 = 0;
      phase_name = "strobe skew";
      set_path(EARLY | FAST);
      tolerance = -1;
      shortest = -1;
      bad = 0;
      for (s = 0; s <= 40; s = s + 1) begin
        t0 = torn;
        measuring = 1;
        for (dir = 0; dir < 2; dir = dir + 1) begin
          skew = dir ? -s : s;
          for (i = 0; i < 10; i = i + 1) begin
            wr(area + 32'hb00 + i * 4, 4'hf);
            if (kind != K_EARLY) fail("strobe skew: a write was not early");
          end
        end
        settle(phase_name);
        measuring = 0;
        if (torn == t0 && !bad) tolerance = s;
        if (torn != t0 && !bad) begin
          $display("INFO early path, strobe pairs %0d ns apart: %0d of 20 writes lost a pair", s, torn - t0);
          bad = 1;
        end
      end
      skew = 0;
      if (tolerance < 2 * CLK - 1)
        fail($sformatf("early path: strobe pairs only %0d ns apart are taken, want %0d", tolerance, 2 * CLK - 1));
      // how short the master may make its strobes: DTACK is long out
      react = 0;
      for (s = 40; s >= 20 && !bad2; s = s - 1) begin
        t0 = wrong;
        measuring = 1;
        strobe_min = s;
        for (i = 0; i < 20; i = i + 1) wr(area + 32'hb80 + i * 4, 4'hf);
        settle(phase_name);
        measuring = 0;
        if (wrong == t0) shortest = s; else bad2 = 1;
      end
      strobe_min = 40; react = 10;
      // A master that has its DTACK may let go of the data this soon.
      if (shortest < 0 || shortest > EARLY_STROBE_NS)
        fail($sformatf("early path strobe width: data strobes of %0d ns are not all taken, %0d ns needed",
                       EARLY_STROBE_NS, shortest));
      // exact, at the limit
      for (s = 0; s <= 2 * CLK - 1; s = s + 1) begin
        skew = (s % 2) ? -s : s;
        for (i = 0; i < 10; i = i + 1) wr(area + 32'hb40 + i * 4, 4'hf);
      end
      skew = 0;
      settle(phase_name);
    end
  endtask

  // a path change before /FCS, 5 ns after it, and with the cycle under way
  task path_changes;
    integer i, j, n;
    reg [31:0] p [0:3];
    integer k [0:3];
    begin
      p[0] = SAFE; k[0] = K_SAFE;
      p[1] = FAST; k[1] = K_FAST;
      p[2] = EARLY | SAFE; k[2] = K_EARLY;
      p[3] = EARLY | FAST; k[3] = K_EARLY;
      for (i = 0; i < 4; i = i + 1)
        for (j = 0; j < 4; j = j + 1)
          if (i != j)
            for (n = 0; n < 10; n = n + 1) begin
              phase_name = $sformatf("path %0h to %0h", p[i], p[j]);
              set_path(p[i]);
              dut.slv_reg6 = p[j] | ready;
              wr(area + 32'hd00 + n * 4, 4'hf);
              expect_kind(k[j], "change before /FCS");

              set_path(p[i]);
              fork
                wr(area + 32'hd40 + n * 4, 4'hf);
                begin @(negedge nfcs); #5 dut.slv_reg6 = p[j] | ready; end
              join
              expect_kind(k[j], "change 5 ns after /FCS");

              set_path(p[i]);
              ds_late = 100;
              fork
                wr(area + 32'hd80 + n * 4, 4'hf);
                begin @(negedge nfcs); #100 dut.slv_reg6 = p[j] | ready; end
              join
              ds_late = 0;
              expect_kind(k[i], "change mid-cycle");
              wr(area + 32'hdc0 + n * 4, 4'hf);
              expect_kind(k[j], "the write after a change mid-cycle");
              settle(phase_name);
            end
    end
  endtask

  reg [31:0] r_main = 32'h13572468;
  reg [31:0] r_board = 32'h6c8e944d;
  // mix: each write goes to either board at random
  task write_storm(input integer count, input integer skew_max, input [31:0] toggles, input bit mix,
                   input string what);
    integer i;
    reg [31:0] to;
    reg [3:0] s;
    reg [31:0] off;
    integer e0, o0;
    begin
      phase_name = what;
      e0 = n_early; o0 = n_safe + n_fast;
      set_path(EARLY);
      path_toggle = toggles;
      storm_hold = 1; storm_paths = 1; storm_resets = 1;
      off = area + 32'h1000;
      for (i = 0; i < count; i = i + 1) begin
        r_main = xs(r_main);
        s = (r_main[3:0] < 4) ? r_main[7:4] : 4'hf;
        if (s == 0) s = 4'b1100;
        off = r_main[8] ? off + 4 : area + 32'h1000 + {22'b0, r_main[17:10], 2'b0};
        react = r_main[19:18] * 5;
        gap = (r_main[21:20] == 0) ? 0 : r_main[24:22] * 10;
        skew = (r_main[25]) ? $signed({1'b0, r_main[30:26]}) % (skew_max + 1) : 0;
        if (r_main[31]) skew = -skew;
        r_main = xs(r_main);
        ds_late = (r_main[2:0] == 0) ? r_main[10:3] : 0;
        r_board = xs(r_board);
        to = (mix && r_board[7]) ? off ^ FRAM : off;
        if (r_main[14:11] == 0) wr_abandoned(to, 30 + r_main[22:15]);
        wr(to, s);
        if (r_main[26:23] == 0) rd(to);
        if (r_main[31:27] == 0) reg_write(32'h108, 32'h00010001);
        if (i % 256 == 255) begin
          storm_resets = 0; storm_hold = 0;
          #20000 hold = 0; hold_aw = 0; hold_w = 0; hold_b = 0; aresetn = 1;
          settle(what);
          storm_resets = 1; storm_hold = 1;
        end
      end
      storm_off;
      settle(what);
      if (n_early - e0 < count / 8 || n_safe + n_fast - o0 < count / 16)
        fail($sformatf("%s: %0d early and %0d other cycles of %0d", what, n_early - e0, n_safe + n_fast - o0, count));
      $display("INFO %s%s: %0d writes, %0d early, %0d safe or fast", board, what, count, n_early - e0,
               n_safe + n_fast - o0);
    end
  endtask

  // -- read-ahead -----------------------------------------------------------------------
  integer lines = 0;
  function [31:0] next_line(input dummy);       // a line nothing has read lately
    begin
      lines = lines + 1;
      next_line = area + 32'h4000 + (lines % 64) * 32'h80;
    end
  endfunction

  task streams(input [31:0] bits);
    integer i, j, ars0, step;
    reg [31:0] a;
    begin
      phase_name = $sformatf("streams, slv_reg6 %0h", bits);
      set_path(bits);
      for (i = 0; i < 2; i = i + 1) begin
        probe = i[0];
        // four lines in a row, the ARM writing around the reader
        a = area + 32'h2000 + i * 32'h100;
        arm_lines(a); arm_lines(a + 32'h80);
        ars0 = mem_ars;
        for (j = 0; j < 64; j = j + 1) begin
          gap = (j % 3) * 30;
          if (j % 3 == 0) begin arm_write(a + j * 4); arm_write(a + j * 4 + 8); arm_write(a + j * 4 - 4); end
          rd(a + j * 4);
        end
        if (mem_ars - ars0 != 4)
          fail($sformatf("%s: %0d DDR reads for 64 longwords going up, want 4", phase_name, mem_ars - ars0));
        // forward skips inside a line
        for (step = 2; step <= 7; step = step + 1) begin
          a = next_line(0);
          arm_lines(a);
          ars0 = mem_ars;
          for (j = 0; j < 16; j = j + step) begin
            rd(a + j * 4);
            arm_lines(a);
          end
          if (mem_ars - ars0 != 1)
            fail($sformatf("%s: %0d DDR reads for every %0d. longword of a line, want 1", phase_name, mem_ars - ars0, step));
        end
        // the same address again and again, and going backward
        a = next_line(0);
        for (j = 0; j < 4; j = j + 1) begin
          rd_from(a + 16, 0, "the same address again");
          arm_lines(a);
        end
        for (j = 15; j >= 0; j = j - 1) begin
          rd_from(a + j * 4, 0, "going backward");
          arm_lines(a);
        end
        // skip forward, then back to what was skipped, then forward again
        rd(a + 8); arm_lines(a); rd_from(a + 32, 1, "skip"); arm_lines(a);
        rd_from(a + 16, 0, "back to the skipped"); arm_lines(a); rd_from(a + 20, 1, "after it");
        // words and bytes
        a = next_line(0);
        arm_lines(a);
        rd_s(a, 4'b1100); rd_s(a, 4'b0011); arm_lines(a);
        rd_s(a + 4, 4'b1100); rd_s(a + 8, 4'b0011); rd_s(a + 12, 4'b1000); rd_s(a + 16, 4'b0100);
        rd_s(a + 20, 4'b0010); rd_s(a + 24, 4'b0001); arm_lines(a);
        rd_s(a + 24, 4'b0001); rd_s(a + 24, 4'b1000);
        // the shortest cycles
        react = 0; gap = 0;
        a = next_line(0);
        arm_lines(a);
        for (j = 0; j < 32; j = j + 1) rd(a + j * 4);
        react = 10; gap = 40;
      end
      probe = 0;
    end
  endtask

  // beats that come late: nothing is answered before it has landed
  task slow_beats(input [31:0] bits);
    integer g, j;
    reg [31:0] a;
    begin
      phase_name = $sformatf("slow beats, slv_reg6 %0h", bits);
      set_path(bits);
      r_lat = 6;
      for (g = 4; g <= 120; g = g + 29) begin
        r_gap = g;
        probe = g[0];
        a = next_line(0);
        arm_lines(a);
        rd(a);
        arm_lines(a);
        rd(a + 8 * 4);                          // far ahead of the beats
        arm_lines(a);
        for (j = 9; j < 14; j = j + 1) rd(a + j * 4);
        a = next_line(0);
        arm_lines(a);
        for (j = 0; j < 24; j = j + 1) rd(a + j * 4);   // on the heels of the beats
        if (16 * (g + 2) < MAX_AGE) begin       // all landed before it is too old
          a = next_line(0);
          rd(a); arm_lines(a);
          #(16 * (g + 2) * CLK);
          rd_from(a + 60, 1, "after the whole line landed");
        end
      end
      r_gap = 0; probe = 0;
    end
  endtask

  // one thing that retires the line. From WINDOW_EVENTS on: a longword, word
  // and byte read of each of the four windows DDR answers
  // From OTHER_EVENTS on, with both boards configured: a write to the other one
  localparam integer WINDOW_EVENTS = 13, OTHER_EVENTS = WINDOW_EVENTS + 12, N_EVENTS = OTHER_EVENTS + 2;
  function [31:0] window_off(input integer k);
    case ((k - WINDOW_EVENTS) / 3)
      0: window_off = 32'h2000;                 // receive
      1: window_off = 32'h6000;                 // boot ROM
      2: window_off = 32'h8000;                 // transmit
      default: window_off = 32'hfffc;           // the top of SD/USB
    endcase
  endfunction
  function [3:0] window_strobes(input integer k);
    case ((k - WINDOW_EVENTS) % 3)
      0: window_strobes = 4'hf;
      1: window_strobes = 4'b0011;
      default: window_strobes = 4'b0100;
    endcase
  endfunction
  function string event_name(input integer k);
    if (k >= OTHER_EVENTS)
      event_name = k == OTHER_EVENTS ? "a write to the other board at the same offset" :
                   "a byte write elsewhere on the other board";
    else if (k >= WINDOW_EVENTS)
      event_name = $sformatf("a window read at %h, strobes %b", window_off(k), window_strobes(k));
    else case (k)
      0: event_name = "a write into the line";
      1: event_name = "a write elsewhere";
      2: event_name = "a write to a window";
      3: event_name = "a register write";
      4: event_name = "a doorbell";
      5: event_name = "an interrupt acknowledge";
      6: event_name = "a register read";
      7: event_name = "a read the ARM answers";
      8: event_name = "a write the ARM answers";
      9: event_name = "an interrupt change";
      10: event_name = "read-ahead off and on";
      11: event_name = "a fabric reset";
      default: event_name = "a Zorro reset";
    endcase
  endfunction
  function is_cycle(input integer k);           // it is a bus cycle of its own
    is_cycle = k <= 8 || k >= WINDOW_EVENTS;
  endfunction
  task do_event(input integer k, input [31:0] a);
    reg [31:0] bits;
    begin
      if (k >= OTHER_EVENTS) begin
        if (k == OTHER_EVENTS) wr(a ^ FRAM, 4'hf);
        else wr((a ^ FRAM) + 32, 4'b0010);
      end else if (k >= WINDOW_EVENTS) rd_window(window_off(k), window_strobes(k));
      else case (k)
        0: wr(a + 32, 4'hf);
        1: wr(a + 32'h2000, 4'b0100);
        2: wr(32'h8040, 4'hf);
        3: reg_write(32'h34, 32'h0);
        4: reg_write(32'h108, 32'h00010001);
        5: reg_write(32'h10c, 32'h00010001);
        6: reg_read(32'h0);
        7: rd_arm(32'h0100);
        8: wr_arm(32'h0200);
        9: int_toggle;
        10: begin
          bits = dut.slv_reg6;
          set_path(bits & ~AHEAD);
          #(20);
          set_path(bits);
        end
        11: fabric_reset(30);
        default: zorro_reset;
      endcase
    end
  endtask

  // the event before the miss, while the miss waits for DDR, with beats
  // outstanding, and between two answers of a complete line. After an event
  // during or after the fill, the bench reads once all its beats have landed.
  // An event from outside the bus while the miss still waits makes it ask DDR
  // again, and the line of that second read may answer.
  task retiring(input [31:0] bits);
    integer k, pos, n;
    reg [31:0] a;
    begin
      set_path(bits);
      for (k = 0; k < (ready[0] ? N_EVENTS : OTHER_EVENTS); k = k + 1)
        for (pos = 0; pos < 4; pos = pos + 1)
          for (n = 0; n < 2; n = n + 1) begin
            phase_name = $sformatf("%s, position %0d, slv_reg6 %0h", event_name(k), pos, bits);
            a = next_line(0);
            arm_lines(a);
            r_lat = (pos == 1) ? 100 : 6;
            r_gap = (pos == 2) ? 60 : 0;
            case (pos)
              0: begin
                do_event(k, a);
                arm_lines(a);
                rd(a);
              end
              1: begin
                if (is_cycle(k) || k == 12) begin
                  abandoned(bus_addr(a), 1, 150); // its fill is under way
                  arm_lines(a);
                  do_event(k, a);
                end else begin
                  fork
                    rd(a);
                    begin
                      @(negedge nfcs);
                      #(200 + n * 300);
                      arm_lines(a);
                      do_event(k, a);
                    end
                  join
                end
              end
              2: begin
                rd(a);
                arm_lines(a);
                do_event(k, a);
              end
              default: begin
                rd(a);
                #2000;
                rd_from(a + 4, 1, "before the event");
                arm_lines(a);
                do_event(k, a);
              end
            endcase
            // mpf_next first, then further up
            if (pos == 1) #3000;
            if (pos == 2) #10000;
            probe = n[0];
            if (pos == 3) begin
              if (n == 0) rd_from(a + 8, 0, "after the event"); else rd_from(a + 20, 0, "after the event");
            end else if (pos == 2 || (pos == 1 && (is_cycle(k) || k == 12))) begin
              if (n == 0) rd_from(a + 4, 0, "after the event"); else rd_from(a + 20, 0, "after the event");
            end else
              rd(a + 4 + n * 16);
            rd(a + 24);
            rd(a + 28);
            probe = 0;
            r_lat = 6; r_gap = 0;
            settle(phase_name);
          end
    end
  endtask

  // just below and just above MPF_MAX_AGE after the line was asked for
  task expiry(input [31:0] bits);
    integer d, second;
    real target;
    reg [31:0] a;
    begin
      phase_name = $sformatf("expiry, slv_reg6 %0h", bits);
      set_path(bits);
      for (d = 0; d < 5; d = d + 1)
        for (second = 4; second <= 8; second = second + 4) begin : one
          integer delta;
          case (d)
            0: delta = -20;
            1: delta = -3;
            2: delta = 1;
            3: delta = 20;
            default: delta = 3000;               // long past the age counter's top
          endcase
          a = next_line(0);
          arm_lines(a);
          rd_from(a, 0, "first of the line");
          arm_lines(a);
          target = fill_t + (MAX_AGE + delta) * CLK;
          #(target - $realtime - 45.0);
          @(posedge clk);
          phase = 7;                             // bus() adds 3: /FCS 30.5 ns after the next falling edge
          rd(a + second);
          if (t_fcs < target - 6 || t_fcs > target + 10)
            fail($sformatf("%s: the bench aimed at %0.1f and hit %0.1f", phase_name, target, t_fcs));
          if (last_hit != (delta < 0))
            fail($sformatf("%s: %0d clocks from MPF_MAX_AGE the read %s the line", phase_name, delta,
                           last_hit ? "came from" : "missed"));
        end
    end
  endtask

  // a line stops at a 4 KB boundary, and the next one starts there
  task boundaries(input [31:0] bits);
    integer i, j, ars0, want_ars;
    reg [31:0] a;
    begin
      phase_name = $sformatf("4 KB boundary, slv_reg6 %0h", bits);
      set_path(bits);
      for (i = 0; i < 5; i = i + 1) begin
        a = area + 32'h1000 * (i + 2) - ((i == 0) ? 4 : (i == 1) ? 16 : (i == 2) ? 60 : (i == 3) ? 64 : 68);
        // 20 longwords: 1+16+3, 4+16, 15+5, 16+4, 16+1+3
        want_ars = (i == 0 || i == 4) ? 3 : 2;
        for (j = 0; j < 40; j = j + 1) arm_write(a + j * 4);
        probe = i[0];
        ars0 = mem_ars;
        for (j = 0; j < 20; j = j + 1) begin
          rd(a + j * 4);
          if (j % 4 == 0) arm_write(a + j * 4 + 4);
        end
        probe = 0;
        if (mem_ars - ars0 != want_ars)
          fail($sformatf("%s: %0d DDR reads for 20 longwords from %h, want %0d", phase_name, mem_ars - ars0, a, want_ars));
        // skip over the boundary
        rd(a); rd(a + 4); rd(a + 72); rd(a + 76);
      end
    end
  endtask

  // a status in a window, then card memory: the read after it comes from DDR,
  // the one after that from its line again
  task windows_between(input [31:0] bits);
    integer i;
    reg [31:0] a;
    begin
      phase_name = $sformatf("window reads in between, slv_reg6 %0h", bits);
      set_path(bits);
      for (i = 0; i < 4; i = i + 1) begin
        a = next_line(0);
        arm_lines(a);
        probe = i[0];
        rd(a);                          rd_window(32'h2000 + i * 16, 4'hf);
        arm_lines(a);
        rd_from(a + 4, 0, "after the receive window");
        rd_from(a + 8, 1, "no window in between");
        rd_window(32'h6000, 4'b1100);
        arm_lines(a);
        rd_from(a + 20, 0, "after the boot ROM");   // skipping
        rd_window(32'h2004 + i * 16, 4'b0001); rd_window(32'h2008 + i * 16, 4'hf);
        rd_from(a + 24, 0, "after two receive reads");
        rd_window(32'h8000 + i * 4, 4'b0010);
        rd_from(a + 28, 0, "after the transmit window");
        rd_window(32'ha000 + i * 4, 4'hf);
        arm_lines(a);
        rd_from(a + 32, 0, "after the SD/USB window");
        probe = 0;
      end
    end
  endtask

  task written_back(input [31:0] bits);
    integer s, j;
    reg [31:0] a, value;
    begin
      phase_name = $sformatf("writes and read-back, slv_reg6 %0h", bits);
      set_path(bits);
      for (s = 1; s < 16; s = s + 1) begin
        a = next_line(0);
        arm_lines(a);
        rd(a);
        rd(a + 4);
        value = uniq(0);
        probe = s[0];
        wr_value(a + 12, value, s);             // into the line
        rd(a + 8);
        rd(a + 12);
        if (s == 15 && pins !== value) fail({phase_name, ": a longword written was not read back"});
        rd(a + 16);
        wr_value(a + 32'h2000, ~value, s);      // outside it
        react = 0; gap = 0;
        rd(a + 20);
        rd(a + 32'h2000);
        wr(a + 24, s);
        rd(a + 24);
        wr(a + 28, s);
        rd(a + 32);
        react = 10; gap = 40;
        probe = 0;
      end
      settle(phase_name);
    end
  endtask

  task resets_and_abandons(input [31:0] bits);
    integer i, j, after;
    reg [31:0] a;
    begin
      phase_name = $sformatf("fabric reset during a fill, slv_reg6 %0h", bits);
      set_path(bits);
      // while the miss waits for DDR, and with beats outstanding
      for (i = 0; i < 80; i = i + 1) begin
        a = next_line(0);
        arm_lines(a);
        r_lat = 10; r_gap = 2;
        fork
          rd(a);
          begin
            @(negedge nfcs);
            #(10 + i * 7);
            fabric_reset(10 + (i % 3) * 20);
          end
        join
        arm_lines(a);
        rd(a + 4);
        rd(a + 8);
      end
      phase_name = $sformatf("abandoned reads, slv_reg6 %0h", bits);
      for (i = 0; i < 96; i = i + 1) begin
        after = 25 + (i / 3) * 11;
        r_lat = (i % 2) ? 30 : 6; r_gap = (i % 5 == 0) ? 7 : 0;
        a = next_line(0);
        arm_lines(a);
        probe = i[2];
        if (i % 4 == 3) begin rd(a); arm_lines(a); abandoned(bus_addr(a + 4), 1, after); end
        else abandoned(bus_addr(a), 1, after);
        arm_lines(a);
        gap = (i % 2) ? 0 : 40;
        case (i % 3)
          0: begin rd(a); rd(a + 4); end
          1: begin rd(a + 4); rd(a + 8); end
          default: begin rd(a + 32'h2000); rd(a + 8); end
        endcase
        gap = 40; probe = 0;
      end
      r_lat = 6; r_gap = 0;
    end
  endtask

  // copies within the card: early writes and the read-ahead line together
  task copies(input [31:0] bits);
    integer i, j;
    reg [31:0] src, dst;
    begin
      phase_name = $sformatf("copies, slv_reg6 %0h", bits);
      set_path(bits);
      for (i = 0; i < 8; i = i + 1) begin
        src = next_line(0);
        dst = src + 32'h2000;
        arm_lines(src);
        react = (i % 2) ? 0 : 15; gap = (i % 3) * 20;
        storm_hold = i[2];
        for (j = 0; j < 20; j = j + 1) begin
          rd(src + j * 4);
          wr_value(dst + j * 4, swapped(pins), 4'hf);
          if (j % 4 == 1) arm_write(src + j * 4 + 4);
          if (j % 5 == 4) begin
            // read two, write two
            rd(src + j * 4 + 4); rd(src + j * 4 + 8);
            wr(dst + j * 4 + 4, 4'hf); wr(src + j * 4 + 12, 4'hf);
          end
        end
        if (i[2]) begin storm_hold = 0; #3000 hold = 0; hold_aw = 0; hold_w = 0; hold_b = 0; end
        for (j = 0; j < 20; j = j + 1) rd(dst + j * 4);
        settle(phase_name);
      end
      react = 10; gap = 40;
    end
  endtask

  task read_storm(input integer count);
    integer i, c0, h0, o0, e0;
    reg [31:0] r, off;
    begin
      phase_name = "read storm";
      h0 = n_hit; o0 = n_own; e0 = n_early;
      set_path(AHEAD | EARLY | FAST);
      path_toggle = AHEAD | EARLY | FAST;
      r_rand = 1;
      storm_arm = 1; storm_int = 1; storm_paths = 1; storm_resets = 1; storm_hold = 1;
      stream = area + 32'h3000;
      for (i = 0; i < count; i = i + 1) begin
        r_main = xs(r_main);
        r = r_main;
        r_main = xs(r_main);
        react = r_main[1:0] * 5;
        gap = (r_main[3:2] == 0) ? 0 : r_main[6:4] * 10;
        probe = r_main[7];
        ds_late = (r_main[11:8] == 0) ? r_main[18:12] : 0;
        // where the reader goes: mostly on up, over the 4 KB boundaries too
        case (r[3:0])
          0: stream = stream + 4 * (2 + r[6:4]);           // skip
          1: stream = stream - 4 * r[6:4];                  // back, or again
          2: stream = area + 32'h2000 + {19'b0, r[16:6], 2'b0};   // elsewhere
          default: stream = stream + 4;
        endcase
        if (stream < area + 32'h1000 || stream > area + 32'h5f00) stream = area + 32'h3000;
        off = stream;
        if (r[27:20] < 150) rd_s(off, (r[31:28] == 0) ? 4'b1100 : (r[31:28] == 1) ? 4'b0001 : 4'hf);
        else if (r[27:20] < 180) wr(off + {26'b0, r[31:28], 2'b0} - 16, (r[19:17] == 0) ? (r[31:28] | 4'h1) : 4'hf);
        else if (r[27:20] < 188) wr(off + 32'h2000, 4'hf);
        else if (r[27:20] < 200) rd_window((r[29:28] == 0) ? 32'h2000 + {r[19:17], 2'b0} :
                                           (r[29:28] == 1) ? 32'h6004 : (r[29:28] == 2) ? 32'h8008 : 32'ha00c,
                                           (r[31:30] == 0) ? 4'b1100 : (r[31:30] == 1) ? 4'b0010 : 4'hf);
        else if (r[27:20] < 204) rd_arm(32'h100);
        else if (r[27:20] < 206) wr_arm(32'h200);
        else if (r[27:20] < 208) reg_read(32'h0);
        else if (r[27:20] < 210) reg_write(32'h34, 32'h0);
        else if (r[27:20] < 212) reg_write(32'h108, 32'h00010001);
        else if (r[27:20] < 214) reg_write(32'h10c, 32'h00010001);
        else if (r[27:20] < 222) abandoned(bus_addr(off), 1, 25 + r[19:12]);
        else if (r[27:20] < 224) wr_abandoned(off, 30 + r[19:12]);
        else if (r[27:20] < 225) #17000;                    // the line grows old
        else if (r[27:20] < 227) #(15000 + r[19:12] * 5);   // about old enough
        else rd(off);
        if (i % 700 == 699) begin
          storm_resets = 0; storm_hold = 0;
          #20000 hold = 0; hold_aw = 0; hold_w = 0; hold_b = 0; aresetn = 1;
          settle(phase_name);
          zorro_reset;
          storm_resets = 1; storm_hold = 1;
        end
      end
      storm_off;
      r_rand = 0; probe = 0;
      settle(phase_name);
      if (n_hit - h0 < count / 8 || n_own - o0 < count / 8)
        fail($sformatf("read storm: %0d answers from the line and %0d from DDR", n_hit - h0, n_own - o0));
      $display("INFO %sread storm: %0d operations, %0d reads answered from the line, %0d from DDR, %0d early writes, %0d events",
               board, count, n_hit - h0, n_own - o0, n_early - e0, ev_n);
    end
  endtask

  // -- cache line fills -------------------------------------------------------------------
  // What a 68040 or 68060 does: the four longwords of a 16-byte line, from
  // any of them on, wrapping inside the line. After the first read the line
  // answers going up; where the fill wraps it goes back, so that read is a
  // DDR read again and starts a new line.
  // On the safe and the fast path, and with early writes on.
  integer n_fill_modes = 3;
  task line_fills;
    integer mode, start, rep, k, j;
    reg [31:0] a, bits;
    begin
      for (mode = 0; mode < n_fill_modes; mode = mode + 1) begin
        bits = AHEAD | (mode == 0 ? FAST : mode == 1 ? SAFE : FAST | EARLY);
        phase_name = $sformatf("cache line fills, slv_reg6 %0h", bits);
        set_path(bits);
        for (start = 0; start < 4; start = start + 1)
          for (rep = 0; rep < 4; rep = rep + 1) begin
            a = next_line(0) + rep * 16;
            arm_lines(a);
            if (rep[0]) begin react = 0; gap = 0; end
            probe = rep[1];
            for (k = 0; k < 4; k = k + 1) begin
              j = (start + k) % 4;
              rd_from(a + j * 4, k != 0 && j != 0, $sformatf("line fill from longword %0d", start));
              arm_write(a + j * 4);
            end
            react = 10; gap = 40; probe = 0;
          end
      end
    end
  endtask

  // -- the two boards together ------------------------------------------------------------
  integer n_others = 0;
  // a cycle for an address of neither board: the card stays off the bus and
  // nothing is read (a write nobody drove fails at the DDR port)
  task other_card(input [31:0] a, input rd);
    integer t, ars0;
    reg [31:0] v;
    begin
      v = uniq(0);
      settle(phase_name);
      ars0 = all_ars;
      address_phase(a, rd);
      if (!rd) ev_n = ev_n - 1;                  // not a write to the card
      #30 za_oe = 0; zd_oe = 0;
      if (!rd) begin za = {v[15:0], 7'b0}; zd = v[31:16]; za_oe = 1; zd_oe = 1; end
      #10 doe = 1; t_doe = $realtime;
      #5 nuds = 0; nlds = 0; nds1 = 0; nds0 = 0;
      for (t = 0; t < 80; t = t + 1) begin
        #10;
        if (dtack || dut.dtack) begin fail($sformatf("%s: DTACK for %h, another card's", phase_name, a)); t = 80; end
        else if (datadir) begin fail($sformatf("%s: data driven for %h, another card's", phase_name, a)); t = 80; end
      end
      end_cycle;
      pause(100);
      settle(phase_name);
      if (all_ars != ars0) fail($sformatf("%s: a DDR read for %h, another card's", phase_name, a));
      n_others = n_others + 1;
    end
  endtask

  // A line of one board and an address of the other that differs only above
  // the offset: the longword kept ready, one further up and the same one. On
  // the fast path, without and with early writes.
  integer n_alias_modes = 2;
  task two_boards_no_alias;
    integer mode, side, n, i;
    reg [31:0] a, o, bits;
    begin
      for (mode = 0; mode < n_alias_modes; mode = mode + 1) begin
        bits = AHEAD | FAST | (mode[0] ? EARLY : 32'h0);
        phase_name = $sformatf("lines of the two boards, Fast RAM at %h, slv_reg6 %0h", fram_base, bits);
        set_path(bits);
        for (side = 0; side < 2; side = side + 1)
          for (n = 0; n < 3; n = n + 1)
            for (i = 0; i < 4; i = i + 1) begin
              a = (next_line(0) & ~FRAM) | (side ? FRAM : 32'h0);
              o = a ^ FRAM;
              arm_lines(a); arm_lines(o);
              probe = i[0];
              rd_from(a, 0, "first of the line");
              if (i[1]) rd_from(a + 4, 1, "on up the line");
              #2000;                             // the whole line lands
              arm_lines(a); arm_lines(o);
              case (n)
                0: rd_from(o + (i[1] ? 8 : 4), 0, "the longword kept ready, on the other board");
                1: rd_from(o + 20, 0, "further up, on the other board");
                default: rd_from(o, 0, "the same offset on the other board");
              endcase
              rd_from(a + 32, 0, "after the other board's read");
              probe = 0;
            end
      end
    end
  endtask

  // the safe and the fast path, without and with early writes
  integer n_modes = 4;

  // reads and writes that go from board to board
  task two_boards_alternate;
    integer mode, i, j, s;
    reg [31:0] a, b, c, d, bits;
    for (mode = 0; mode < n_modes; mode = mode + 1) begin
      bits = AHEAD | (mode[0] ? SAFE : FAST) | (mode[1] ? EARLY : 32'h0);
      phase_name = $sformatf("alternating boards, slv_reg6 %0h", bits);
      set_path(bits);
      a = next_line(0) & ~FRAM;
      b = a | FRAM;                              // the same offset on Fast RAM
      arm_lines(a); arm_lines(b);
      // one read each: one line for the two boards, so every read is its own
      for (j = 0; j < 16; j = j + 1) begin
        rd_from(a + j * 4, 0, "main between Fast RAM reads");
        rd_from(b + j * 4, 0, "Fast RAM between main reads");
      end
      // two each
      for (j = 0; j < 16; j = j + 2) begin
        rd(a + j * 4); rd(a + j * 4 + 4);
        arm_lines(a);
        rd(b + j * 4); rd(b + j * 4 + 4);
        arm_lines(b);
      end
      // a write to one board retires the line of the other
      for (s = 1; s < 16; s = s + 1) begin
        c = next_line(0) & ~FRAM;
        d = c | FRAM;
        arm_lines(c); arm_lines(d);
        rd_from(c, 0, "first of the main line");
        wr(d + 4, s);
        rd_from(c + 4, 0, "main line after a Fast RAM write");
        #2000;
        wr(d + 12, s);
        rd_from(c + 12, 0, "main line after a Fast RAM write, further up");
        rd_from(d, 0, "first of the Fast RAM line");
        wr(c + 4, s);
        rd_from(d + 4, 0, "Fast RAM line after a main write");
        rd(c + 4);
        rd(d + 12);
      end
      // writes back to back, a board each, then with AXI holding them up
      react = 0; gap = 0;
      for (i = 0; i < 64; i = i + 1) begin
        wr(a + i * 4, (i % 5 == 4) ? 4'h3 : 4'hf);
        wr(b + i * 4, (i % 7 == 6) ? 4'h8 : 4'hf);
      end
      react = 10; gap = 40;
      settle(phase_name);
      for (i = 0; i < 6; i = i + 1) begin
        hold = (i % 3 == 0); hold_aw = (i % 3 == 1); hold_w = (i % 3 == 2);
        c = i[0] ? b : a;
        fork
          begin                                  // on the safe path the first one waits too
            wr(c + 32'h400 + i * 4, 4'hf);
            wr((c ^ FRAM) + 32'h400 + i * 4, 4'hf);
          end
          begin #600; hold = 0; hold_aw = 0; hold_w = 0; end
        join
        rd(c + 32'h400 + i * 4);
        rd((c ^ FRAM) + 32'h400 + i * 4);
        settle(phase_name);
      end
      // copies, both ways
      for (i = 0; i < 2; i = i + 1) begin
        c = i[0] ? b : a;
        d = (c ^ FRAM) + 32'h2000;
        arm_lines(c);
        for (j = 0; j < 20; j = j + 1) begin
          rd(c + j * 4);
          wr_value(d + j * 4, swapped(pins), 4'hf);
        end
        for (j = 0; j < 20; j = j + 1) rd(d + j * 4);
        settle(phase_name);
      end
    end
  endtask

  // The first and last longword of the Fast RAM window, the last ones of the
  // main window below it, and the addresses just outside both.
  integer n_elsewhere = 12;                      // six addresses, read and written
  task window_ends;
    integer mode, i, j, s;
    reg [31:0] bits;
    reg [31:0] ends [0:2];
    reg [31:0] elsewhere [0:5];
    for (mode = 0; mode < n_modes; mode = mode + 1) begin
      bits = AHEAD | (mode[0] ? SAFE : FAST) | (mode[1] ? EARLY : 32'h0);
      phase_name = $sformatf("ends of the windows, Fast RAM at %h, slv_reg6 %0h", fram_base, bits);
      set_path(bits);
      ends[0] = FRAM;                            // first of Fast RAM
      ends[1] = FRAM | (FRAM_SIZE - 4);          // its last
      ends[2] = MAIN_SIZE - 4;                   // the last of the main board
      for (i = 0; i < 3; i = i + 1) begin
        for (s = 1; s < 16; s = s + 3) begin
          wr(ends[i], s);
          rd(ends[i]);
        end
        wr(ends[i], 4'hf);
        rd(ends[i]);
      end
      // lines that run up to an end of a window
      arm_lines(FRAM | (FRAM_SIZE - 128));
      for (j = 16; j > 1; j = j - 1) rd(FRAM | (FRAM_SIZE - 4 * j));
      rd_from(FRAM | (FRAM_SIZE - 4), 1, "the last longword, from the line");
      rd_from(FRAM | (FRAM_SIZE - 4), 0, "the last longword again");
      elsewhere[0] = fram_base + FRAM_SIZE;
      elsewhere[1] = fram_base + FRAM_SIZE + 4;
      elsewhere[2] = BOARD - 4;
      elsewhere[3] = 32'h08000000;
      elsewhere[4] = fram_base - 4;              // these two are the main board's
      elsewhere[5] = BOARD + MAIN_SIZE;          // and Fast RAM's when they touch
      for (i = 0; i < n_elsewhere; i = i + 1)
        if (i % 6 < 4 || fram_base != BOARD + MAIN_SIZE) other_card(elsewhere[i % 6], i >= 6);
      // the line's next longword is past the window
      rd(FRAM | (FRAM_SIZE - 8));
      rd(FRAM | (FRAM_SIZE - 4));
      other_card(fram_base + FRAM_SIZE, 1);
      // main's last longwords, then Fast RAM's first: next to each other on
      // the bus when Fast RAM sits above, far apart in DDR
      arm_lines(MAIN_SIZE - 128);
      arm_lines(FRAM);
      for (j = 4; j > 0; j = j - 1) rd(MAIN_SIZE - 4 * j);
      rd_from(FRAM, 0, "first of Fast RAM after the last of main");
      rd_from(FRAM | 32'h4, 1, "on up in Fast RAM");
      rd_from(MAIN_SIZE - 4, 0, "last of main after Fast RAM");
      rd_from(FRAM | 32'h8, 0, "Fast RAM after main");
      settle(phase_name);
    end
  endtask

  // Fast RAM as a program uses it: line fills for the code, going on, looping
  // and jumping, single writes (into the line just fetched too), byte and word
  // accesses, a little traffic of the main board, and everything that happens
  // to the card at random.
  integer n_fills [0:3];
  task program_storm(input integer count);
    integer i, k, start, h0, o0;
    reg [31:0] r, line, data;
    reg [3:0] s;
    begin
      phase_name = "program traffic";
      h0 = n_hit; o0 = n_own;
      for (k = 0; k < 4; k = k + 1) n_fills[k] = 0;
      set_path(AHEAD | EARLY | FAST);
      path_toggle = AHEAD | EARLY | FAST;
      r_rand = 1;
      storm_arm = 1; storm_int = 1; storm_paths = 1; storm_resets = 1; storm_hold = 1;
      line = FRAM | (MEM + 32'h1000);
      for (i = 0; i < count; i = i + 1) begin
        r_main = xs(r_main);
        r = r_main;
        r_main = xs(r_main);
        react = r_main[1:0] * 5;
        gap = (r_main[3:2] == 0) ? r_main[6:4] * 10 : 0;
        probe = r_main[7];
        ds_late = (r_main[11:8] == 0) ? r_main[18:12] : 0;
        stream = line;
        data = FRAM | (MEM + 32'h4000 + {20'b0, r[11:2], 2'b0});
        s = r_main[22:19] == 0 ? 4'b1100 : r_main[22:19];
        if (r[31:24] < 144) begin
          start = r[13:12];
          n_fills[start] = n_fills[start] + 1;
          for (k = 0; k < 4; k = k + 1) begin
            rd(line + ((start + k) % 4) * 4);
            // another bus master, or the next instruction's write
            if (r_main[27:23] == 0 && k == r_main[29:28]) wr(line + {28'b0, r_main[31:30], 2'b0}, 4'hf);
          end
          // on to the next line, the same one again, or a jump
          if (r[23:22] == 3) line = FRAM | (MEM + 32'h1000 + {20'b0, r[21:14], 4'b0});
          else if (r[23:22] != 0) line = line + 16;
          if (line >= (FRAM | (MEM + 32'h3f00))) line = FRAM | (MEM + 32'h1000);
        end
        else if (r[31:24] < 170) wr(data, 4'hf);
        else if (r[31:24] < 186) wr(data, s);
        else if (r[31:24] < 192) wr(line + {28'b0, r[13:12], 2'b0}, s);
        else if (r[31:24] < 216) rd_s(data, r[12] ? (r[13] ? 4'b1100 : 4'b0011) :
                                             (r[13] ? (r[14] ? 4'b1000 : 4'b0100) : (r[14] ? 4'b0010 : 4'b0001)));
        else if (r[31:24] < 228) rd(data);
        else if (r[31:24] < 236) rd_s(data ^ FRAM, 4'hf);
        else if (r[31:24] < 244) wr(data ^ FRAM, s);
        else if (r[31:24] < 248) abandoned(bus_addr(line), 1, 25 + r[19:12]);
        else if (r[31:24] < 250) reg_write(32'h108, 32'h00010001);
        else if (r[31:24] < 252) reg_read(32'h0);
        else rd_window(32'h2000 + {r[19:17], 2'b0}, 4'hf);
        if (i % 500 == 499) begin
          storm_resets = 0; storm_hold = 0;
          #20000 hold = 0; hold_aw = 0; hold_w = 0; hold_b = 0; aresetn = 1;
          settle(phase_name);
          zorro_reset;
          storm_resets = 1; storm_hold = 1;
        end
      end
      storm_off;
      r_rand = 0; probe = 0;
      settle(phase_name);
      if (n_hit - h0 < count / 2 || n_own - o0 < count / 4)
        fail($sformatf("program traffic: %0d answers from the line and %0d from DDR", n_hit - h0, n_own - o0));
      for (k = 0; k < 4; k = k + 1)
        if (n_fills[k] < count / 16)
          fail($sformatf("program traffic: %0d line fills from longword %0d", n_fills[k], k));
      if (errors == 0)
        $display("RESULT PASS z3 Fast RAM program traffic: %0d operations, line fills from each longword %0d/%0d/%0d/%0d, %0d reads answered from the line, %0d from DDR",
                 count, n_fills[0], n_fills[1], n_fills[2], n_fills[3], n_hit - h0, n_own - o0);
    end
  endtask

  // -- one case each for DTACK at the pins and the lines ---------------------------------

  task case_passed(input integer before_, input string line);
    begin
      if (errors == before_) $display("RESULT PASS %s", line);
    end
  endtask

  // the next cycle: DOE at `at` ns after /FCS, at a random phase, its data known
  reg [31:0] r_pin = 32'h9d2c5680;
  task shot(input integer at, input integer mode, input [31:0] want);
    begin
      r_pin = xs(r_pin);
      phase = r_pin[15:8] % 10;
      doe_at = at; pin_mode = mode; pin_want = want;
      react = 100; hold_check = 1;               // the master outlasts DTACK
    end
  endtask
  task shot_done;
    begin
      doe_at = 40; pin_mode = P_ANY;
      react = 10; hold_check = 0;
    end
  endtask
  task expect_edges(input integer want_edges, input string what);
    begin
      if (dtack_edges != want_edges)
        fail($sformatf("%s, %s: the dtack register rose %0d edges after /FCS, want %0d", phase_name, what,
                       dtack_edges, want_edges));
    end
  endtask

  // DOE from 10 to 100 ns after /FCS, for every kind of answer
  task pin_times(input [31:0] bits);
    integer d, rep, reads, held, writes, holds, before_, ars0;
    reg [31:0] a, off;
    begin
      before_ = errors;
      reads = n_pin_reads; held = n_pin_held; writes = n_pin_writes; holds = n_holds;
      set_path(bits);
      for (d = 10; d <= 100; d = d + 5)
        for (rep = 0; rep < 4; rep = rep + 1) begin
          phase_name = $sformatf("DTACK at the pins, DOE %0d ns", d);
          a = next_line(0);
          arm_lines(a);
          shot(d, P_WANT, swapped(ddr_rd(phys(a))));
          rd_from(a, 0, "a miss");
          shot_done;
          #400;                                  // the whole line lands
          shot(d, P_WANT, swapped(ddr_rd(phys(a + 4))));
          rd_from(a + 4, 1, "the longword kept ready");
          expect_edges(3, "the longword kept ready");
          shot(d, P_WANT, swapped(ddr_rd(phys(a + 12))));
          rd_from(a + 12, 1, "further up the line");
          expect_edges(5, "further up the line");
          shot_done;

          set_path(bits & ~AHEAD);
          shot(d, P_WANT, swapped(ddr_rd(phys(a + 16))));
          rd_from(a + 16, 0, "read-ahead off");
          shot_done;
          set_path(bits);

          off = 32'h6000 + rep * 4;
          shot(d, P_WANT, swapped(mem((`BOOT_ROM_ADDRESS - 32'h6000) + off)));
          rd_window(off, 4'hf);

          // below the last receive read it misses; the next longword is in the line
          off = 32'h2000 + rep * 4;
          ars0 = all_ars;
          shot(d, P_WANT, swapped(mem((`RX_BACKLOG_ADDRESS - 32'h2000) + off + 32'h1800)));
          rd_window(off, 4'hf);
          if (all_ars != ars0 + 1) fail({phase_name, ": the receive window read did not miss"});
          off = off + 4;
          shot(d, P_WANT, swapped(mem((`RX_BACKLOG_ADDRESS - 32'h2000) + off + 32'h1800)));
          rd_window(off, 4'hf);
          if (all_ars != ars0 + 1) fail({phase_name, ": the receive window read did not hit"});

          shot(d, P_WANT, 32'h5a390200);         // the SDK magic and version
          reg_read(32'h100);
          shot(d, P_ARM, 0);
          rd_arm(32'h0100);

          // an early write: the register is set before DOE or after it, and
          // the pin must follow whichever comes last
          shot(d, P_ANY, 0);
          ds_late = 100 - d;                     // strobes at 105 ns
          wr(a + 32, 4'hf);
          expect_kind(K_EARLY, "DOE sweep");
          ds_late = 0;
          shot_done;
          settle(phase_name);
        end
      reads = n_pin_reads - reads; held = n_pin_held - held; writes = n_pin_writes - writes;
      holds = n_holds - holds;
      if (held < reads / 8)
        fail($sformatf("DTACK at the pins: only %0d of %0d reads had their register set before DOE", held, reads));
      case_passed(before_, $sformatf(
        "z3 %sDTACK at the pins: %0d reads (%0d with the register set before DOE) and %0d writes with DOE 10..100 ns after /FCS, read data driven %0.1f ns or more before DTACK",
        board, reads, held, writes, pin_lead));
      case_passed(before_, $sformatf(
        "z3 %sDTACK stays at the pin for %0d cycles with DOE 10..100 ns after /FCS: %0.1f ns or more", board, holds,
        pin_hold));
    end
  endtask

  // an early write to card memory retires the Ethernet receive line
  task rx_after_early_write(input [31:0] bits);
    integer i, ars0, before_;
    reg early;
    reg [31:0] a0, a1, want;
    begin
      before_ = errors;
      phase_name = $sformatf("receive line and early writes, slv_reg6 %0h", bits);
      set_path(bits);
      a0 = (`RX_BACKLOG_ADDRESS - 32'h2000) + 32'h2100 + 32'h1800;
      a1 = a0 + 4;
      for (i = 0; i < 16; i = i + 1) begin
        early = i[0];                            // without a write: the line answers
        ovr_a = 0;
        rd_window(32'h2000, 4'hf);               // below the last read: a new line
        rd_window(32'h2100, 4'hf);
        if (early) begin
          wr(area + 32'he00 + i * 4, 4'hf);
          expect_kind(K_EARLY, "before the receive read");
          settle(phase_name);
        end
        ovr_a = a1; ovr_d = uniq(0);             // the next word, the slot as it was
        ars0 = all_ars;
        in_read = 1;
        bus(BOARD + 32'h2104, 1, 0, 4'hf);
        in_read = 0;
        event_now;
        want = swapped(early ? ovr_d : mem(a1));
        if (pins !== want || all_ars - ars0 != early)
          fail($sformatf("%s: receive word after %s early write: %h with %0d DDR reads, want %h with %0d",
                         phase_name, early ? "an" : "no", pins, all_ars - ars0, want, early));
      end
      ovr_a = 0;
      rd_window(32'h2000, 4'hf);
      case_passed(before_, $sformatf("z3 %san early write retires the receive line, slv_reg6 %0h", board, bits));
    end
  endtask

  // The interrupt line changing, or the read-ahead being turned off, around the
  // edge on which the line answers: from that edge on the answer comes from
  // DDR. The card takes the longword kept ready on the second edge after /FCS
  // falls and one further up the line on the fourth; the change acts on the
  // second edge after the bench's write.
  task retire_on_hit(input [31:0] bits);
    integer what, further, rel, n, p, e_want, h, at, ars0, before_, races;
    reg [31:0] target, old_v, new_v;
    begin
      before_ = errors;
      races = 0;
      set_path(bits);
      for (what = 0; what < 2; what = what + 1)
        for (further = 0; further < 2; further = further + 1)
          for (rel = -3; rel <= 3; rel = rel + 1)
            for (n = 0; n < 4; n = n + 1) begin
              phase_name = $sformatf("%s %0d edges from a hit %s, slv_reg6 %0h",
                                     what ? "read-ahead off" : "an interrupt change", rel,
                                     further ? "further up" : "on the longword kept ready", bits);
              target = next_line(0);
              arm_lines(target);
              rd_from(target, 0, "first of the line");
              #2000;                             // the whole line lands
              target = target + (further ? 12 : 4);
              old_v = ddr_rd(phys(target));
              arm_write(target);                 // the line now holds old data
              new_v = ddr_rd(phys(target));
              @(negedge clk);
              p = (phase + 3) % 10;              // as address_phase will set it,
              e_want = edges + 1 + (p >= 5 ? 4 : 3);   // and the edges before its /FCS
              h = further ? 4 : 2;
              at = e_want + h + rel - 2;         // the write that acts h + rel edges on
              fork
                rd(target);
                begin
                  while (edges < at) @(negedge clk);
                  if (what == 0) begin
                    int_level = !int_level;
                    dut.slv_reg5 = {30'b0, 1'b1, int_level};
                  end else begin
                    event_now;
                    dut.slv_reg6 = (bits & ~AHEAD) | ready;
                  end
                end
              join
              if (e_fcs != e_want) fail($sformatf("%s: /FCS after edge %0d, aimed at %0d", phase_name, e_fcs, e_want));
              if (rel <= 0) begin
                if (last_hit || swapped(pins) !== new_v)
                  fail($sformatf("%s: answered %h %s, DDR holds %h", phase_name, swapped(pins),
                                 last_hit ? "from the line" : "from DDR", new_v));
              end else begin
                // the answer was given before the change: it shows the edge
                // the sweep passed over is the one that takes it
                if (!last_hit || swapped(pins) !== old_v)
                  fail($sformatf("%s: the line should still have answered", phase_name));
                expect_edges(h + 1, "a hit before the change");
              end
              races = races + 1;
              set_path(bits);
              repeat (4) @(posedge clk);
            end
      case_passed(before_, $sformatf(
        "z3 %sretire beats a hit on the same edge: %0d reads with an interrupt change or read-ahead off 3 edges before to 3 after it, slv_reg6 %0h",
        board, races, bits));
    end
  endtask

  // -- the two limits --------------------------------------------------------------------

  integer aw_edge = 0;                           // the edge that last raised AWVALID
  always @(posedge awvalid) aw_edge = edges;

  // a longword write with fixed timing: an Amiga reset may take its DTACK
  task blind_write(input [31:0] off);
    reg [31:0] v;
    begin
      v = uniq(0);
      exp_addr[sent % LOG] = phys(off); exp_data[sent % LOG] = swapped(v); exp_strb[sent % LOG] = 4'hf;
      sent = sent + 1;
      address_phase(bus_addr(off), 0);
      #30 za_oe = 0; zd_oe = 0;
      za = {v[15:0], 7'b0}; zd = v[31:16]; za_oe = 1; zd_oe = 1;
      #10 doe = 1; t_doe = $realtime;
      #5 strobes_on = 1; nuds = 0; nlds = 0; nds1 = 0; nds0 = 0;
      #150 end_cycle;
      pause(gap);
    end
  endtask

  // An Amiga reset at every edge from the early DTACK to past the post of the
  // write. how: 0 nothing else, 1 a fabric reset holds the post back, 2 AXI
  // does not take the posted write until after the reset. The write is taken
  // whole by the reset if that acts before the edge that posts it, and reaches
  // DDR once otherwise.
  task reset_after_dtack(input [31:0] bits);
    integer how, p, k, last, post, e_want, at, before_, posted, taken, i, e_write;
    reg [31:0] off;
    begin
      before_ = errors;
      posted = 0; taken = 0;
      set_path(bits);
      for (how = 0; how < 3; how = how + 1)
        for (p = 0; p < 10; p = p + 1) begin
          // without a reset: the edge after /FCS on which the write is posted
          phase_name = $sformatf("early write and Amiga reset, case %0d phase %0d, slv_reg6 %0h", how, p, bits);
          off = area + 32'hf00 + (p * 3 + how) * 4;
          post = 0;
          last = 0;
          for (k = 3; k <= (post == 0 ? 3 : last); k = k + 1) begin
            // k == 3 is the calibration, without the reset
            phase = (p + 7) % 10;                // address_phase adds 3
            @(negedge clk);
            e_want = edges + 1 + (p >= 5 ? 4 : 3);
            d_edge = 0;
            // z_reset reaches the state machine on the fifth edge after
            // /IORST falls
            at = e_want + k + 1 - 5;
            hold = (how == 2);
            fork
              blind_write(off);
              if (k > 3) begin
                while (edges < at) @(negedge clk);
                niorst = 0;
                #300 niorst = 1;
              end
              if (how == 1) begin
                while (edges < e_want + 3) @(negedge clk);
                aresetn = 0;
                while (edges < e_want + 20) @(negedge clk);
                aresetn = 1;
              end
            join
            if (e_fcs != e_want) fail($sformatf("%s: /FCS after edge %0d, aimed at %0d", phase_name, e_fcs, e_want));
            if (d_edge != e_fcs + 3) fail($sformatf("%s: no early DTACK (register at edge %0d after /FCS)", phase_name, d_edge - e_fcs));
            e_write = e_fcs;                     // configuring has cycles of its own
            #400;
            if (k > 3) configure;
            hold = 0;
            for (i = 0; i < 400 && w_count != sent; i = i + 1) @(posedge clk);
            repeat (40) @(posedge clk);
            if (k == 3) begin
              post = aw_edge - e_write;
              last = post + 3;                   // the reset acts up to two edges past it
              if (w_count != sent || post < 4 || (how == 1 && post < 20))
                fail($sformatf("%s: undisturbed write posted %0d edges after /FCS, %0d of %0d in DDR", phase_name, post, w_count, sent));
            end else begin
              // the reset acts on edge k + 1 after /FCS
              if (w_count == sent) posted = posted + 1;
              else if (w_count == sent - 1) begin taken = taken + 1; sent = w_count; end
              else begin
                fail($sformatf("%s: %0d writes in DDR, %0d driven", phase_name, w_count, sent));
                sent = w_count;
              end
              if ((aw_edge - e_write == post) != (k + 1 >= post))
                fail($sformatf("%s: reset on edge %0d, post edge %0d: the write was %s", phase_name, k + 1, post,
                               (aw_edge - e_write == post) ? "posted" : "taken"));
            end
            if (awvalid || wvalid || aw_got || w_got)
              fail($sformatf("%s: left behind: awvalid %b wvalid %b, half a write %b", phase_name, awvalid, wvalid, aw_got || w_got));
            // the card works afterwards
            wr(off + 32'h100, 4'hf);
            expect_kind(K_EARLY, "the write after the reset");
            rd(off + 32'h100);
            rd(off);
            settle(phase_name);
          end
        end
      if (posted == 0 || taken == 0)
        fail($sformatf("early write and Amiga reset: the sweep saw %0d posted and %0d taken", posted, taken));
      case_passed(before_, $sformatf(
        "z3 %sAmiga reset after an early DTACK: %0d resets, %0d writes posted once, %0d taken whole (the reset acted before the post edge)",
        board, posted + taken, posted, taken));
    end
  endtask

  // On the fastest level a write that finds the port busy at /FCS is a fast
  // write, with the fast path's strobe timing. The write ahead of it stalls and
  // is let go before and after the edge that reads the strobes.
  task busy_port(input [31:0] bits);
    integer s, dir, rel, ph, t0, tol, before_, n;
    reg bad;
    begin
      before_ = errors;
      set_path(bits);
      tol = -1; bad = 0; n = 0;
      for (s = 0; s <= 20; s = s + 1) begin
        t0 = wrong;
        measuring = 1;
        for (dir = 0; dir < 2; dir = dir + 1)
          for (rel = 35; rel <= 95; rel = rel + 5)
          for (ph = 0; ph < 10; ph = ph + 1) begin
            phase_name = $sformatf("busy port, pairs %0d ns apart, released %0d ns after /FCS, phase %0d, slv_reg6 %0h",
                                   s, rel, ph, bits);
            hold = 1;
            wr(area + 32'hf80, 4'hf);
            expect_kind(K_EARLY, "the write ahead");
            skew = dir ? -s : s;
            phase = (ph + 7) % 10;               // address_phase adds 3
            fork
              wr(area + 32'hf84 + (n % 8) * 4, 4'hf);
              begin @(negedge nfcs); #(rel) hold = 0; end
            join
            expect_kind(K_FAST, "the write behind a stalled one");
            skew = 0;
            settle(phase_name);
            n = n + 1;
          end
        measuring = 0;
        if (wrong == t0 && !bad) tol = s;
        if (wrong != t0 && !bad) begin
          $display("INFO busy port, strobe pairs %0d ns apart: %0d of %0d writes not whole", s, wrong - t0, 260);
          bad = 1;
        end
      end
      if (tol < CLK - 1)
        fail($sformatf("busy port: strobe pairs only %0d ns apart are written whole, want %0d", tol, CLK - 1));
      case_passed(before_, $sformatf(
        "z3 %swrite behind a busy port on the fastest level: fast path, strobe pairs up to %0d ns apart written whole (%0d writes)",
        board, tol, n));
    end
  endtask

  task finish_run;
    begin
      if (errors != 0) begin
        $display("RESULT FAIL z3 early write path and read-ahead: %0d error(s)", errors);
        $fatal(1, "bus speed test failed");
      end
    end
  endtask

  // every case of the early write path, in the board `area` is in
  task write_cases;
    integer sent0, early0;
    begin
      sent0 = sent; early0 = n_early;
      measure_skew;
      early_basics(EARLY | FAST);
      early_basics(EARLY | SAFE);
      early_basics(EARLY | FAST | AHEAD);
      early_stalls(EARLY | FAST);
      early_stalls(EARLY | SAFE);
      early_resets(EARLY | FAST);
      early_resets(EARLY | SAFE);
      early_abandoned(EARLY | FAST);
      early_abandoned(EARLY | SAFE);
      early_abandoned(FAST);
      early_abandoned(SAFE);
      path_changes;
      reset_after_dtack(EARLY | FAST);
      reset_after_dtack(AHEAD | EARLY | SAFE);
      busy_port(AHEAD | EARLY | FAST);
      write_storm(1500, 9, FAST | EARLY, 0, "write storm over all paths");
      write_storm(900, 19, EARLY, 0, "write storm, safe and early, pairs up to 19 ns apart");
      if (errors == 0)
        $display("RESULT PASS z3 %searly write path: %0d card writes, %0d early, strobe pairs up to %0d ns apart, strobes of %0d ns",
                 board, sent - sent0, n_early - early0, tolerance, shortest);
    end
  endtask

  // and every case of the read-ahead line
  task line_cases;
    integer reads0, hit0, own0, data0;
    begin
      reads0 = n_reads; hit0 = n_hit; own0 = n_own; data0 = n_data_first;
      set_path(AHEAD | FAST);
      int_level = 0;
      dut.slv_reg5 = 32'h2;                      // the ARM owns the interrupt line, low
      repeat (8) @(posedge clk);
      pin_times(AHEAD | FAST | EARLY);
      rx_after_early_write(EARLY | FAST);
      rx_after_early_write(AHEAD | EARLY | SAFE);
      retire_on_hit(AHEAD | FAST);
      retire_on_hit(AHEAD | FAST | EARLY);
      streams(AHEAD | FAST);
      streams(AHEAD | SAFE);
      streams(AHEAD | FAST | EARLY);
      line_fills;
      slow_beats(AHEAD | FAST);
      slow_beats(AHEAD | FAST | EARLY);
      retiring(AHEAD | FAST);
      retiring(AHEAD | SAFE | EARLY);
      expiry(AHEAD | FAST);
      boundaries(AHEAD | FAST);
      windows_between(AHEAD | FAST);
      written_back(AHEAD | FAST);
      written_back(AHEAD | SAFE);
      written_back(AHEAD | FAST | EARLY);
      resets_and_abandons(AHEAD | FAST);
      copies(AHEAD | FAST | EARLY);
      copies(AHEAD | SAFE | EARLY);
      read_storm(6000);
      if (n_data_first - data0 < (n_reads - reads0) / 4)
        fail($sformatf("only %0d of %0d reads had their data on the pins to check against DTACK",
                       n_data_first - data0, n_reads - reads0));
      if (errors == 0)
        $display("RESULT PASS z3 %sread-ahead line: %0d reads checked, %0d answered from the line, %0d from DDR, %0d with data timed against DTACK",
                 board, n_reads - reads0, n_hit - hit0, n_own - own0, n_data_first - data0);
    end
  endtask

  // configure both boards afresh, Fast RAM at base
  task both_boards(input [31:0] base);
    begin
      settle("before autoconfig");
      fram_base = base;
      ready = 1;
      ncfgin = 0;
      set_path(SAFE);
      zorro_reset;
    end
  endtask

  // The two boards together: Fast RAM above the main board, then below it,
  // which is the other order of the two addresses; then program traffic.
  task board_cases;
    integer errors0, sent0, reads0, others0;
    begin
      errors0 = errors; sent0 = sent; reads0 = n_reads; others0 = n_others;
      both_boards(32'h50000000);
      two_boards_alternate;
      two_boards_no_alias;
      window_ends;
      write_storm(900, 9, FAST | EARLY, 1, "write storm alternating boards");
      both_boards(32'h30000000);
      two_boards_alternate;
      two_boards_no_alias;
      window_ends;
      case_passed(errors0, $sformatf(
        "z3 both boards: %0d writes and %0d reads, alternating, lines of one never answering the other, the first and last longwords, %0d cycles of other cards left alone",
        sent - sent0, n_reads - reads0, n_others - others0));
      both_boards(32'h50000000);
      program_storm(3000);
    end
  endtask

  integer i, r;
  string only;
  // +BOARDS has a block of its own: a body inside an if is one function in the
  // model, and this one is too big to compile that way
  reg run_boards = 0;
  initial begin
    wait (run_boards);
    area = FRAM | MEM;
    board = "Fast RAM ";
    board_cases;
    finish_run;
    $finish;
  end
  initial begin
    i = 0;
    for (r = 0; r < 5; r = r + 1) begin : init_region
      integer k;
      for (k = 0; k < region_words(r); k = k + 1) begin
        cur[i] = mem(region_base(r) + 4 * k); born[i] = 0; h_n[i] = 0;
        i = i + 1;
      end
    end
    dut.slv_reg0 = 0;
    dut.slv_reg1 = 0;
    dut.slv_reg4 = 3;
    dut.slv_reg5 = 0;
    dut.slv_reg6 = SAFE;
    repeat (20) @(posedge clk);
    configure;

    if ($value$plusargs("ONLY=%s", only)) begin
      set_path(AHEAD | FAST);
      dut.slv_reg5 = 32'h2;
      repeat (8) @(posedge clk);
      case (only)
        "pins": pin_times(AHEAD | FAST | EARLY);
        "rxwrite": rx_after_early_write(EARLY | FAST);
        "retire": retire_on_hit(AHEAD | FAST);
        "reset": reset_after_dtack(EARLY | FAST);
        "busy": busy_port(AHEAD | EARLY | FAST);
        default: fail({"no case named ", only});
      endcase
      finish_run;
      $finish;
    end

    if ($test$plusargs("BOARDS")) begin
      run_boards = 1;
      forever @(posedge clk);                    // the other block finishes the run
    end
    if ($test$plusargs("FRAM")) begin
      both_boards(32'h50000000);
      area = FRAM | MEM;
      board = "Fast RAM ";
    end
    write_cases;
    line_cases;
    finish_run;
    $finish;
  end

  initial begin #2000000000 $display("RESULT FAIL timeout"); $fatal(1, "timeout"); end
endmodule
