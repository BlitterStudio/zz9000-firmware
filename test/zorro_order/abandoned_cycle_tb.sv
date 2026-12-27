`timescale 1ns/1ps
/*
 * Zorro III cycles the master abandons (/FCS rises before DTACK), through
 * production MNTZorro. Whatever the card was doing, the next cycle on the bus
 * must not see it:
 *   - another card's cycle gets no DTACK, no bus drivers, and none of its
 *     address, data or strobes reach DDR, the ARM or a register;
 *   - a cycle for this card gets its own answer.
 * Every kind of access is abandoned while the thing it waits for is held
 * back, which is released during the next cycle, and again with nothing held
 * back, over a sweep of abandon times. An access that was already issued may
 * still complete at its own address, with its own data unless it was issued
 * in the last clock before the FSM sees /FCS high (see mntzorro.v); the data
 * is checked for abandon times past that.
 */
module abandoned_cycle_tb;
  localparam [31:0] BOARD = 32'h48000000, OTHER = 32'h10030000;
  localparam [31:0] LOST = 32'h30000, OWN = 32'h51230;   // card memory offsets
  localparam [31:0] MAGIC = 32'h5a390200;

  // what is abandoned
  localparam integer K_AXI_RD = 0, K_RXPF_RD = 1, K_ARM_RD = 2, K_AXI_WR = 3,
    K_ARM_WR = 4, K_WR_NODS = 5, K_REGWR_NODS = 6, K_WR_FULL = 7,
    K_RD_DRAIN = 8, K_ARM_RD_DRAIN = 9, K_ARM_WR_DRAIN = 10, K_ARM_WR_NODS = 11,
    K_REG_RD = 12, K_REGWR = 13, KINDS = 14;
  localparam [31:0] LOST_DATA = 32'hdeadbeef;
  localparam integer SETTLED = 60;   // ns: anything not held back is issued by then
  // what follows it
  localparam integer F_OTHER_RD = 0, F_OTHER_WR = 1, F_AXI_RD = 2, F_AXI_WR = 3,
    F_REG_RD = 4, F_ARM_RD = 5, F_RXPF_RD = 6, FOLLOWS = 7;

  reg clk = 0;
  always #5 clk = ~clk;

  reg [22:0] za = 0; reg za_oe = 0;
  reg [15:0] zd = 0; reg zd_oe = 0;
  wire [22:0] zaddr = za_oe ? za : 23'bz;
  wire [15:0] zdata = zd_oe ? zd : 16'bz;
  reg zread = 1, nfcs = 1, doe = 0, nds = 1, niorst = 1, ncfgin = 1;
  wire dtack, datadir, addrdir;

  wire [31:0] araddr, awaddr, wdata;
  wire [3:0] arlen, wstrb;
  wire arvalid, awvalid, wvalid, bready;
  reg hold = 0;                 // stall the m00 address and data channels
  reg hold_b = 0;               // withhold the write responses
  reg [31:0] rdata = 0;
  reg rvalid = 0, rlast = 0, bvalid = 0;

  MNTZorro_v0_1_S00_AXI dut (
    .ZORRO_ADDR(zaddr), .ZORRO_DATA(zdata), .ZORRO_NBGN(1'b1), .ZORRO_READ(zread),
    .ZORRO_NUDS(nds), .ZORRO_NLDS(nds), .ZORRO_NDS1(nds), .ZORRO_NDS0(nds),
    .ZORRO_NCCS(1'b1), .ZORRO_NFCS(nfcs), .ZORRO_DOE(doe),
    .ZORRO_NIORST(niorst), .ZORRO_NCFGIN(ncfgin), .ZORRO_E7M(1'b0),
    .ZORRO_C28D(1'b0), .ZORRO_NDTACK(dtack),
    .ZORRO_DATADIR(datadir), .ZORRO_ADDRDIR(addrdir),
    .m00_axi_aclk(clk), .m00_axi_aresetn(1'b1),
    .m00_axi_awready(!hold), .m00_axi_awvalid(awvalid), .m00_axi_awaddr(awaddr),
    .m00_axi_wready(!hold), .m00_axi_wvalid(wvalid), .m00_axi_wdata(wdata), .m00_axi_wstrb(wstrb),
    .m00_axi_bresp(2'b00), .m00_axi_bvalid(bvalid), .m00_axi_bready(bready),
    .m00_axi_arready(!hold), .m00_axi_araddr(araddr), .m00_axi_arlen(arlen), .m00_axi_arvalid(arvalid),
    .m00_axi_rdata(rdata), .m00_axi_rresp(2'b00), .m00_axi_rlast(rlast), .m00_axi_rvalid(rvalid),
    .m01_axi_aclk(clk), .m01_axi_aresetn(1'b1), .m01_axi_awready(1'b1),
    .m01_axi_wready(1'b1), .m01_axi_bresp(2'b00), .m01_axi_bvalid(1'b0),
    .video_control_vblank_in(2'b00), .source_sync_diagnostic(64'd0),
    .S_AXI_ACLK(clk), .S_AXI_ARESETN(1'b1), .S_AXI_AWADDR(0), .S_AXI_AWPROT(3'b0),
    .S_AXI_AWVALID(1'b0), .S_AXI_WDATA(0), .S_AXI_WSTRB(0), .S_AXI_WVALID(1'b0),
    .S_AXI_BREADY(1'b1), .S_AXI_ARADDR(0), .S_AXI_ARPROT(3'b0),
    .S_AXI_ARVALID(1'b0), .S_AXI_RREADY(1'b1)
  );

  integer errors = 0, cases = 0, kind = 0, follow = 0, when_ns = 0, held = 0;
  task fail(input string what);
    begin
      errors = errors + 1;
      if (errors <= 40)
        $display("FAIL kind %0d follow %0d abandon %0d ns held %0d: %s", kind, follow, when_ns, held, what);
    end
  endtask

  function [31:0] mem(input [31:0] a);
    mem = ((a & 32'hfffffffc) * 32'h9e3779b1) ^ 32'h5a5a1234;
  endfunction
  function [31:0] swapped(input [31:0] r);
    swapped = {r[7:0], r[15:8], r[23:16], r[31:24]};
  endfunction
  function [31:0] rx_addr(input [31:0] off);      // slot 3 of the receive window
    rx_addr = `RX_BACKLOG_ADDRESS + (off - 32'h2000) + (32'd3 << 11);
  endfunction

  // -- m00 read slave -----------------------------------------------------------
  reg r_busy = 0; reg [31:0] r_base = 0; integer r_len = 0, r_beat = 0, r_wait = 0;
  always @(posedge clk) begin
    rvalid <= 0; rlast <= 0;
    if (arvalid && !hold && !r_busy) begin
      if (araddr != `ARM_MEMORY_START + LOST && araddr != `ARM_MEMORY_START + OWN &&
          araddr != `ARM_MEMORY_START + OWN + 32'h100 &&
          !(araddr >= rx_addr(32'h2000) && araddr < rx_addr(32'h2800)))
        fail($sformatf("stray DDR read at %h", araddr));
      r_busy <= 1; r_base <= araddr; r_len <= arlen + 1; r_beat <= 0; r_wait <= 6;
    end else if (r_busy) begin
      if (r_wait > 0) r_wait <= r_wait - 1;
      else begin
        rvalid <= 1; rdata <= mem(r_base + r_beat * 4); rlast <= (r_beat + 1 == r_len);
        if (r_beat + 1 == r_len) r_busy <= 0;
        r_beat <= r_beat + 1;
      end
    end
  end

  // -- m00 write slave: every write must be one the test expects ------------------
  integer w_owed = 0, own_writes = 0;
  reg [31:0] own_data = 0;
  reg filling = 0;              // K_WR_FULL and the drain cases post filler writes
  wire [31:0] w_off = awaddr - `ARM_MEMORY_START;
  always @(posedge clk) begin
    bvalid <= 0;
    if (awvalid && !hold) begin
      if (w_off == OWN) begin
        own_writes = own_writes + 1;
        if (wdata !== swapped(own_data) || wstrb !== 4'hf) fail("own write reached DDR with wrong data");
      end else if (w_off == LOST) begin
        if (kind != K_AXI_WR && !(kind == K_WR_FULL && held == 0))
          fail("a write that was never issued reached DDR");
        if (when_ns >= SETTLED && (wdata !== swapped(LOST_DATA) || wstrb !== 4'hf))
          fail("abandoned write reached DDR with wrong data");
      end else if (!(filling && w_off[31:8] == 24'h000600)) fail($sformatf("stray DDR write at %h", awaddr));
    end
    if (w_owed > 0 && !hold_b && !bvalid) begin
      bvalid <= 1; w_owed = w_owed - 1;
    end
    if (awvalid && !hold) w_owed = w_owed + 1;
  end

  // -- ARM model: data and requests are tied to the address the ARM is given -------
  function [31:0] arm_mem(input [31:0] a); arm_mem = (a * 32'h01010101) ^ 32'hc35a96f0; endfunction
  reg hold_arm = 0, rflag = 0, wflag = 0;
  reg [31:0] arm_data = 0;
  integer arm_writes = 0;
  always @(posedge clk) begin
    if (dut.zorro_ram_read_request && !hold_arm) begin
      if (dut.last_z3addr != 32'h40 && dut.last_z3addr != 32'h80)
        fail($sformatf("stray ARM read at %h", dut.last_z3addr));
      arm_data <= arm_mem(dut.last_z3addr); rflag <= 1;
    end
    else if (!dut.zorro_ram_read_request) rflag <= 0;
    if (dut.zorro_ram_write_request && !hold_arm) begin
      if (!wflag) begin
        arm_writes = arm_writes + 1;
        if (!(kind == K_ARM_WR || (kind == K_ARM_WR_DRAIN && held == 0)) || dut.last_z3addr != 32'h40)
          fail("the ARM got a write that was never issued");
        if (when_ns >= SETTLED && (dut.zorro_ram_write_data !== LOST_DATA || dut.zorro_ram_write_bytes !== 4'hf))
          fail("the ARM got an abandoned write with wrong data");
      end
      wflag <= 1;
    end else if (!dut.zorro_ram_write_request) wflag <= 0;
  end
  always @(rflag) force dut.zorro_ram_read_flag = rflag;
  always @(wflag) force dut.zorro_ram_write_flag = wflag;
  always @(arm_data) force dut.axi_reg1 = arm_data;

  // -- bus ------------------------------------------------------------------------
  reg other = 0;                // another card owns the current cycle
  reg [31:0] pins;
  always @(posedge clk) if (other && doe) begin
    if (dtack) begin fail("DTACK in another card's cycle"); other = 0; end
    else if (datadir || addrdir) begin fail("drivers on in another card's cycle"); other = 0; end
  end

  // address phase, then DOE and, unless strobes is 0, the data strobes
  task z_start(input [31:0] a, input rd, input [31:0] value, input strobes);
    begin
      za = {a[23:2], 1'b0}; zd = {a[31:24], 8'h00}; za_oe = 1; zd_oe = 1; zread = rd;
      #30 nfcs = 0;
      #30 begin za_oe = 0; zd_oe = 0; end
      if (!rd) begin za = {value[15:0], 7'b0}; zd = value[31:16]; za_oe = 1; zd_oe = 1; end
      #10 doe = 1;
      if (strobes) begin #5 nds = 0; end
    end
  endtask
  task z_end(input integer gap);
    begin
      nds = 1; doe = 0; nfcs = 1; za_oe = 0; zd_oe = 0;
      #(gap);
    end
  endtask
  task z_wait(input string what);
    integer t;
    begin
      for (t = 0; t < 4000 && !dtack; t = t + 1) #1;
      if (!dtack) fail({what, ": no DTACK"});
      pins = {zdata, zaddr[22:7]};
    end
  endtask
  task z_read(input [31:0] off, input [31:0] want, input string what);
    begin
      z_start(BOARD + off, 1, 0, 1);
      z_wait(what);
      if (dtack && pins !== want) fail($sformatf("%s: got %h want %h", what, pins, want));
      #10 z_end(80);
    end
  endtask

  task release_all;
    begin hold = 0; hold_b = 0; hold_arm = 0; end
  endtask

  integer i, fills, writes_before, gap;
  reg [31:0] rx_off = 32'h2000;
  reg [15:0] reg_before;
  reg [31:0] last_before;
  task one_case;
    begin
      cases = cases + 1;
      case (cases % 3) 0: gap = 15; 1: gap = 25; default: gap = 50; endcase
      reg_before = dut.sdk_last_regwrite_addr;
      // a receive-window offset no read-ahead line holds yet
      rx_off = (rx_off >= 32'h2700) ? 32'h2000 : rx_off + 32'h80;

      // hold back what this access waits for
      if (held != 0) case (kind)
        K_AXI_RD, K_RXPF_RD, K_AXI_WR: hold = 1;
        K_ARM_RD, K_ARM_WR: hold_arm = 1;
        K_WR_FULL, K_RD_DRAIN, K_ARM_RD_DRAIN, K_ARM_WR_DRAIN: begin
          hold_b = 1; filling = 1;
          fills = (kind == K_WR_FULL) ? 15 : 1;
          for (i = 0; i < fills; i = i + 1) begin
            z_start(BOARD + 32'h60000 + i * 4, 0, 32'h11110000 + i, 1);
            z_wait("filler write"); #10 z_end(60);
          end
        end
        default: ;
      endcase

      case (kind)
        K_AXI_RD, K_RD_DRAIN:       z_start(BOARD + LOST, 1, 0, 1);
        K_RXPF_RD:                  z_start(BOARD + rx_off, 1, 0, 1);
        K_ARM_RD, K_ARM_RD_DRAIN:   z_start(BOARD + 32'h40, 1, 0, 1);
        K_AXI_WR, K_WR_FULL:        z_start(BOARD + LOST, 0, LOST_DATA, 1);
        K_ARM_WR, K_ARM_WR_DRAIN:   z_start(BOARD + 32'h40, 0, LOST_DATA, 1);
        K_WR_NODS:                  z_start(BOARD + LOST, 0, LOST_DATA, 0);
        K_REGWR_NODS:               z_start(BOARD + 32'h1034, 0, LOST_DATA, 0);
        K_ARM_WR_NODS:              z_start(BOARD + 32'h40, 0, LOST_DATA, 0);
        K_REGWR:                    z_start(BOARD + 32'h1034, 0, LOST_DATA, 1);
        default:                    z_start(BOARD + 32'h1100, 1, 0, 1);
      endcase
      #(when_ns);
      last_before = dut.rxpf_last;
      z_end(gap);
      if (gap == 50 && (kind == K_WR_NODS || kind == K_REGWR_NODS || kind == K_ARM_WR_NODS) && dut.zorro_state != 12)
        fail("not back in idle although nothing was issued");

      // the next cycle; what was held back comes free 100 ns into it
      own_data = 32'h76543210 ^ (cases * 32'h9e3779b1);
      writes_before = own_writes;
      fork
        begin #160 release_all; end
        case (follow)
          F_OTHER_RD, F_OTHER_WR: begin
            other = 1;
            z_start(OTHER, follow == F_OTHER_RD, 32'hbadc0de5, 1);
            #400 other = 0; z_end(80);
          end
          F_AXI_RD:  z_read(OWN, swapped(mem(`ARM_MEMORY_START + OWN)), "own memory read");
          F_AXI_WR: begin
            z_start(BOARD + OWN, 0, own_data, 1);
            z_wait("own write"); #10 z_end(80);
            if (own_writes != writes_before + 1) fail("own write did not reach DDR once");
          end
          F_REG_RD:  z_read(32'h1100, MAGIC, "own register read");
          F_ARM_RD:  z_read(32'h80, arm_mem(32'h80), "own ARM read");
          default:   z_read(rx_off + 4, swapped(mem(rx_addr(rx_off + 4))), "own receive-window read");
        endcase
      join
      if (kind == K_REGWR) begin
        if (when_ns >= SETTLED && (dut.sdk_last_regwrite_addr !== 16'h1036 ||
                                   dut.sdk_last_regwrite_data !== LOST_DATA[15:0]))
          fail("abandoned register write went wrong");
        dut.sdk_last_regwrite_data = 0;    // so the next case shows its own write
      end else if (dut.sdk_last_regwrite_addr !== reg_before) fail("a register write that was never issued");
      // an address from another cycle here would let the read-ahead line
      // answer a second read of the same word
      if (kind == K_RXPF_RD && held != 0 && follow == F_ARM_RD && dut.rxpf_last !== last_before)
        fail("the read-ahead position moved for an abandoned read");

      // the card is back to normal
      z_read(OWN + 32'h100, swapped(mem(`ARM_MEMORY_START + OWN + 32'h100)), "read afterwards");
      #100;
      filling = 0;
      if (w_owed != 0) fail("write responses left over");
    end
  endtask

  // Autoconfig write abandoned before its strobes: another card's write must
  // not set the board address.
  task autoconfig_case;
    begin
      kind = 100; follow = F_OTHER_WR; held = 0; when_ns = 60; cases = cases + 1;
      niorst = 0; ncfgin = 0; #200 niorst = 1; #300;
      z_start(32'hff000044, 0, 32'h40000000, 0);
      #(when_ns) z_end(50);
      other = 1; z_start(OTHER + 32'h44, 0, 32'hbadc0de5, 1); #300 other = 0; z_end(80);
      if (dut.z3_confdone || dut.z3_ram_low[31:16] != 0) fail("another card's data set the board address");
      z_start(32'hff000044, 0, 32'h40000000, 1);
      z_wait("autoconfig write"); #10 z_end(200);
      if (dut.z3_ram_low[31:16] !== 16'h4000) fail("the board was not configured afterwards");
    end
  endtask

  integer h, k, f, w;
  initial begin
    force dut.zorro_ram_read_flag = rflag;
    force dut.zorro_ram_write_flag = wflag;
    force dut.axi_reg1 = arm_data;
    dut.slv_reg0 = 0;
    dut.slv_reg4 = 3;
    // the Zorro III memory write path: safe, or fast with +Z3_WRITE_FAST
    dut.slv_reg6 = $test$plusargs("Z3_WRITE_FAST") ? 2 : 0;
    repeat (20) @(posedge clk);
    dut.z3_ram_low = BOARD;
    dut.z3_confdone = 1;
    dut.zorro_state = 9;        // CONFIGURED: derives the window bounds
    repeat (20) @(posedge clk);

    // the checkers above read held, kind, follow and when_ns, not the loop
    // variables: Verilator 5.020 can show another process a stale loop variable
    for (h = 0; h < 2; h = h + 1)
      for (k = 0; k < KINDS; k = k + 1)
        for (f = 0; f < FOLLOWS; f = f + 1)
          for (w = 3; w < 150; w = w + 7) begin
            held = h; kind = k; follow = f; when_ns = w;
            one_case;
          end
    autoconfig_case;

    if (errors != 0) begin
      $display("RESULT FAIL z3 abandoned cycles: %0d error(s) in %0d cases", errors, cases);
      $fatal(1, "abandoned cycle test failed");
    end
    $display("RESULT PASS z3 abandoned cycles (%0d cases)", cases);
    $finish;
  end

  initial begin #20000000 $display("RESULT FAIL timeout"); $fatal(1, "timeout"); end
endmodule
