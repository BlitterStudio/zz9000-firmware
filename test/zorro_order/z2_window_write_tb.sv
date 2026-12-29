`timescale 1ns/1ps
/* Zorro II writes to the low windows, on the production MNTZorro pins with
 * ZORRO2 selected.  The Ethernet transmit window (board 0x8000) and the
 * SD/USB window (0xa000) are written to DDR through m00, in the byte order
 * the 68k put on the bus, and the transmit command reaches the ARM only
 * after the frame's write responses.  Writes below 0x8000 still go to the
 * ARM.  The m00 slave accepts AW and W at once; a byte is in the modelled
 * DDR only once its B has been answered.  +Z2_WRITE_FAST and
 * +Z2_WRITE_EARLY select those write paths (REG6 bits 2:1).  */
module z2_window_write_tb;
  localparam [31:0] BOARD = 32'h00200000;
  localparam [31:0] RX_WINDOW = 32'h2000, TX_WINDOW = 32'h8000,
                    IO_WINDOW = 32'ha000, FRAME_BUFFER = 32'h10000;
  localparam [31:0] TX_DDR = 32'h3ff10000, IO_DDR = 32'h3ff70000,
                    FRAME_BUFFER_DDR = 32'h00200000;
  localparam [31:0] ETH_TX = 32'h80; // REG_ZZ_ETH_TX
  localparam [31:0] REQUEST = 32'h80000000;

  reg clk = 0, resetn = 0;
  always #5 clk = ~clk;
  reg [22:0] za = 0;
  reg [15:0] zd = 0;
  reg drive_a = 0, drive_d = 0;
  wire [22:0] zaddr = drive_a ? za : 23'bz;
  wire [15:0] zdata = drive_d ? zd : 16'bz;
  reg nuds = 1, nlds = 1, nccs = 1, ncfgin = 0;
  wire dtack;

  reg m_bvalid = 0;
  wire m_awvalid, m_wvalid, m_bready, m_arvalid;
  wire [31:0] m_awaddr, m_wdata;
  wire [3:0] m_wstrb;
  reg [4:0] s_araddr = 0, s_awaddr = 0;
  reg s_arvalid = 0, s_awvalid = 0, s_wvalid = 0;
  reg [31:0] s_wdata = 0;
  wire s_arready, s_rvalid, s_awready, s_wready, s_bvalid;
  wire [31:0] s_rdata;

  MNTZorro_v0_1_S00_AXI dut (
    .ZORRO_ADDR(zaddr), .ZORRO_DATA(zdata), .ZORRO_NBGN(1'b1), .ZORRO_READ(1'b0),
    .ZORRO_NUDS(nuds), .ZORRO_NLDS(nlds), .ZORRO_NDS1(1'b1), .ZORRO_NDS0(1'b1),
    .ZORRO_NCCS(nccs), .ZORRO_NFCS(1'b1), .ZORRO_DOE(1'b1),
    .ZORRO_NIORST(1'b1), .ZORRO_NCFGIN(ncfgin), .ZORRO_E7M(1'b0),
    .ZORRO_C28D(1'b0), .ZORRO_NDTACK(dtack),
    .m00_axi_aclk(clk), .m00_axi_aresetn(resetn), .m00_axi_awready(1'b1),
    .m00_axi_awvalid(m_awvalid), .m00_axi_awaddr(m_awaddr),
    .m00_axi_wready(1'b1), .m00_axi_wvalid(m_wvalid),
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

  // DDR as the ARM and the GEM see it: bytes land at the B handshake.
  reg [31:0] aw_queue [0:31];
  reg [35:0] w_queue [0:31];
  reg [7:0] ddr [int unsigned];
  integer aws = 0, ws = 0, bs = 0;
  always @(posedge clk) if (resetn) begin
    if (m_arvalid) $fatal(1, "unexpected m00 read");
    if (m_awvalid) begin
      if (m_awaddr[1:0] != 0) $fatal(1, "unaligned m00 AW address %h", m_awaddr);
      aw_queue[aws[4:0]] <= m_awaddr;
      aws <= aws + 1;
    end
    if (m_wvalid) begin
      w_queue[ws[4:0]] <= {m_wstrb, m_wdata};
      ws <= ws + 1;
    end
    if (m_bvalid && m_bready) begin
      if (bs >= aws || bs >= ws) $fatal(1, "B without accepted AW and W");
      for (int lane = 0; lane < 4; lane++)
        if (w_queue[bs[4:0]][32 + lane])
          ddr[aw_queue[bs[4:0]] + lane] = w_queue[bs[4:0]][8 * lane +: 8];
      bs <= bs + 1;
    end
  end

  task automatic clocks(input integer n);
    repeat (n) @(negedge clk);
  endtask

  // Autoconfig write that sets the board base to 0x00200000.
  task automatic configure;
    @(negedge clk);
    drive_a = 1; drive_d = 1;
    za = 23'h740024; zd = 16'h2000; // 0xe80048
    clocks(4); nccs = 0; nuds = 0; nlds = 0;
    clocks(20); nccs = 1; nuds = 1; nlds = 1;
    drive_a = 0; drive_d = 0;
    clocks(20);
    ncfgin = 1;
    clocks(16);
  endtask

  // Word or byte write as the 68k issues it: the word address on A23:1,
  // /UDS for the even byte and /LDS for the odd one.
  task automatic z_write(input [31:0] offset, input [15:0] value,
                         input bit upper, input bit lower);
    reg [31:0] address;
    integer t;
    address = BOARD + offset;
    @(negedge clk);
    drive_a = 1; drive_d = 1;
    za = address[23:1];
    clocks(3); nccs = 0;
    zd = value; nuds = !upper; nlds = !lower;
    for (t = 0; t < 2000 && !dtack; t = t + 1) clocks(1);
    if (!dtack) $fatal(1, "no DTACK for write %h", offset);
    // the early DTACK comes before the card has read the strobes
    clocks(14);
    nuds = 1; nlds = 1; nccs = 1;
    drive_a = 0; drive_d = 0;
    clocks(12);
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

  task automatic expect_no_request;
    reg [31:0] status;
    arm_read(5'h0c, status);
    if (status & REQUEST)
      $fatal(1, "write request at the ARM: REG3=%h AW=%0d W=%0d B=%0d", status, aws, ws, bs);
  endtask

  // The ARM's main.c sequence for a write request: REG3, REG0, REG1,
  // REG0 bit 31, wait for the request to drop, REG0 0.
  task automatic arm_take_write(input [31:0] offset, input [15:0] value);
    reg [31:0] status, address, payload;
    do arm_read(5'h0c, status); while (!(status & REQUEST));
    arm_read(5'h00, address);
    arm_read(5'h04, payload);
    if (address != offset || status[29:25] != 5'b00110 || payload[15:0] != value)
      $fatal(1, "ARM write request addr=%h status=%h payload=%h, want %h %h",
             address, status, payload, offset, value);
    arm_write(5'h00, REQUEST);
    do arm_read(5'h0c, status); while (status & REQUEST);
    arm_write(5'h00, 32'h0);
  endtask

  task automatic expect_counts(input integer a, input integer w, input integer b);
    if (aws != a || ws != w || bs != b)
      $fatal(1, "counts AW=%0d W=%0d B=%0d want %0d %0d %0d", aws, ws, bs, a, w, b);
  endtask

  task automatic expect_ddr(input [31:0] address, input [7:0] value);
    if (!ddr.exists(address))
      $fatal(1, "DDR %h was not written, want %h", address, value);
    if (ddr[address] !== value)
      $fatal(1, "DDR %h = %h, want %h", address, ddr[address], value);
  endtask

  initial begin
    clocks(6); resetn = 1;
    clocks(18); configure();
    if ($test$plusargs("Z2_WRITE_FAST")) arm_write(5'h18, 32'h2);
    if ($test$plusargs("Z2_WRITE_EARLY")) arm_write(5'h18, 32'h6);

    $display("transmit window: an odd-length frame, B withheld, then the send command");
    z_write(TX_WINDOW + 0, 16'h0011, 1, 1);
    z_write(TX_WINDOW + 2, 16'h2233, 1, 1);
    z_write(TX_WINDOW + 4, 16'h44ee, 1, 0);
    z_write(TX_WINDOW + 6, 16'hee77, 0, 1);
    expect_counts(4, 4, 0);
    expect_no_request();
    fork
      begin z_write(ETH_TX, 16'h0005, 1, 1); end
      begin
        clocks(30); expect_no_request();
        respond(); respond(); respond();
        clocks(12); expect_no_request();
        respond(); arm_take_write(ETH_TX, 16'h0005);
      end
    join
    expect_counts(4, 4, 4);
    expect_ddr(TX_DDR + 0, 8'h00); expect_ddr(TX_DDR + 1, 8'h11);
    expect_ddr(TX_DDR + 2, 8'h22); expect_ddr(TX_DDR + 3, 8'h33);
    expect_ddr(TX_DDR + 4, 8'h44); expect_ddr(TX_DDR + 7, 8'h77);
    if (ddr.num() != 6) $fatal(1, "a byte write touched its neighbour: %0d bytes", ddr.num());

    $display("window edges and the frame buffer");
    z_write(TX_WINDOW + 32'h1ffe, 16'ha1b2, 1, 1); respond();
    z_write(IO_WINDOW, 16'hc3d4, 1, 1); respond();
    z_write(IO_WINDOW + 32'h5ffe, 16'he5f6, 1, 1); respond();
    z_write(FRAME_BUFFER, 16'h0718, 1, 1); respond();
    expect_counts(8, 8, 8);
    expect_ddr(TX_DDR + 32'h1ffe, 8'ha1); expect_ddr(TX_DDR + 32'h1fff, 8'hb2);
    expect_ddr(IO_DDR + 0, 8'hc3); expect_ddr(IO_DDR + 1, 8'hd4);
    expect_ddr(IO_DDR + 32'h5ffe, 8'he5); expect_ddr(IO_DDR + 32'h5fff, 8'hf6);
    expect_ddr(FRAME_BUFFER_DDR + 0, 8'h07); expect_ddr(FRAME_BUFFER_DDR + 1, 8'h18);
    if (ddr.num() != 14) $fatal(1, "writes landed elsewhere: %0d bytes", ddr.num());

    $display("receive window and boot ROM writes go to the ARM");
    fork
      begin z_write(RX_WINDOW, 16'hdead, 1, 1); end
      begin arm_take_write(RX_WINDOW, 16'hdead); end
    join
    fork
      begin z_write(TX_WINDOW - 2, 16'hbeef, 1, 1); end
      begin arm_take_write(TX_WINDOW - 2, 16'hbeef); end
    join
    expect_counts(8, 8, 8);

    $display("RESULT PASS Z2 transmit and SD/USB window writes reach DDR before the command");
    $finish;
  end

  initial begin
    #80000;
    $fatal(1, "watchdog: AW=%0d W=%0d B=%0d", aws, ws, bs);
  end
endmodule
