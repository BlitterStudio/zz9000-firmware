`timescale 1ns/1ps
/* Drive the production MNTZorro on the Zorro pins and read the request
 * through the real S_AXI port, like the ARM's REG3/REG0/REG1 sequence.
 * The m00 slave accepts AW and W at once but the modelled ARM reader sees
 * a write only once its B has been answered.  Z3 is the committed define
 * block; the Z2 build uses a copy with ZORRO2 selected. */
module command_publication_tb;
`ifdef ZORRO2
  localparam bit Z3 = 0;
  localparam [31:0] BOARD = 32'h00200000;
  localparam [31:0] DESC = 32'h003d0010; // 4 MiB window: template scratch x[0]
  localparam [31:0] COMMAND = 32'h24;    // REG_ZZ_COPYRECT
  localparam [15:0] OPCODE = 16'h0001;
`else
  localparam bit Z3 = 1;
  localparam [31:0] BOARD = 32'h40000000;
  localparam [31:0] DESC = 32'h03200010; // Z3 scratch x[0]
  localparam [31:0] COMMAND = 32'h5a;    // REG_ZZ_BLITTER_DMA_OP
  localparam [15:0] OPCODE = 16'h000b;   // OP_SPRITE_XY
`endif
  localparam [31:0] DESC_PHYS = 32'h001f0000 + DESC;
  localparam [31:0] DOORBELL = 32'h1108, IRQ_ACK = 32'h110c;
  localparam [31:0] REQUEST = 32'h80000000, READ_REQUEST = 32'h40000000,
                    DOORBELL_PENDING = 32'h00080000, IRQ_ACK_PENDING = 32'h00040000;

  reg clk = 0, resetn = 0;
  always #5 clk = ~clk;
  reg [22:0] za = 0;
  reg [15:0] zd = 0;
  reg drive_a = 0, drive_d = 0, zread = 0;
  wire [22:0] zaddr = drive_a ? za : 23'bz;
  wire [15:0] zdata = drive_d ? zd : 16'bz;
  reg nuds = 1, nlds = 1, nds1 = 1, nds0 = 1, nccs = 1, nfcs = 1;
  reg niorst = 1, ncfgin = 0;
  wire dtack;
  reg dtack_seen = 0;           // the Zorro II DTACK is a short pulse
  always @(posedge dtack) dtack_seen = 1;

  reg m_wready = 1, m_bvalid = 0;
  wire m_awvalid, m_wvalid, m_bready, m_arvalid;
  wire [31:0] m_awaddr, m_wdata;
  wire [3:0] m_wstrb;
  reg [4:0] s_araddr = 0, s_awaddr = 0;
  reg s_arvalid = 0, s_awvalid = 0, s_wvalid = 0;
  reg [31:0] s_wdata = 0;
  wire s_arready, s_rvalid, s_awready, s_wready, s_bvalid;
  wire [31:0] s_rdata;

  MNTZorro_v0_1_S00_AXI dut (
    .ZORRO_ADDR(zaddr), .ZORRO_DATA(zdata), .ZORRO_NBGN(1'b1), .ZORRO_READ(zread),
    .ZORRO_NUDS(nuds), .ZORRO_NLDS(nlds), .ZORRO_NDS1(nds1), .ZORRO_NDS0(nds0),
    .ZORRO_NCCS(nccs), .ZORRO_NFCS(nfcs), .ZORRO_DOE(1'b1),
    .ZORRO_NIORST(niorst), .ZORRO_NCFGIN(ncfgin), .ZORRO_E7M(1'b0),
    .ZORRO_C28D(1'b0), .ZORRO_NDTACK(dtack),
    .m00_axi_aclk(clk), .m00_axi_aresetn(resetn), .m00_axi_awready(1'b1),
    .m00_axi_awvalid(m_awvalid), .m00_axi_awaddr(m_awaddr),
    .m00_axi_wready(m_wready), .m00_axi_wvalid(m_wvalid),
    .m00_axi_wdata(m_wdata), .m00_axi_wstrb(m_wstrb),
    .m00_axi_bresp(2'b00), .m00_axi_bvalid(m_bvalid), .m00_axi_bready(m_bready),
    .m00_axi_arready(1'b1), .m00_axi_arvalid(m_arvalid), .m00_axi_rdata(32'b0),
    .m00_axi_rresp(2'b00), .m00_axi_rlast(1'b0), .m00_axi_rvalid(1'b0),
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

  // DDR as the ARM would see it: a word appears only at its B handshake.
  reg [31:0] aw_queue [0:31];
  reg [15:0] w_queue [0:31];
  reg [15:0] visible_x = 0, visible_y = 0;
  integer aws = 0, ws = 0, bs = 0, simultaneous = 0;
  always @(posedge clk) if (resetn) begin
    if (m_arvalid) $fatal(1, "unexpected m00 read in publication test");
    if (m_awvalid) begin
      if (m_awaddr != DESC_PHYS && m_awaddr != DESC_PHYS + 8)
        $fatal(1, "unexpected m00 AW address %h", m_awaddr);
      aw_queue[aws[4:0]] <= m_awaddr;
      aws <= aws + 1;
    end
    if (m_wvalid && m_wready) begin
      if (m_wstrb != 4'b0011) $fatal(1, "unexpected m00 W strobes %b", m_wstrb);
      w_queue[ws[4:0]] <= {m_wdata[7:0], m_wdata[15:8]};
      ws <= ws + 1;
    end
    if (m_bvalid && m_bready) begin
      if (bs >= aws || bs >= ws) $fatal(1, "B without accepted AW and W");
      if (aw_queue[bs[4:0]] == DESC_PHYS) visible_x <= w_queue[bs[4:0]];
      else visible_y <= w_queue[bs[4:0]];
      bs <= bs + 1;
      if (m_awvalid) simultaneous <= simultaneous + 1;
    end
  end

  task automatic clocks(input integer n);
    repeat (n) @(negedge clk);
  endtask

  task automatic z_release;
    @(negedge clk);
    nuds = 1; nlds = 1; nds1 = 1; nds0 = 1; nfcs = 1; nccs = 1;
    drive_a = 0; drive_d = 0; zread = 0;
    clocks(12);
  endtask

  // Address phase as the 68040 drives it.  Z3 multiplexes the high address
  // byte over DATA; Z2 carries the word address on A23:1.
  task automatic z_address(input [31:0] offset, input bit read);
    reg [31:0] address;
    address = BOARD + offset;
    @(negedge clk);
    drive_a = 1; drive_d = 1; zread = read;
    if (Z3) begin
      za = {address[23:2], 1'b0}; zd = {address[31:24], 8'h00};
      clocks(3); nfcs = 0;
      clocks(9);
    end else begin
      za = address[23:1];
      clocks(3); nccs = 0;
    end
  endtask

  // Word write as the driver's zzwrite16 issues it.  Z3 words at an even
  // halfword travel on DATA with /UDS+/LDS; the odd halfword (the command
  // register) travels on A22:7 with NDS1/NDS0.
  task automatic z_start(input [31:0] offset, input [15:0] value);
    z_address(offset, 1'b0);
    if (Z3) begin
      if (offset[1]) begin
        za = {value, 7'b0}; zd = 16'h0000; nds1 = 0; nds0 = 0;
      end else begin
        za = 23'b0; zd = value; nuds = 0; nlds = 0;
      end
    end else begin
      zd = value; nuds = 0; nlds = 0;
    end
  endtask

  task automatic z_write(input [31:0] offset, input [15:0] value);
    integer t;
    z_start(offset, value);
    for (t = 0; t < 2000 && !dtack; t = t + 1) clocks(1);
    if (!dtack) $fatal(1, "Z%0d no DTACK for write %h", Z3 ? 3 : 2, offset);
    // the early Zorro II DTACK comes before the card has read the strobes
    if (!Z3) clocks(14);
    z_release();
  endtask

  // Register read the bridge forwards to the ARM.  After the address phase
  // the board drives DATA (and A22:7 on Z3).
  task automatic z_read(input [31:0] offset, output [31:0] value);
    integer t;
    z_address(offset, 1'b1);
    drive_d = 0;
    if (Z3) drive_a = 0; // Z3: the board now drives DATA and A22:7
    for (t = 0; t < 2000 && !dtack; t = t + 1) clocks(1);
    if (!dtack) $fatal(1, "Z%0d no DTACK for read %h", Z3 ? 3 : 2, offset);
    value = Z3 ? {zdata, zaddr[22:7]} : {16'h0000, zdata};
    z_release();
  endtask

  // Autoconfig write that sets the board base, as the payload test does.
  task automatic configure;
    @(negedge clk);
    drive_a = 1; drive_d = 1;
    if (Z3) begin
      za = 23'h22; zd = 16'hff00; // 0xff000044
      clocks(3); nfcs = 0;
      clocks(9); zd = 16'h4000; nds0 = 0; nds1 = 0; nlds = 0; nuds = 0;
      clocks(14); nds0 = 1; nds1 = 1; nlds = 1; nuds = 1;
      clocks(5); nfcs = 1;
      clocks(10); drive_a = 0; drive_d = 0;
    end else begin
      za = 23'h740024; zd = 16'h2000; // 0xe80048 -> base 0x00200000
      clocks(4); nccs = 0; nuds = 0; nlds = 0;
      clocks(20); nccs = 1; nuds = 1; nlds = 1;
      drive_a = 0; drive_d = 0;
    end
    clocks(20);
    ncfgin = 1;
    clocks(16);
  endtask

  task automatic arm_read(input [4:0] address, output [31:0] value);
    @(negedge clk);
    s_araddr = address; s_arvalid = 1;
    do @(posedge clk); while (!s_arready);
    @(negedge clk); s_arvalid = 0;
    do @(posedge clk); while (!s_rvalid);
    value = s_rdata;
  endtask

  task automatic arm_write(input [4:0] address, input [31:0] data);
    @(negedge clk);
    s_awaddr = address; s_wdata = data; s_awvalid = 1; s_wvalid = 1;
    do @(posedge clk); while (!s_awready || !s_wready);
    @(negedge clk); s_awvalid = 0; s_wvalid = 0;
    do @(posedge clk); while (!s_bvalid);
  endtask

  task automatic respond;
    @(negedge clk); m_bvalid = 1;
    do @(posedge clk); while (!m_bready);
    @(negedge clk); m_bvalid = 0;
  endtask

  task automatic status_expect(input [31:0] mask, input bit expected);
    reg [31:0] status;
    arm_read(5'h0c, status);
    if (((status & mask) != 0) !== expected)
      $fatal(1, "Z%0d REG3=%h mask=%h expected=%0d AW=%0d W=%0d B=%0d x=%h y=%h",
             Z3 ? 3 : 2, status, mask, expected, aws, ws, bs, visible_x, visible_y);
  endtask

  // The ARM's main.c sequence for a write request: REG3, REG0, REG1,
  // REG0 bit 31, wait for the request to drop, REG0 0.  The descriptor
  // words must already be visible, and the lanes/address must convert to
  // the command register the way main.c does it.
  task automatic consume_command(input [15:0] x, input [15:0] y);
    reg [31:0] status, raw_address, payload;
    do arm_read(5'h0c, status); while (!(status & REQUEST));
    arm_read(5'h00, raw_address);
    arm_read(5'h04, payload);
    if (raw_address != (Z3 ? (COMMAND & 32'hfffffffc) : COMMAND) ||
        status[29:25] != {4'b0011, Z3} || payload[15:0] != OPCODE ||
        visible_x !== x || visible_y !== y)
      $fatal(1, "Z%0d command consumed early or wrong: addr=%h status=%h payload=%h x=%h y=%h want x=%h y=%h",
             Z3 ? 3 : 2, raw_address, status, payload, visible_x, visible_y, x, y);
    arm_write(5'h00, REQUEST);
    do arm_read(5'h0c, status); while (status & REQUEST);
    arm_write(5'h00, 32'h0);
  endtask

  // The ARM's sequence for a forwarded read: REG0, REG1 data, REG0 bit 30,
  // wait for the request to drop, REG0 0.
  task automatic answer_read(input [15:0] data);
    reg [31:0] status;
    do arm_read(5'h0c, status); while (!(status & READ_REQUEST));
    arm_write(5'h04, {16'h0000, data});
    arm_write(5'h00, READ_REQUEST);
    do arm_read(5'h0c, status); while (status & READ_REQUEST);
    arm_write(5'h00, 32'h0);
  endtask

  task automatic expect_counts(input integer a, input integer w, input integer b);
    if (aws != a || ws != w || bs != b)
      $fatal(1, "Z%0d counts AW=%0d W=%0d B=%0d want %0d %0d %0d",
             Z3 ? 3 : 2, aws, ws, bs, a, w, b);
  endtask

  reg [31:0] got;
  bit fast = 0;                 // memory writes get DTACK before AXI takes them
  initial begin
    clocks(6); resetn = 1;
    clocks(18); configure();
    // REG7 bit 28 tells the firmware that the bitstream has the Zorro III
    // memory write paths, bit 26 that it has the Zorro II ones.
    arm_read(5'h1c, got);
    if (got[28] !== Z3) $fatal(1, "Z%0d REG7 bit 28 reads %b", Z3 ? 3 : 2, got[28]);
    if (got[26] !== !Z3) $fatal(1, "Z%0d REG7 bit 26 reads %b", Z3 ? 3 : 2, got[26]);
    // +Z3_WRITE_FAST, +Z2_WRITE_FAST, +Z2_WRITE_EARLY: select the path as
    // the firmware does, in REG6 bits 2:1
    if (Z3 && $test$plusargs("Z3_WRITE_FAST")) begin
      fast = 1;
      arm_write(5'h18, 32'h2);
    end
    if (!Z3 && $test$plusargs("Z2_WRITE_FAST")) begin
      fast = 1;
      arm_write(5'h18, 32'h2);
    end
    if (!Z3 && $test$plusargs("Z2_WRITE_EARLY")) begin
      fast = 1;
      arm_write(5'h18, 32'h6);
    end

    $display("Z%0d: command and doorbell with no write pending", Z3 ? 3 : 2);
    fork
      begin z_write(COMMAND, OPCODE); end
      begin consume_command(16'h0000, 16'h0000); end
    join
    expect_counts(0, 0, 0);
    z_write(DOORBELL, 16'h0001);
    status_expect(DOORBELL_PENDING, 1);
    arm_write(5'h00, 32'h20000000); arm_write(5'h00, 32'h0);
    status_expect(DOORBELL_PENDING, 0);

    $display("Z%0d: two posted descriptor words, B withheld, then the command", Z3 ? 3 : 2);
    z_write(DESC, 16'h1234);
    z_write(DESC + 8, 16'h5678);
    expect_counts(2, 2, 0);
    fork
      begin z_write(COMMAND, OPCODE); end
      begin
        clocks(30); status_expect(REQUEST, 0);
        respond();
        clocks(12); status_expect(REQUEST, 0);
        respond(); consume_command(16'h1234, 16'h5678);
      end
    join
    expect_counts(2, 2, 2);

    $display("Z%0d: AW with a prior B, IRQ fast path, doorbell after a pending write", Z3 ? 3 : 2);
    z_write(DESC, 16'h9abc);
    fork
      begin z_write(DESC + 8, 16'hdef0); end
      begin wait (m_awvalid); respond(); end
    join
    expect_counts(4, 4, 3);
    if (simultaneous != 1) $fatal(1, "Z%0d AW did not meet the prior B", Z3 ? 3 : 2);
    z_write(IRQ_ACK, 16'h0001);
    status_expect(IRQ_ACK_PENDING, 1);
    arm_write(5'h00, 32'h10000000); arm_write(5'h00, 32'h0);
    fork
      begin z_write(DOORBELL, 16'h0001); end
      begin clocks(30); status_expect(DOORBELL_PENDING, 0); respond(); end
    join
    status_expect(DOORBELL_PENDING, 1);
    if (visible_x !== 16'h9abc || visible_y !== 16'hdef0)
      $fatal(1, "Z%0d doorbell before its DDR payload: x=%h y=%h", Z3 ? 3 : 2, visible_x, visible_y);
    arm_write(5'h00, 32'h20000000); arm_write(5'h00, 32'h0);
    expect_counts(4, 4, 4);

    $display("Z%0d: forwarded register read behind a posted write", Z3 ? 3 : 2);
    z_write(DESC, 16'h1357);
    expect_counts(5, 5, 4);
    fork
      begin z_read(COMMAND, got); end
      begin
        clocks(30); status_expect(READ_REQUEST, 0);
        respond(); answer_read(16'h005a);
      end
    join
    if (got !== 32'h0000005a) $fatal(1, "Z%0d read back %h", Z3 ? 3 : 2, got);
    expect_counts(5, 5, 5);

    $display("Z%0d: warm reset between AW and W, then a command behind that write", Z3 ? 3 : 2);
    m_wready = 0;
    // The reset ends this bus cycle. On a safe path it never gets a DTACK of
    // its own; a fast or early write has its DTACK by the time it is posted.
    dtack_seen = 0;
    z_start(DESC, 16'hfeed);
    wait (aws == 6); clocks(6);
    if ((Z3 ? dtack : dtack_seen) != fast)
      $fatal(1, "Z%0d %s while W is backpressured", Z3 ? 3 : 2, fast ? "no DTACK on the fast path" : "DTACK");
    niorst = 0; ncfgin = 0;
    z_release();
    m_wready = 1;
    clocks(12);
    expect_counts(6, 6, 5);
    niorst = 1;
    clocks(18); configure();
    fork
      begin z_write(COMMAND, OPCODE); end
      begin
        clocks(30); status_expect(REQUEST, 0);
        respond(); consume_command(16'hfeed, 16'hdef0);
      end
    join
    expect_counts(6, 6, 6);

    $display("RESULT PASS Z%0d command, read and doorbell follow DDR write responses", Z3 ? 3 : 2);
    $finish;
  end

  initial begin
    #50000;
    $fatal(1, "Z%0d watchdog: AW=%0d W=%0d B=%0d", Z3 ? 3 : 2, aws, ws, bs);
  end
endmodule
