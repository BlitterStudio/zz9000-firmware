`timescale 1ns/1ps
// Real ZZ9000 RasterIX integration testbench.  Inline scenes carry the FSC
// header/address followed by parser words; memfetch scenes place parser words
// in the DDR model and carry only MEM->ST1 envelopes on the command stream.
module tb_zz9k_rasterix;
    // Keep low ARM DDR compact while translating MiniGL's physical buffers.
    localparam integer MEM_BYTES = 4 * 1024 * 1024;
    localparam [31:0] CMD_ADDR = 32'h0010_0000;
    localparam [31:0] COLOR_ADDR = 32'h0020_0000;
    localparam [31:0] MINIGL_COLOR_ADDR = 32'h0782_0000;
    localparam [31:0] MINIGL_DEPTH_ADDR = 32'h07b2_0000;
    localparam [31:0] MINIGL_TEXTURE_ADDR = 32'h0038_0000;
    localparam integer WIDTH = 640;
    localparam integer HEIGHT = 480;
    localparam integer COLOR_BYTES = WIDTH * HEIGHT * 2;
    localparam integer DEPTH_BYTES = WIDTH * HEIGHT * 4;
    // RasterIX aligns each external framebuffer transfer to 2048 bytes.
    // MiniGL's fixed ABI reserves complete 3 MiB surfaces, so model those
    // ranges rather than only the 640x480 visible rectangles.
    localparam integer MINIGL_COLOR_MEMORY_BYTES = 3 * 1024 * 1024;
    localparam integer MINIGL_DEPTH_MEMORY_BYTES = 3 * 1024 * 1024;
    localparam integer TEXTURE_POOL_BYTES = 24 * 1024 * 1024;
    // textures.hex: white and lightmap 8x8 pages, the 256x256 ef-stress
    // block texture, the 64x64 ef-texenv gradient (70 pages of 2 KiB at
    // 0x00340000) and the texture-throughput textures (pages 70..341),
    // one little-endian byte per line.
    localparam integer TEXTURE_BYTES = 342 * 2048;

    // ef-stencil-mask uses private, 64x32 DDR surfaces.
    localparam integer STENCIL_TEST_WIDTH = 64;
    localparam integer STENCIL_TEST_HEIGHT = 32;
    localparam integer STENCIL_TEST_PIXELS = STENCIL_TEST_WIDTH * STENCIL_TEST_HEIGHT;
    localparam [31:0] STENCIL_TEST_DEPTH = 32'h0022_0000;
    localparam [31:0] STENCIL_TEST_ADDR = 32'h0030_0000;
    localparam [31:0] STENCIL_FULL_ADDR = 32'h0031_0000;
    localparam [15:0] STENCIL_TEST_COLOR = 16'h39e7;
`ifdef RIX_XSIM_ENABLE_STENCIL
    localparam [31:0] STENCIL_CAPABILITY = 32'h5354_4e31;
`else
    localparam [31:0] STENCIL_CAPABILITY = 32'h0000_0000;
`endif
    reg stencil_mask_probe;
    integer stencil_ar_count = 0, stencil_aw_count = 0;

    // CLOCK_GATE=1 runs clock_gate_test.  While mem_freeze is set the DDR
    // model accepts nothing and shows the DUT no response, so the requests
    // already accepted stay outstanding.
    reg clock_gate_probe;
    reg mem_freeze = 0;

    reg clk;
    reg resetn;
    always #5 clk = ~clk;

`ifdef FIFO_PATH
    // FIFO_PATH: the CSR and the command stream come from the real GP1
    // interconnect and axi_fifo_mm_s (fifo_path/fifo_path.tcl), driven by
    // the AXI3 GP1 master tasks below.
    wire [15:0] s_axi_awaddr;
    wire [2:0] s_axi_awprot;
    wire s_axi_awvalid;
    wire s_axi_awready;
    wire [31:0] s_axi_wdata;
    wire [3:0] s_axi_wstrb;
    wire s_axi_wvalid;
    wire s_axi_wready;
    wire [1:0] s_axi_bresp;
    wire s_axi_bvalid;
    wire s_axi_bready;
    wire [15:0] s_axi_araddr;
    wire [2:0] s_axi_arprot;
    wire s_axi_arvalid;
    wire s_axi_arready;
    wire [31:0] s_axi_rdata;
    wire [1:0] s_axi_rresp;
    wire s_axi_rvalid;
    wire s_axi_rready;
    wire s_cmd_axis_tvalid;
    wire s_cmd_axis_tready;
    wire s_cmd_axis_tlast;
    wire [31:0] s_cmd_axis_tdata;
`else
    reg [15:0] s_axi_awaddr;
    reg [2:0] s_axi_awprot;
    reg s_axi_awvalid;
    wire s_axi_awready;
    reg [31:0] s_axi_wdata;
    reg [3:0] s_axi_wstrb;
    reg s_axi_wvalid;
    wire s_axi_wready;
    wire [1:0] s_axi_bresp;
    wire s_axi_bvalid;
    reg s_axi_bready;
    reg [15:0] s_axi_araddr;
    reg [2:0] s_axi_arprot;
    reg s_axi_arvalid;
    wire s_axi_arready;
    wire [31:0] s_axi_rdata;
    wire [1:0] s_axi_rresp;
    wire s_axi_rvalid;
    reg s_axi_rready;
    reg s_cmd_axis_tvalid;
    wire s_cmd_axis_tready;
    reg s_cmd_axis_tlast;
    reg [31:0] s_cmd_axis_tdata;
`endif

    wire [5:0] m_axi_awid;
    wire [31:0] m_axi_awaddr;
    wire [7:0] m_axi_awlen;
    wire [2:0] m_axi_awsize;
    wire [1:0] m_axi_awburst;
    wire m_axi_awlock;
    wire [3:0] m_axi_awcache;
    wire [2:0] m_axi_awprot;
    wire m_axi_awvalid;
    reg m_axi_awready;
    wire [63:0] m_axi_wdata;
    wire [7:0] m_axi_wstrb;
    wire m_axi_wlast;
    wire m_axi_wvalid;
    reg m_axi_wready;
    reg [5:0] m_axi_bid;
    reg [1:0] m_axi_bresp;
    reg m_axi_bvalid;
    wire m_axi_bready;
    wire [5:0] m_axi_arid;
    wire [31:0] m_axi_araddr;
    wire [7:0] m_axi_arlen;
    wire [2:0] m_axi_arsize;
    wire [1:0] m_axi_arburst;
    wire m_axi_arlock;
    wire [3:0] m_axi_arcache;
    wire [2:0] m_axi_arprot;
    wire m_axi_arvalid;
    reg m_axi_arready;
    reg [5:0] m_axi_rid;
    reg [63:0] m_axi_rdata;
    reg [1:0] m_axi_rresp;
    reg m_axi_rlast;
    reg m_axi_rvalid;
    wire m_axi_rready;
    wire dut_rvalid = m_axi_rvalid && !mem_freeze;
    wire dut_bvalid = m_axi_bvalid && !mem_freeze;

    wire [3:0] m_cmd_axi_arid;
    wire [31:0] m_cmd_axi_araddr;
    wire [7:0] m_cmd_axi_arlen;
    wire [2:0] m_cmd_axi_arsize;
    wire [1:0] m_cmd_axi_arburst;
    wire m_cmd_axi_arlock;
    wire [3:0] m_cmd_axi_arcache;
    wire [2:0] m_cmd_axi_arprot;
    wire m_cmd_axi_arvalid;
    reg m_cmd_axi_arready;
    reg [3:0] m_cmd_axi_rid;
    reg [63:0] m_cmd_axi_rdata;
    reg [1:0] m_cmd_axi_rresp;
    reg m_cmd_axi_rlast;
    reg m_cmd_axi_rvalid;
    wire m_cmd_axi_rready;
`ifdef RASTERIX_VARIANT_EF
    // EF routes FSC command-list reads through its main AXI master.  It has
    // no separate legacy command-read master, so tie that unused testbench
    // interface idle.
    assign m_cmd_axi_arid = 0;
    assign m_cmd_axi_araddr = 0;
    assign m_cmd_axi_arlen = 0;
    assign m_cmd_axi_arsize = 0;
    assign m_cmd_axi_arburst = 0;
    assign m_cmd_axi_arlock = 0;
    assign m_cmd_axi_arcache = 0;
    assign m_cmd_axi_arprot = 0;
    assign m_cmd_axi_arvalid = 0;
    assign m_cmd_axi_rready = 1;
`endif

    zz9k_rasterix
`ifdef RIX_XSIM_ENABLE_STENCIL
        #(.ENABLE_STENCIL(1))
`endif
    dut (
        .s_axi_aclk(clk), .s_axi_aresetn(resetn),
        .s_axi_awaddr(s_axi_awaddr), .s_axi_awprot(s_axi_awprot),
        .s_axi_awvalid(s_axi_awvalid), .s_axi_awready(s_axi_awready),
        .s_axi_wdata(s_axi_wdata), .s_axi_wstrb(s_axi_wstrb),
        .s_axi_wvalid(s_axi_wvalid), .s_axi_wready(s_axi_wready),
        .s_axi_bresp(s_axi_bresp), .s_axi_bvalid(s_axi_bvalid), .s_axi_bready(s_axi_bready),
        .s_axi_araddr(s_axi_araddr), .s_axi_arprot(s_axi_arprot),
        .s_axi_arvalid(s_axi_arvalid), .s_axi_arready(s_axi_arready),
        .s_axi_rdata(s_axi_rdata), .s_axi_rresp(s_axi_rresp),
        .s_axi_rvalid(s_axi_rvalid), .s_axi_rready(s_axi_rready),
        .m_axi_aclk(clk), .m_axi_aresetn(resetn),
        .s_cmd_axis_tvalid(s_cmd_axis_tvalid), .s_cmd_axis_tready(s_cmd_axis_tready),
        .s_cmd_axis_tlast(s_cmd_axis_tlast), .s_cmd_axis_tdata(s_cmd_axis_tdata),
        .m_axi_awid(m_axi_awid), .m_axi_awaddr(m_axi_awaddr), .m_axi_awlen(m_axi_awlen),
        .m_axi_awsize(m_axi_awsize), .m_axi_awburst(m_axi_awburst), .m_axi_awlock(m_axi_awlock),
        .m_axi_awcache(m_axi_awcache), .m_axi_awprot(m_axi_awprot), .m_axi_awvalid(m_axi_awvalid),
        .m_axi_awready(m_axi_awready), .m_axi_wdata(m_axi_wdata), .m_axi_wstrb(m_axi_wstrb),
        .m_axi_wlast(m_axi_wlast), .m_axi_wvalid(m_axi_wvalid), .m_axi_wready(m_axi_wready),
        .m_axi_bid(m_axi_bid), .m_axi_bresp(m_axi_bresp), .m_axi_bvalid(dut_bvalid),
        .m_axi_bready(m_axi_bready), .m_axi_arid(m_axi_arid), .m_axi_araddr(m_axi_araddr),
        .m_axi_arlen(m_axi_arlen), .m_axi_arsize(m_axi_arsize), .m_axi_arburst(m_axi_arburst),
        .m_axi_arlock(m_axi_arlock), .m_axi_arcache(m_axi_arcache), .m_axi_arprot(m_axi_arprot),
        .m_axi_arvalid(m_axi_arvalid), .m_axi_arready(m_axi_arready), .m_axi_rid(m_axi_rid),
        .m_axi_rdata(m_axi_rdata), .m_axi_rresp(m_axi_rresp), .m_axi_rlast(m_axi_rlast),
        .m_axi_rvalid(dut_rvalid), .m_axi_rready(m_axi_rready)
    );

`ifdef FIFO_PATH
    // The real command ingress of the EF image: GP1 (AXI3, FCLK1 25 MHz)
    // -> ps7_0_axi_periph -> M07 RasterIX CSR / M08 axi_fifo_mm_s registers
    // (AXI4-Lite) / M09 axi_fifo_mm_s TDFD data window (AXI4) -> TX stream,
    // generated from zz9000_project.tcl by fifo_path/fifo_path.tcl.
    // The GP1 master replays <scene>.fifo, the packets rix_drv.c commits,
    // as FIFO_TRANSPORT=mmio (single INCR stores to the data window, each
    // waiting for its response like strongly-ordered CPU stores), pl330 (the
    // firmware's PL330 program: CPU header stores, then 16-beat INCR bursts
    // of 4-byte beats, each from the window base, posted, then the DMAWMB
    // wait) or pl330-early (the pre-fix completion race: TLF written before
    // the DMA payload).
    localparam [31:0] GP_CSR = 32'h83c6_0000;
    localparam [31:0] GP_FIFO = 32'h83c7_0000;
    localparam [31:0] GP_FIFO_DATA = 32'h83c8_0000;
    localparam [31:0] FIFO_ISR = 32'h00;
    localparam [31:0] FIFO_TDFR = 32'h08;
    localparam [31:0] FIFO_TDFV = 32'h0c;
    localparam [31:0] FIFO_TLF = 32'h14;
    localparam [31:0] FIFO_ISR_TSE = 32'h0200_0000;
    localparam [31:0] FIFO_ISR_ERRORS = 32'h1200_0000;
    localparam [31:0] FIFO_IER = 32'h04;
    localparam [31:0] FIFO_ISR_TFPE = 32'h0020_0000;
    // The interrupt line of gpu_cmd_fifo (axi_fifo_mm_s), exported by
    // fifo_path.tcl as the BD port fifo_irq and wired to xlconcat_0/In3
    // (IRQ 64) in the real design.
    wire fifo_irq;
    reg fifo_irq_seen;
    integer fifo_irq_mode;
    always @(posedge clk)
        if (resetn && fifo_irq && !fifo_irq_seen) fifo_irq_seen <= 1'b1;
    localparam [1:0] BURST_INCR = 2'b01;
    localparam integer FIFO_TRACE_WORDS = 65536;
    localparam integer FIFO_TRACE_PACKETS = 1024;
    // The feed API caps a packet at 1,024 payload words plus the two
    // DSE header words.
    localparam integer RIX_PACKET_BEATS = 1026;

    reg gp_clk;
    reg gp_resetn;
    always #20 gp_clk = ~gp_clk;

    reg [31:0] gp_awaddr;
    reg [3:0] gp_awlen;
    reg [1:0] gp_awburst;
    reg gp_awvalid;
    wire gp_awready;
    reg [31:0] gp_wdata;
    reg gp_wlast;
    reg gp_wvalid;
    wire gp_wready;
    wire [11:0] gp_bid;
    wire [1:0] gp_bresp;
    wire gp_bvalid;
    reg [31:0] gp_araddr;
    reg gp_arvalid;
    wire gp_arready;
    wire [11:0] gp_rid;
    wire [31:0] gp_rdata;
    wire [1:0] gp_rresp;
    wire gp_rlast;
    wire gp_rvalid;
    integer gp_writes_issued;
    integer gp_writes_done;

    reg [31:0] fifo_words [0:FIFO_TRACE_WORDS-1];
    integer fifo_packet_words [0:FIFO_TRACE_PACKETS-1];
    integer fifo_packet_dma_first [0:FIFO_TRACE_PACKETS-1];
    integer fifo_packet_dma_words [0:FIFO_TRACE_PACKETS-1];
    integer fifo_packets;
    integer fifo_total_words;
    integer fifo_stream_beats;
    integer fifo_stream_packet;
    integer fifo_packet_end;
    reg [8*16-1:0] fifo_transport;
    reg [8*512-1:0] fifo_file;

`define FIFO_PATH_TIE_LITE(p) \
        .p``_awready(1'b0), .p``_wready(1'b0), .p``_bresp(2'b00), .p``_bvalid(1'b0), \
        .p``_arready(1'b0), .p``_rdata(32'h0), .p``_rresp(2'b00), .p``_rvalid(1'b0)

    rix_fifo_path_wrapper fifo_path (
        .gp_aclk(gp_clk), .gp_aresetn(gp_resetn), .rix_aclk(clk), .rix_aresetn(resetn),
        .S_AXI_GP1_awid(12'h000), .S_AXI_GP1_awaddr(gp_awaddr), .S_AXI_GP1_awlen(gp_awlen),
        .S_AXI_GP1_awsize(3'd2), .S_AXI_GP1_awburst(gp_awburst), .S_AXI_GP1_awlock(2'b00),
        .S_AXI_GP1_awcache(4'b0000), .S_AXI_GP1_awprot(3'b000), .S_AXI_GP1_awqos(4'h0),
        .S_AXI_GP1_awvalid(gp_awvalid), .S_AXI_GP1_awready(gp_awready),
        .S_AXI_GP1_wid(12'h000), .S_AXI_GP1_wdata(gp_wdata), .S_AXI_GP1_wstrb(4'hf),
        .S_AXI_GP1_wlast(gp_wlast), .S_AXI_GP1_wvalid(gp_wvalid), .S_AXI_GP1_wready(gp_wready),
        .S_AXI_GP1_bid(gp_bid), .S_AXI_GP1_bresp(gp_bresp), .S_AXI_GP1_bvalid(gp_bvalid),
        .S_AXI_GP1_bready(1'b1),
        .S_AXI_GP1_arid(12'h000), .S_AXI_GP1_araddr(gp_araddr), .S_AXI_GP1_arlen(4'h0),
        .S_AXI_GP1_arsize(3'd2), .S_AXI_GP1_arburst(BURST_INCR), .S_AXI_GP1_arlock(2'b00),
        .S_AXI_GP1_arcache(4'b0000), .S_AXI_GP1_arprot(3'b000), .S_AXI_GP1_arqos(4'h0),
        .S_AXI_GP1_arvalid(gp_arvalid), .S_AXI_GP1_arready(gp_arready),
        .S_AXI_GP1_rid(gp_rid), .S_AXI_GP1_rdata(gp_rdata), .S_AXI_GP1_rresp(gp_rresp),
        .S_AXI_GP1_rlast(gp_rlast), .S_AXI_GP1_rvalid(gp_rvalid), .S_AXI_GP1_rready(1'b1),
        `FIFO_PATH_TIE_LITE(M00_AXI), `FIFO_PATH_TIE_LITE(M01_AXI),
        `FIFO_PATH_TIE_LITE(M02_AXI), `FIFO_PATH_TIE_LITE(M03_AXI),
        `FIFO_PATH_TIE_LITE(M04_AXI), `FIFO_PATH_TIE_LITE(M05_AXI),
        `FIFO_PATH_TIE_LITE(M06_AXI),
        .M07_AXI_awaddr(s_axi_awaddr), .M07_AXI_awprot(s_axi_awprot),
        .M07_AXI_awvalid(s_axi_awvalid), .M07_AXI_awready(s_axi_awready),
        .M07_AXI_wdata(s_axi_wdata), .M07_AXI_wstrb(s_axi_wstrb),
        .M07_AXI_wvalid(s_axi_wvalid), .M07_AXI_wready(s_axi_wready),
        .M07_AXI_bresp(s_axi_bresp), .M07_AXI_bvalid(s_axi_bvalid), .M07_AXI_bready(s_axi_bready),
        .M07_AXI_araddr(s_axi_araddr), .M07_AXI_arprot(s_axi_arprot),
        .M07_AXI_arvalid(s_axi_arvalid), .M07_AXI_arready(s_axi_arready),
        .M07_AXI_rdata(s_axi_rdata), .M07_AXI_rresp(s_axi_rresp),
        .M07_AXI_rvalid(s_axi_rvalid), .M07_AXI_rready(s_axi_rready),
        .M_AXIS_CMD_tdata(s_cmd_axis_tdata), .M_AXIS_CMD_tlast(s_cmd_axis_tlast),
        .M_AXIS_CMD_tvalid(s_cmd_axis_tvalid), .M_AXIS_CMD_tready(s_cmd_axis_tready),
        .fifo_irq(fifo_irq)
    );

    always @(posedge gp_clk) begin
        if (gp_resetn && gp_bvalid) begin
            if (gp_bresp != 2'b00) $fatal(1, "FIFO_PATH GP1 write response %0d", gp_bresp);
            gp_writes_done = gp_writes_done + 1;
        end
    end

    // Every accepted stream beat must be the next committed TDFD word, with
    // TLAST exactly on each packet's final word.  The first packet with a
    // PL330 payload is printed as streamed (FIFO_PATH_PACKET).
    reg [31:0] fifo_observed [0:RIX_PACKET_BEATS-1];
    integer fifo_observed_count;
    integer fifo_packet_shown;
    integer k_show;
    always @(posedge clk) begin
        if (resetn && s_cmd_axis_tvalid && s_cmd_axis_tready) begin
            if (fifo_stream_beats >= fifo_total_words)
                $fatal(1, "FIFO_PATH stream beat %0d beyond the %0d committed words",
                       fifo_stream_beats, fifo_total_words);
            if (s_cmd_axis_tdata !== fifo_words[fifo_stream_beats])
                $fatal(1, "FIFO_PATH stream word %0d is %08x, committed %08x",
                       fifo_stream_beats, s_cmd_axis_tdata, fifo_words[fifo_stream_beats]);
            if (s_cmd_axis_tlast !== (fifo_stream_beats == fifo_packet_end))
                $fatal(1, "FIFO_PATH stream word %0d has TLAST=%b", fifo_stream_beats,
                       s_cmd_axis_tlast);
            if (fifo_observed_count < RIX_PACKET_BEATS)
                fifo_observed[fifo_observed_count] = s_cmd_axis_tdata;
            fifo_observed_count = fifo_observed_count + 1;
            if (fifo_stream_beats == fifo_packet_end) begin
                if (!fifo_packet_shown && fifo_packet_dma_words[fifo_stream_packet] != 0) begin
                    fifo_packet_shown = 1;
                    $write("FIFO_PATH_PACKET packet=%0d words=%0d dma_first=%0d dma_words=%0d tlast_at=%0d:",
                           fifo_stream_packet, fifo_observed_count,
                           fifo_packet_dma_first[fifo_stream_packet],
                           fifo_packet_dma_words[fifo_stream_packet], fifo_observed_count - 1);
                    for (k_show = 0; k_show < fifo_observed_count; k_show = k_show + 1)
                        $write(" %08x", fifo_observed[k_show]);
                    $write("\n");
                end
                fifo_observed_count = 0;
                fifo_stream_packet = fifo_stream_packet + 1;
                if (fifo_stream_packet < fifo_packets)
                    fifo_packet_end = fifo_packet_end + fifo_packet_words[fifo_stream_packet];
            end
            fifo_stream_beats = fifo_stream_beats + 1;
        end
    end

    // The FIFO's AXI4 data interface (S_AXI_FULL, behind GP1 M09) decodes
    // TDFD by an exact AWADDR compare with C_AXI4_BASEADDR and supports INCR
    // bursts only (PG080), so every write must start at the window base as
    // an INCR burst of 4-byte beats.  A write elsewhere is never accepted, so
    // it is checked when presented rather than when accepted.  The probes are
    // the block design's Verilog M09 nets (the FIFO itself is VHDL).
`define FIFO_PATH_M09(sig) fifo_path.rix_fifo_path_i.ps7_0_axi_periph_M09_AXI_``sig
    integer fifo_axi4_bursts;
    integer fifo_axi4_beats;
    integer fifo_axi4_len [1:16];
    always @(posedge clk) begin
        if (resetn && `FIFO_PATH_M09(AWVALID)) begin
            if (`FIFO_PATH_M09(AWADDR) !== GP_FIFO_DATA ||
                `FIFO_PATH_M09(AWBURST) !== BURST_INCR ||
                `FIFO_PATH_M09(AWSIZE) !== 3'd2 ||
                `FIFO_PATH_M09(AWLEN) > 8'd15)
                $fatal(1, "FIFO_PATH S_AXI_FULL write addr=%08x burst=%0d size=%0d len=%0d",
                       `FIFO_PATH_M09(AWADDR), `FIFO_PATH_M09(AWBURST),
                       `FIFO_PATH_M09(AWSIZE), `FIFO_PATH_M09(AWLEN));
            if (`FIFO_PATH_M09(AWREADY)) begin
                fifo_axi4_bursts = fifo_axi4_bursts + 1;
                fifo_axi4_len[`FIFO_PATH_M09(AWLEN) + 1] =
                    fifo_axi4_len[`FIFO_PATH_M09(AWLEN) + 1] + 1;
            end
        end
        if (resetn && `FIFO_PATH_M09(WVALID) && `FIFO_PATH_M09(WREADY))
            fifo_axi4_beats = fifo_axi4_beats + 1;
    end
    task fifo_axi4_report;
        integer len;
        begin
            if (fifo_axi4_beats != fifo_total_words)
                $fatal(1, "FIFO_PATH S_AXI_FULL took %0d beats for %0d committed words",
                       fifo_axi4_beats, fifo_total_words);
            $write("FIFO_PATH_AXI4 bursts=%0d beats=%0d by_length:", fifo_axi4_bursts, fifo_axi4_beats);
            for (len = 1; len <= 16; len = len + 1)
                if (fifo_axi4_len[len] != 0) $write(" %0dx%0d", len, fifo_axi4_len[len]);
            $write("\n");
            if (fifo_transport == "pl330" && fifo_axi4_len[16] == 0)
                $fatal(1, "FIFO_PATH pl330 replay produced no 16-beat burst");
        end
    endtask

    task load_fifo_trace;
        input [8*512-1:0] name;
        integer fd, k, words, first, dma;
        reg [31:0] value;
        begin
            fd = $fopen(name, "r");
            if (fd == 0) $fatal(1, "cannot open FIFO trace %0s", name);
            fifo_packets = 0;
            fifo_total_words = 0;
            while ($fscanf(fd, " P %d %d %d", words, first, dma) == 3) begin
                if ((fifo_packets >= FIFO_TRACE_PACKETS) ||
                    (fifo_total_words + words > FIFO_TRACE_WORDS))
                    $fatal(1, "FIFO trace %0s is too large", name);
                if (fifo_transport == "memfetch" && words != 2)
                    $fatal(1, "memfetch FIFO packet %0d has %0d words; TLF must be 8 bytes",
                           fifo_packets, words);
                fifo_packet_words[fifo_packets] = words;
                fifo_packet_dma_first[fifo_packets] = first;
                fifo_packet_dma_words[fifo_packets] = dma;
                for (k = 0; k < words; k = k + 1) begin
                    if ($fscanf(fd, " %h", value) != 1)
                        $fatal(1, "FIFO trace %0s packet %0d is truncated", name, fifo_packets);
                    fifo_words[fifo_total_words + k] = value;
                end
                fifo_total_words = fifo_total_words + words;
                fifo_packets = fifo_packets + 1;
            end
            $fclose(fd);
            if (fifo_packets == 0) $fatal(1, "FIFO trace %0s holds no packets", name);
            fifo_stream_beats = 0;
            fifo_stream_packet = 0;
            fifo_packet_end = fifo_packet_words[0] - 1;
            fifo_observed_count = 0;
            fifo_packet_shown = 0;
            fifo_axi4_bursts = 0;
            fifo_axi4_beats = 0;
            for (k = 1; k <= 16; k = k + 1) fifo_axi4_len[k] = 0;
        end
    endtask

    // One AXI3 write on GP1: `beats` words from fifo_words[first...], or
    // `value` when first < 0.  AW and W proceed independently; the response
    // is counted by the B monitor.
    task gp_write;
        input [31:0] addr;
        input [1:0] burst;
        input integer beats;
        input integer first;
        input [31:0] value;
        integer n;
        begin
            @(posedge gp_clk);
            gp_awaddr <= addr;
            gp_awlen <= beats - 1;
            gp_awburst <= burst;
            gp_awvalid <= 1;
            fork
                begin
                    do @(posedge gp_clk); while (!gp_awready);
                    gp_awvalid <= 0;
                end
                begin
                    for (n = 0; n < beats; n = n + 1) begin
                        gp_wdata <= (first < 0) ? value : fifo_words[first + n];
                        gp_wlast <= (n == beats - 1);
                        gp_wvalid <= 1;
                        do @(posedge gp_clk); while (!gp_wready);
                    end
                    gp_wvalid <= 0;
                    gp_wlast <= 0;
                end
            join
            gp_writes_issued = gp_writes_issued + 1;
        end
    endtask
    task gp_wait_writes;
        begin
            while (gp_writes_done != gp_writes_issued) @(posedge gp_clk);
        end
    endtask
    task gp_store;
        input [31:0] addr;
        input [31:0] value;
        begin
            gp_write(addr, BURST_INCR, 1, -1, value);
            gp_wait_writes;
        end
    endtask
    task gp_read;
        input [31:0] addr;
        output [31:0] data;
        begin
            @(posedge gp_clk);
            gp_araddr <= addr;
            gp_arvalid <= 1;
            do @(posedge gp_clk); while (!gp_arready);
            gp_arvalid <= 0;
            while (!gp_rvalid) @(posedge gp_clk);
            if (gp_rresp != 2'b00) $fatal(1, "FIFO_PATH GP1 read response %0d at %08x", gp_rresp, addr);
            data = gp_rdata;
        end
    endtask
    // The payload the firmware hands to its PL330 callback, as its program
    // stores it: 16-beat INCR bursts of 4-byte beats (a shorter tail), DAR
    // reloaded to the data window base before each, all posted.
    task fifo_dma;
        input integer first;
        input integer words;
        integer n, beats;
        begin
            n = 0;
            while (n < words) begin
                beats = (words - n) < 16 ? (words - n) : 16;
                gp_write(GP_FIFO_DATA, BURST_INCR, beats, first + n, 0);
                n = n + beats;
            end
            gp_wait_writes;
        end
    endtask
    // rix_drv_enable: discard staged words, clear sticky errors.
    task fifo_enable;
        reg [31:0] isr;
        begin
            gp_store(GP_FIFO | FIFO_TDFR, 32'h0000_00a5);
            gp_read(GP_FIFO | FIFO_ISR, isr);
            if ((isr & FIFO_ISR_ERRORS) != 0) gp_store(GP_FIFO | FIFO_ISR, isr & FIFO_ISR_ERRORS);
        end
    endtask

    // Directed FIFO interrupt check (run_fifo_path.bat transport "irq"):
    // with IER = 0 the interrupt line stays low even while ISR.TFPE is set;
    // with IER.TFPE enabled the line rises exactly when the TX FIFO drains
    // back to the 1024-word programmable-empty threshold (occupancy falls to
    // <= 1024 of the 4096-word FIFO); a W1C of ISR.TFPE clears the line.
    // The check first enables the engine (CSR 0x0008) and then stages a
    // 3520-word DSE packet of OP_NOP_STREAM words (the parser consumes
    // each NOP in ~2 cycles), so the occupancy crosses the threshold in
    // both directions quickly without framebuffer traffic.
    task fifo_irq_check;
        integer n, words, fill, i, guard;
        reg [31:0] isr, tdfv, full_vacancy, tdfv_rise;
        begin
            axi_write(16'h0008, color_byte_swap ? 3'b101 : 3'b001);
            words = fifo_packet_words[0];
            fill = 3520;
            if (words <= 0 || fill >= FIFO_TRACE_WORDS)
                $fatal(1, "FIFO_IRQ cannot build a %0d-word packet", fill);
            // Synthetic NOP filler: a DSE buffer of repeated OP_NOP_STREAM
            // words (0x00000000) so the parser consumes each word in ~2 cycles
            // and the occupancy crosses the 1024-word threshold quickly without
            // memory or framebuffer traffic.
            fifo_words[0] = 32'h9000_0000 | ((fill - 2) * 4);
            fifo_words[1] = 32'h0000_0000;
            for (i = 2; i < fill; i = i + 1) begin
                fifo_words[i] = 32'h0000_0000;
            end
            for (i = 0; i < fill; i = i + 1) begin
                fifo_words[fill + i] = fifo_words[i];
            end
            fifo_total_words = fill * 2;
            fifo_packet_words[0] = fill;
            fifo_packet_words[1] = fill;
            fifo_packets = 2;
            fifo_packet_end = fill - 1;

            gp_read(GP_FIFO | FIFO_TDFV, full_vacancy);
            // Phase 1: IER = 0 (reset value) must mask a latched TFPE.
            gp_read(GP_FIFO | FIFO_ISR, isr);
            if (fifo_irq)
                $fatal(1, "FIFO_IRQ line high before any IER write");
            for (n = 0; n < fill; n = n + 1) begin
                gp_read(GP_FIFO | FIFO_TDFV, tdfv);
                while (tdfv < 1) gp_read(GP_FIFO | FIFO_TDFV, tdfv);
                gp_write(GP_FIFO_DATA, BURST_INCR, 1, n, 0);
            end
            gp_wait_writes;
            gp_read(GP_FIFO | FIFO_TDFV, tdfv);
            if (tdfv >= full_vacancy - 1024)
                $fatal(1, "FIFO_IRQ staging left vacancy %0d: occupancy never exceeded the 1024-word threshold", tdfv);
            $display("FIFO_IRQ staged=%0d words, vacancy=%0d of %0d, line=%b (IER=0)",
                     fill, tdfv, full_vacancy, fifo_irq);
            gp_store(GP_FIFO | FIFO_TLF, fill * 4);
            fifo_irq_seen = 0;
            guard = 0;
            isr = 0;
            while (((isr & FIFO_ISR_TFPE) == 0) && (guard < poll_limit)) begin
                gp_read(GP_FIFO | FIFO_ISR, isr);
                if (fifo_irq)
                    $fatal(1, "FIFO_IRQ line rose while IER=0 masks TFPE");
                guard = guard + 1;
            end
            if ((isr & FIFO_ISR_TFPE) == 0)
                $fatal(1, "FIFO_IRQ ISR.TFPE never latched while the FIFO drained");
            $display("FIFO_IRQ masked: ISR.TFPE latched (%08x) and the line stayed %b",
                     isr, fifo_irq);
            gp_store(GP_FIFO | FIFO_ISR, FIFO_ISR_TFPE);
            repeat (8) @(posedge clk);
            if (fifo_irq)
                $fatal(1, "FIFO_IRQ line high after W1C with IER=0");
            // Wait for Phase 1 to finish draining so Phase 2 starts with an empty FIFO
            guard = 0;
            tdfv = 0;
            while ((tdfv < full_vacancy) && (guard < poll_limit)) begin
                gp_read(GP_FIFO | FIFO_TDFV, tdfv);
                guard = guard + 1;
            end

            // Phase 2: unmask TFPE, re-cross the threshold and watch the
            // line rise exactly at the 1024-word boundary.
            gp_read(GP_FIFO | FIFO_ISR, isr);
            if ((isr & FIFO_ISR_TFPE) != 0)
                $fatal(1, "FIFO_IRQ TFPE relatched without a threshold crossing");
            gp_store(GP_FIFO | FIFO_IER, FIFO_ISR_TFPE);
            repeat (8) @(posedge clk);
            if (fifo_irq)
                $fatal(1, "FIFO_IRQ line high with TFPE clear");
            for (n = 0; n < fill; n = n + 1) begin
                gp_read(GP_FIFO | FIFO_TDFV, tdfv);
                while (tdfv < 1) gp_read(GP_FIFO | FIFO_TDFV, tdfv);
                gp_write(GP_FIFO_DATA, BURST_INCR, 1, n, 0);
            end
            gp_wait_writes;
            gp_store(GP_FIFO | FIFO_TLF, fill * 4);
            fifo_irq_seen = 0;
            guard = 0;
            while (!fifo_irq_seen && (guard < poll_limit)) begin
                @(posedge clk);
                guard = guard + 1;
            end
            if (!fifo_irq_seen)
                $fatal(1, "FIFO_IRQ line never rose with IER.TFPE set");
            gp_read(GP_FIFO | FIFO_TDFV, tdfv_rise);
            gp_read(GP_FIFO | FIFO_ISR, isr);
            if ((isr & FIFO_ISR_TFPE) == 0)
                $fatal(1, "FIFO_IRQ line rose without ISR.TFPE set");
            if (!((tdfv_rise >= (full_vacancy - 1024) && tdfv_rise <= (full_vacancy - 1024 + 70)) ||
                  (tdfv_rise >= (32'd1024 - 70) && tdfv_rise <= (32'd1024 + 70))))
                $fatal(1, "FIFO_IRQ rise at vacancy %0d: not at the 1024-word threshold (window [%0d..%0d] or [%0d..%0d])",
                       tdfv_rise, full_vacancy - 1024, full_vacancy - 1024 + 70,
                       32'd1024 - 70, 32'd1024 + 70);
            $display("FIFO_IRQ unmasked: line rose at vacancy=%0d (occupancy %0d of %0d), ISR=%08x",
                     tdfv_rise, full_vacancy - tdfv_rise, full_vacancy, isr);
            gp_store(GP_FIFO | FIFO_ISR, FIFO_ISR_TFPE);
            repeat (8) @(posedge clk);
            if (fifo_irq)
                $fatal(1, "FIFO_IRQ line did not clear on the ISR.TFPE W1C");
            $display("PASS scene=%0s fifo irq: IER=0 masks TFPE, IER.TFPE rises at the 1024-word threshold, W1C clears", scene);
            $finish;
        end
    endtask
`endif

    reg [7:0] memory [0:MEM_BYTES-1];
    reg [7:0] color_memory [0:MINIGL_COLOR_MEMORY_BYTES-1];
    reg [7:0] depth_memory [0:MINIGL_DEPTH_MEMORY_BYTES-1];
    reg [7:0] texture_memory [0:TEXTURE_POOL_BYTES-1];
    reg [31:0] command_words [0:262143];
    reg [7:0] texture_bytes [0:TEXTURE_BYTES-1];
    integer memfetch;
    integer memfetch_ar_count;
    integer i;
    reg color_byte_swap;
    integer latency;
    integer cycle_count;
    integer trace_pipeline;
    reg [31:0] cmd_read_addr;
    integer cmd_read_left;
    integer cmd_read_delay;
    reg cmd_read_active;
    reg [31:0] render_read_addr;
    integer render_read_left;
    integer render_read_delay;
    reg render_read_active;
    reg [5:0] render_read_id;
    reg [2:0] render_read_size;
    reg [31:0] write_addr;
    integer write_left;
    reg [31:0] write_step;
    reg write_active;
    reg write_error;
    reg [5:0] write_id;
    // Shared HP-port model (SHARED=1): accepted renderer read addresses wait
    // in one bounded queue that feeds ONE response stream.  Beats of a burst
    // are never interleaved with another burst, so a crossbar port that
    // withholds RREADY blocks every response queued behind it -- the PS7 HP
    // AFI/interconnect head-of-line hazard.  RAND_SEED=n (n != 0) adds
    // 0..RAND_LATENCY extra cycles before every beat and serves next the
    // oldest request carrying the ID of a randomly chosen queued request, so
    // responses with different IDs are reordered as AXI permits while
    // same-ID order is kept.  SHARED=0 (default) keeps the one-transaction
    // separate model.
    integer shared_channel;
    integer rand_seed;
    integer rand_latency;
    integer rand_pick;
    // Seeded LCG owned by the shared read model's process ($urandom streams
    // are per process, so a seed applied in the initial block would not
    // reach it).
    reg [31:0] rand_state;
    integer shared_sel;
    integer shared_served;
    integer shared_reordered;
    integer shared_pop;
    integer shared_k;
    reg [31:0] shared_q_addr [0:31];
    integer shared_q_len [0:31];
    reg [5:0] shared_q_id [0:31];
    reg [2:0] shared_q_size [0:31];
    integer shared_q_count;
    reg shared_active;
    reg [31:0] shared_addr;
    integer shared_left;
    integer shared_delay;
    reg [5:0] shared_id;
    reg [2:0] shared_size;

    function [15:0] rand_next;
        input integer dummy;
        begin
            rand_state = rand_state * 32'd1664525 + 32'd1013904223;
            rand_next = rand_state[31:16];
        end
    endfunction

    function integer beat_latency;
        input integer dummy;
        begin
            beat_latency = latency;
            if (rand_seed != 0)
                beat_latency = latency + (rand_next(0) % (rand_latency + 1));
        end
    endfunction

    function [7:0] byte_at;
        input [31:0] address;
        begin
            if ((address >= MINIGL_COLOR_ADDR) && (address < MINIGL_COLOR_ADDR + MINIGL_COLOR_MEMORY_BYTES))
                byte_at = color_memory[address - MINIGL_COLOR_ADDR];
            else if ((address >= MINIGL_DEPTH_ADDR) && (address < MINIGL_DEPTH_ADDR + MINIGL_DEPTH_MEMORY_BYTES))
                byte_at = depth_memory[address - MINIGL_DEPTH_ADDR];
            else if ((address >= MINIGL_TEXTURE_ADDR) && (address < MINIGL_TEXTURE_ADDR + TEXTURE_POOL_BYTES))
                byte_at = texture_memory[address - MINIGL_TEXTURE_ADDR];
            else if (address < MEM_BYTES)
                byte_at = memory[address];
            else
                byte_at = 8'h00;
        end
    endfunction
    function [15:0] color_pixel_at;
        input [31:0] address;
        begin
            color_pixel_at = {byte_at(address + 1), byte_at(address)};
            if (color_byte_swap)
                color_pixel_at = {color_pixel_at[7:0], color_pixel_at[15:8]};
        end
    endfunction
    function address_mapped;
        input [31:0] address;
        begin
            address_mapped = ((address >= MINIGL_COLOR_ADDR) &&
                              (address < MINIGL_COLOR_ADDR + MINIGL_COLOR_MEMORY_BYTES)) ||
                             ((address >= MINIGL_DEPTH_ADDR) &&
                              (address < MINIGL_DEPTH_ADDR + MINIGL_DEPTH_MEMORY_BYTES)) ||
                             ((address >= MINIGL_TEXTURE_ADDR) &&
                              (address < MINIGL_TEXTURE_ADDR + TEXTURE_POOL_BYTES)) ||
                             (address < MEM_BYTES);
        end
    endfunction

    function write_word_mapped;
        input [31:0] address;
        input [3:0] strobe;
        begin
            write_word_mapped = ((!strobe[0] || address_mapped(address)) &&
                                 (!strobe[1] || address_mapped(address + 1)) &&
                                 (!strobe[2] || address_mapped(address + 2)) &&
                                 (!strobe[3] || address_mapped(address + 3)));
        end
    endfunction

    task write_byte;
        input [31:0] address;
        input [7:0] value;
        begin
            if ((address >= MINIGL_COLOR_ADDR) && (address < MINIGL_COLOR_ADDR + MINIGL_COLOR_MEMORY_BYTES))
                color_memory[address - MINIGL_COLOR_ADDR] = value;
            else if ((address >= MINIGL_DEPTH_ADDR) && (address < MINIGL_DEPTH_ADDR + MINIGL_DEPTH_MEMORY_BYTES))
                depth_memory[address - MINIGL_DEPTH_ADDR] = value;
            else if ((address >= MINIGL_TEXTURE_ADDR) && (address < MINIGL_TEXTURE_ADDR + TEXTURE_POOL_BYTES))
                texture_memory[address - MINIGL_TEXTURE_ADDR] = value;
            else if (address < MEM_BYTES)
                memory[address] = value;
        end
    endtask
    function [31:0] word_at;
        input [31:0] address;
        begin
            word_at = {byte_at(address + 3), byte_at(address + 2), byte_at(address + 1), byte_at(address)};
        end
    endfunction
    function [63:0] dword_at;
        input [31:0] address;
        begin
            dword_at = {word_at(address + 4), word_at(address)};
        end
    endfunction

    function [7:0] stencil_test_seed(input integer pixel);
        stencil_test_seed = pixel[0] ? 8'ha6 : 8'ha5;
    endfunction

    function [7:0] stencil_depth_seed(input integer offset);
        stencil_depth_seed = 8'h69 + offset[7:0] * 8'd29;
    endfunction

    task seed_stencil_mask_scene;
        integer pixel, offset;
        begin
            for (pixel = 0; pixel < STENCIL_TEST_PIXELS; pixel = pixel + 1) begin
                write_byte(STENCIL_TEST_ADDR + pixel, stencil_test_seed(pixel));
                write_byte(STENCIL_FULL_ADDR + pixel, 8'hbc);
                write_byte(COLOR_ADDR + 2 * pixel, STENCIL_TEST_COLOR[7:0]);
                write_byte(COLOR_ADDR + 2 * pixel + 1, STENCIL_TEST_COLOR[15:8]);
            end
            for (offset = 0; offset < 4 * STENCIL_TEST_PIXELS; offset = offset + 1)
                write_byte(STENCIL_TEST_DEPTH + offset, stencil_depth_seed(offset));
            write_byte(STENCIL_TEST_ADDR - 1, 8'h7d);
            write_byte(STENCIL_TEST_ADDR + STENCIL_TEST_PIXELS, 8'he3);
            write_byte(STENCIL_FULL_ADDR - 1, 8'hb4);
            write_byte(STENCIL_FULL_ADDR + STENCIL_TEST_PIXELS, 8'h5c);
        end
    endtask

    function stencil_burst_in_bounds(input [31:0] first, input [7:0] len);
        reg [31:0] end_addr;
        begin
            end_addr = first + 8 * (len + 1);
            stencil_burst_in_bounds = first[2:0] == 0 &&
                ((first >= STENCIL_TEST_ADDR && end_addr <= STENCIL_TEST_ADDR + STENCIL_TEST_PIXELS && end_addr > first) ||
                 (first >= STENCIL_FULL_ADDR && end_addr <= STENCIL_FULL_ADDR + STENCIL_TEST_PIXELS && end_addr > first));
        end
    endfunction

    // A passive monitor only: the normal DDR scheduler can serve reads
    // independently of writes, including writes buffered inside the DUT.
    always @(posedge clk) begin
        if (resetn && stencil_mask_probe && m_axi_arvalid && m_axi_arready && m_axi_arid[5:3] == 3'd3) begin
            if (m_axi_arsize != 3 || m_axi_arburst != 1 || !stencil_burst_in_bounds(m_axi_araddr, m_axi_arlen))
                $fatal(1, "stencil AR outside target or malformed: %08x len=%0d size=%0d burst=%0d",
                       m_axi_araddr, m_axi_arlen, m_axi_arsize, m_axi_arburst);
            stencil_ar_count = stencil_ar_count + 1;
        end
        if (resetn && stencil_mask_probe && m_axi_awvalid && m_axi_awready && m_axi_awid[5:3] == 3'd3) begin
            if (m_axi_awsize != 3 || m_axi_awburst != 1 || !stencil_burst_in_bounds(m_axi_awaddr, m_axi_awlen))
                $fatal(1, "stencil AW outside target or malformed: %08x len=%0d size=%0d burst=%0d",
                       m_axi_awaddr, m_axi_awlen, m_axi_awsize, m_axi_awburst);
            stencil_aw_count = stencil_aw_count + 1;
        end
    end

    task check_stencil_mask_scene;
        integer x, y, pixel, offset;
        reg [7:0] expected;
        reg [15:0] rgb565;
        begin
            $display("STENCIL_AXI writes=%0d reads=%0d", stencil_aw_count, stencil_ar_count);
            if (stencil_aw_count == 0 || stencil_ar_count == 0)
                $fatal(1, "stencil produced no DDR writes or reads");
            for (y = 0; y < STENCIL_TEST_HEIGHT; y = y + 1) begin
                for (x = 0; x < STENCIL_TEST_WIDTH; x = x + 1) begin
                    pixel = (STENCIL_TEST_HEIGHT - 1 - y) * STENCIL_TEST_WIDTH + x;
                    if (byte_at(STENCIL_FULL_ADDR + pixel) !== 8'h09)
                        $fatal(1, "full-scissor clear (%0d,%0d): got %02x expected 09",
                               x, y, byte_at(STENCIL_FULL_ADDR + pixel));

                    // Literal final bytes, including lane padding. No mask
                    // formula shared with the command generator or DUT.
                    expected = stencil_test_seed(pixel);
                    rgb565 = STENCIL_TEST_COLOR;
                    if (x >= 21 && x < 29 && y >= 11 && y < 14)
                        expected = 8'h03; // Full mask, unaligned scissor.
                    if (x >= 5 && x < 15 && y >= 4 && y < 10)
                        expected = x[0] ? 8'h0c : 8'h0d; // Partial mask on the seeded lanes.
                    if (y == 9) begin
                        case (x)
                            9:  expected = 8'h0d; // Overlapping second clear, no fragment.
                            10: expected = 8'h08; // Stencil fail; color unchanged.
                            11: expected = 8'h0a; // Depth fail; color unchanged.
                            12: begin expected = 8'h0b; rgb565 = 16'h07e0; end // Depth pass.
                            13: begin expected = 8'h0f; rgb565 = 16'h001f; end // Read after draw/clear.
                            15: begin expected = 8'h0c; rgb565 = 16'hffff; end // Six back-to-back INCR triangles on 0xa6.
                            16: begin expected = 8'h0b; rgb565 = 16'hffff; end // Six back-to-back INCR triangles on 0xa5.
                            default: ;
                        endcase
                    end
                    if (byte_at(STENCIL_TEST_ADDR + pixel) !== expected ||
                        color_pixel_at(COLOR_ADDR + 2 * pixel) !== rgb565)
                        $fatal(1, "mask scene (%0d,%0d): stencil=%02x expected=%02x color=%04x expected=%04x",
                               x, y, byte_at(STENCIL_TEST_ADDR + pixel), expected,
                               color_pixel_at(COLOR_ADDR + 2 * pixel), rgb565);
                end
            end
            for (offset = 0; offset < 4 * STENCIL_TEST_PIXELS; offset = offset + 1)
                if (byte_at(STENCIL_TEST_DEPTH + offset) !== stencil_depth_seed(offset))
                    $fatal(1, "stencil corrupted depth at byte %0d: got %02x expected %02x",
                           offset, byte_at(STENCIL_TEST_DEPTH + offset), stencil_depth_seed(offset));
            if (byte_at(STENCIL_TEST_ADDR - 1) !== 8'h7d ||
                byte_at(STENCIL_TEST_ADDR + STENCIL_TEST_PIXELS) !== 8'he3 ||
                byte_at(STENCIL_FULL_ADDR - 1) !== 8'hb4 ||
                byte_at(STENCIL_FULL_ADDR + STENCIL_TEST_PIXELS) !== 8'h5c)
                $fatal(1, "stencil overwrote neighboring DDR");
            $display("PASS scene=ef-stencil-mask (literal stencil/color/depth DDR and guard bytes)");
        end
    endtask

    // The model accepts one transaction on each read path and one renderer
    // write burst.  READY is periodically withdrawn to exercise all wrappers.
    // In shared mode one bounded queue serves both read masters so address
    // requests stay realistic while the data stream stays strictly ordered.
    integer write_stall_cycles;
    always @* begin
        if (shared_channel) begin
            m_cmd_axi_arready = 0;
            m_axi_arready = (shared_q_count <= 26) && ((cycle_count % 5) != 0);
        end else begin
            m_cmd_axi_arready = !cmd_read_active && !m_cmd_axi_rvalid && ((cycle_count % 7) != 0);
            m_axi_arready = !render_read_active && !m_axi_rvalid && ((cycle_count % 5) != 0);
        end
        m_axi_awready = !write_active && !m_axi_bvalid && ((cycle_count % 6) != 0);
        m_axi_wready = write_active && ((cycle_count % 4) != 0) &&
            (write_stall_cycles == 0 || (cycle_count % (write_stall_cycles + 16)) >= write_stall_cycles);
        if (mem_freeze) begin
            m_axi_arready = 0;
            m_axi_awready = 0;
            m_axi_wready = 0;
        end
    end

    always @(posedge clk) begin
        cycle_count <= cycle_count + 1;
`ifndef RASTERIX_VARIANT_EF
        if (trace_pipeline && (((cycle_count >= 115000) && (cycle_count <= 125000)) ||
            ((cycle_count != 0) && ((cycle_count % 100000) == 0))))
            $display("PIPE cycle=%0d rr=%b/%b sem=%b/%b lock=%0d attr=%b/%b,%b/%b pixready=%b bc2=%b/%b ar=%b/%b/%b alrp=%b/%b tmu=%b/%b/%b/%b frag=%b/%b concat=%b/%b full=%b empty=%b pfp=%b/%b out=%b/%b c=%b/%b/%b d=%b/%b/%b s=%b/%b/%b semcnt=%0d",
                     cycle_count,
                     dut.renderer.rixif.graphicCore.rasterizer_tvalid,
                     dut.renderer.rixif.graphicCore.rasterizer_tready,
                     dut.renderer.rixif.graphicCore.semaphoreRasterizerValid,
                     dut.renderer.rixif.graphicCore.semaphoreRasterizerReady,
                     dut.renderer.rixif.graphicCore.rasterizer_tpixel,
                     dut.renderer.rixif.graphicCore.bc_attr_valid[0],
                     dut.renderer.rixif.graphicCore.bc_attr_ready[0],
                     dut.renderer.rixif.graphicCore.bc_attr_valid[1],
                     dut.renderer.rixif.graphicCore.bc_attr_ready[1],
                     dut.renderer.rixif.graphicCore.bc_pixel_ready,
                     dut.renderer.rixif.graphicCore.bc2_valid,
                     dut.renderer.rixif.graphicCore.bc2_ready,
                     dut.renderer.rixif.graphicCore.m_color_arvalid,
                     dut.renderer.rixif.graphicCore.m_depth_arvalid,
                     dut.renderer.rixif.graphicCore.m_stencil_arvalid,
                     dut.renderer.rixif.graphicCore.alrp_tvalid,
                     dut.renderer.rixif.graphicCore.alrp_tready,
                     dut.renderer.rixif.graphicCore.tr0_valid,
                     dut.renderer.rixif.graphicCore.tr0_ready,
                     dut.renderer.rixif.graphicCore.tr0_texel_valid,
                     dut.renderer.rixif.graphicCore.tr0_texel_ready,
                     dut.renderer.rixif.graphicCore.framebuffer_tvalid,
                     dut.renderer.rixif.graphicCore.framebuffer_tready,
                     dut.renderer.rixif.graphicCore.fragment_stream_out_tvalid,
                     dut.renderer.rixif.graphicCore.fragment_stream_out_tready,
                     dut.renderer.rixif.graphicCore.streamConcatFifo.stream_full,
                     dut.renderer.rixif.graphicCore.streamConcatFifo.stream_empty,
                     dut.renderer.rixif.graphicCore.framebuffer_pfp_wvalid,
                     dut.renderer.rixif.graphicCore.framebuffer_pfp_wready,
                     dut.renderer.rixif.graphicCore.framebuffer_bc_wvalid,
                     dut.renderer.rixif.graphicCore.framebuffer_bc_wfull,
                     dut.renderer.rixif.graphicCore.m_color_wvalid,
                     dut.renderer.rixif.graphicCore.m_color_rvalid,
                     dut.renderer.rixif.graphicCore.m_color_rready,
                     dut.renderer.rixif.graphicCore.m_depth_wvalid,
                     dut.renderer.rixif.graphicCore.m_depth_rvalid,
                     dut.renderer.rixif.graphicCore.m_depth_rready,
                     dut.renderer.rixif.graphicCore.m_stencil_wvalid,
                     dut.renderer.rixif.graphicCore.m_stencil_rvalid,
                     dut.renderer.rixif.graphicCore.m_stencil_rready,
                     dut.renderer.rixif.graphicCore.concatSem.valuesCounter);
        if (trace_pipeline && (cycle_count != 0) && ((cycle_count % 10000) == 0))
            $display("RASTER cycle=%0d run=%b state=%0d x=%0d y=%0d ys=%0d ye=%0d line=%0d bb=%0d,%0d",
                     cycle_count, dut.renderer.rixif.graphicCore.rasterizer.rasterizerRunning,
                     dut.renderer.rixif.graphicCore.rasterizer.rasterizerState,
                     dut.renderer.rixif.graphicCore.rasterizer.x,
                     dut.renderer.rixif.graphicCore.rasterizer.y,
                     dut.renderer.rixif.graphicCore.rasterizer.yScreen,
                     dut.renderer.rixif.graphicCore.rasterizer.yScreenEnd,
                     dut.renderer.rixif.graphicCore.rasterizer.lineBBStart,
                     dut.renderer.rixif.graphicCore.rasterizer.bbStart,
                     dut.renderer.rixif.graphicCore.rasterizer.bbEnd);
        if (dut.renderer.rixif.graphicCore.m_color_wvalid &&
            dut.renderer.rixif.graphicCore.m_color_waddr == 48407)
            $display("S4_X_WRITE cycle=%0d xy=%0d,%0d color=%04x pfp=%04x fragment=%h",
                     cycle_count,
                     dut.renderer.rixif.graphicCore.m_color_wscreenPosX,
                     dut.renderer.rixif.graphicCore.m_color_wscreenPosY,
                     dut.renderer.rixif.graphicCore.m_color_wdata,
                     dut.renderer.rixif.graphicCore.framebuffer_color_pfp_wdata,
                     dut.renderer.rixif.graphicCore.framebuffer_tfragmentColor);
        if (dut.renderer.rixif.graphicCore.framebuffer_pfp_wvalid &&
            (^dut.renderer.rixif.graphicCore.framebuffer_color_pfp_wdata === 1'bx))
            $display("PFP_X cycle=%0d addr=%0d xy=%0d,%0d color=%04x fragment=%h",
                     cycle_count,
                     dut.renderer.rixif.graphicCore.framebuffer_pfp_waddr,
                     dut.renderer.rixif.graphicCore.framebuffer_pfp_wscreenPosX,
                     dut.renderer.rixif.graphicCore.framebuffer_pfp_wscreenPosY,
                     dut.renderer.rixif.graphicCore.framebuffer_color_pfp_wdata,
                     dut.renderer.rixif.graphicCore.framebuffer_tfragmentColor);
        if (dut.renderer.rixif.graphicCore.framebuffer_tvalid &&
            (^dut.renderer.rixif.graphicCore.framebuffer_tfragmentColor === 1'bx))
            $display("PIXEL_X cycle=%0d index=%0d xy=%0d,%0d color=%h attr_color=%h uv=%h,%h",
                     cycle_count,
                     dut.renderer.rixif.graphicCore.framebuffer_tindex,
                     dut.renderer.rixif.graphicCore.framebuffer_tscreenPosX,
                     dut.renderer.rixif.graphicCore.framebuffer_tscreenPosY,
                     dut.renderer.rixif.graphicCore.framebuffer_tfragmentColor,
                     {dut.renderer.rixif.graphicCore.alrp_tcolor_r,
                      dut.renderer.rixif.graphicCore.alrp_tcolor_g,
                      dut.renderer.rixif.graphicCore.alrp_tcolor_b,
                      dut.renderer.rixif.graphicCore.alrp_tcolor_a},
                     dut.renderer.rixif.graphicCore.alrp_ttexture0_s,
                     dut.renderer.rixif.graphicCore.alrp_ttexture0_t);
        if (dut.renderer.rixif.graphicCore.pixelPipeline.tmu0.step2_valid &&
            (^{dut.renderer.rixif.graphicCore.pixelPipeline.tmu0.step2_texel00,
               dut.renderer.rixif.graphicCore.pixelPipeline.tmu0.step2_texel01,
               dut.renderer.rixif.graphicCore.pixelPipeline.tmu0.step2_texel10,
               dut.renderer.rixif.graphicCore.pixelPipeline.tmu0.step2_texel11} === 1'bx))
            $display("TMU0_TEXEL_X cycle=%0d texels=%h,%h,%h,%h",
                     cycle_count,
                     dut.renderer.rixif.graphicCore.pixelPipeline.tmu0.step2_texel00,
                     dut.renderer.rixif.graphicCore.pixelPipeline.tmu0.step2_texel01,
                     dut.renderer.rixif.graphicCore.pixelPipeline.tmu0.step2_texel10,
                     dut.renderer.rixif.graphicCore.pixelPipeline.tmu0.step2_texel11);
        if (dut.renderer.rixif.graphicCore.pixelPipeline.tmu0.step4_valid &&
            (^dut.renderer.rixif.graphicCore.pixelPipeline.tmu0.step4_texel === 1'bx))
            $display("TMU0_FILTER_X cycle=%0d texel=%h", cycle_count,
                     dut.renderer.rixif.graphicCore.pixelPipeline.tmu0.step4_texel);
        if (dut.renderer.rixif.graphicCore.pixelPipeline.tmu0.step5_valid &&
            (^dut.renderer.rixif.graphicCore.pixelPipeline.tmu0.step5_texel === 1'bx))
            $display("TMU0_TEXENV_X cycle=%0d texel=%h", cycle_count,
                     dut.renderer.rixif.graphicCore.pixelPipeline.tmu0.step5_texel);
`endif

        if (!shared_channel) begin : separate_read_models
        if (m_cmd_axi_arvalid && m_cmd_axi_arready) begin
            if (m_cmd_axi_arsize != 3'b011 || m_cmd_axi_arburst != 2'b01)
                $fatal(1, "bad command AXI read");
            cmd_read_addr <= m_cmd_axi_araddr;
            cmd_read_left <= m_cmd_axi_arlen + 1;
            cmd_read_delay <= latency;
            cmd_read_active <= 1;
        end
        if (cmd_read_active && !m_cmd_axi_rvalid) begin
            if (cmd_read_delay != 0) cmd_read_delay <= cmd_read_delay - 1;
            else begin
                m_cmd_axi_rvalid <= 1;
                m_cmd_axi_rdata <= dword_at(cmd_read_addr);
                m_cmd_axi_rid <= 0;
                m_cmd_axi_rresp <= 0;
                m_cmd_axi_rlast <= (cmd_read_left == 1);
            end
        end
        if (m_cmd_axi_rvalid && m_cmd_axi_rready) begin
            m_cmd_axi_rvalid <= 0;
            if (cmd_read_left == 1) begin
                cmd_read_active <= 0;
                m_cmd_axi_rlast <= 0;
            end else begin
                cmd_read_addr <= cmd_read_addr + 8;
                cmd_read_left <= cmd_read_left - 1;
                cmd_read_delay <= latency;
            end
        end

        if (m_axi_arvalid && m_axi_arready) begin
            if (trace_pipeline)
                $display("RENDER_AR cycle=%0d addr=%08x len=%0d id=%0d size=%0d",
                         cycle_count, m_axi_araddr, m_axi_arlen, m_axi_arid, m_axi_arsize);
            render_read_addr <= m_axi_araddr;
            render_read_left <= m_axi_arlen + 1;
            render_read_delay <= latency;
            render_read_active <= 1;
            render_read_id <= m_axi_arid;
            render_read_size <= m_axi_arsize;
        end
        if (render_read_active && !m_axi_rvalid) begin
            if (render_read_delay != 0) render_read_delay <= render_read_delay - 1;
            else begin
                m_axi_rvalid <= 1;
                m_axi_rdata <= dword_at(render_read_addr);
                m_axi_rid <= render_read_id;
                m_axi_rresp <= address_mapped(render_read_addr) ? 0 : 2;
                if (!address_mapped(render_read_addr))
                    $error("renderer AXI read outside sparse DDR: %08x", render_read_addr);
                m_axi_rlast <= (render_read_left == 1);
            end
        end
        if (dut_rvalid && m_axi_rready) begin
            if (trace_pipeline && (m_axi_rlast || render_read_left == 1))
                $display("RENDER_R_LAST cycle=%0d addr=%08x left=%0d id=%0d resp=%0d last=%b",
                         cycle_count, render_read_addr, render_read_left, m_axi_rid,
                         m_axi_rresp, m_axi_rlast);
            m_axi_rvalid <= 0;
            if (render_read_left == 1) begin
                render_read_active <= 0;
                m_axi_rlast <= 0;
            end else begin
                render_read_addr <= render_read_addr + (1 << render_read_size);
                render_read_left <= render_read_left - 1;
                render_read_delay <= latency;
            end
        end
        end else begin : shared_read_model
            // Select the next transaction once the previous one has fully
            // returned; selecting pops it from the queue.  A same-cycle AR is
            // appended behind the compacted queue (its write comes last, so
            // it overrides the shift of the vacated tail slot).
            shared_pop = 0;
            if (!shared_active && !m_axi_rvalid && (shared_q_count != 0)) begin
                shared_sel = 0;
                if (rand_seed != 0) begin
                    rand_pick = rand_next(0) % shared_q_count;
                    while (shared_q_id[shared_sel] != shared_q_id[rand_pick])
                        shared_sel = shared_sel + 1;
                end
                shared_active <= 1'b1;
                shared_addr <= shared_q_addr[shared_sel];
                shared_left <= shared_q_len[shared_sel];
                shared_id <= shared_q_id[shared_sel];
                shared_size <= shared_q_size[shared_sel];
                shared_delay <= beat_latency(0);
                for (shared_k = shared_sel; shared_k < 31; shared_k = shared_k + 1) begin
                    shared_q_addr[shared_k] <= shared_q_addr[shared_k + 1];
                    shared_q_len[shared_k] <= shared_q_len[shared_k + 1];
                    shared_q_id[shared_k] <= shared_q_id[shared_k + 1];
                    shared_q_size[shared_k] <= shared_q_size[shared_k + 1];
                end
                shared_pop = 1;
                shared_served = shared_served + 1;
                if (shared_sel != 0) shared_reordered = shared_reordered + 1;
            end else if (shared_active && !m_axi_rvalid) begin
                if (shared_delay != 0) shared_delay <= shared_delay - 1;
                else begin
                    m_axi_rvalid <= 1;
                    m_axi_rdata <= dword_at(shared_addr);
                    m_axi_rid <= shared_id;
                    m_axi_rresp <= address_mapped(shared_addr) ? 0 : 2;
                    if (!address_mapped(shared_addr))
                        $error("renderer AXI read outside sparse DDR: %08x", shared_addr);
                    m_axi_rlast <= (shared_left == 1);
                end
            end

            if (m_axi_arvalid && m_axi_arready) begin
                if (trace_pipeline)
                    $display("RENDER_AR cycle=%0d addr=%08x len=%0d id=%0d size=%0d",
                             cycle_count, m_axi_araddr, m_axi_arlen, m_axi_arid, m_axi_arsize);
                shared_q_addr[shared_q_count - shared_pop] <= m_axi_araddr;
                shared_q_len[shared_q_count - shared_pop] <= m_axi_arlen + 1;
                shared_q_id[shared_q_count - shared_pop] <= m_axi_arid;
                shared_q_size[shared_q_count - shared_pop] <= m_axi_arsize;
            end
            shared_q_count <= shared_q_count - shared_pop + ((m_axi_arvalid && m_axi_arready) ? 1 : 0);

            if (dut_rvalid && m_axi_rready) begin
                m_axi_rvalid <= 0;
                shared_addr <= shared_addr + (1 << shared_size);
                shared_left <= shared_left - 1;
                if (shared_left == 1) begin
                    m_axi_rlast <= 0;
                    shared_active <= 1'b0;
                end else begin
                    shared_delay <= beat_latency(0);
                end
            end
        end
        if (trace_pipeline && m_axi_rvalid && !m_axi_rready && ((cycle_count % 10000) == 0))
            $display("RENDER_R_BACKPRESSURE cycle=%0d addr=%08x left=%0d id=%0d resp=%0d last=%b",
                     cycle_count, render_read_addr, render_read_left, m_axi_rid,
                     m_axi_rresp, m_axi_rlast);

        if (m_axi_awvalid && m_axi_awready) begin
            write_active <= 1;
            write_addr <= m_axi_awaddr;
            write_left <= m_axi_awlen + 1;
            // AXI only defines AWSIZE during the AW handshake; latch the beat
            // stride like the read model latches render_read_size.
            write_step <= 32'd1 << m_axi_awsize;
            write_error <= 0;
            write_id <= m_axi_awid;
        end
        if (m_axi_wvalid && m_axi_wready) begin
            if (!write_word_mapped(write_addr, m_axi_wstrb[3:0]) ||
                !write_word_mapped(write_addr + 4, m_axi_wstrb[7:4])) begin
                $error("renderer AXI write outside sparse DDR: %08x strb=%x",
                       write_addr, m_axi_wstrb);
                write_error <= 1;
            end
            if (m_axi_wstrb[0]) write_byte(write_addr, m_axi_wdata[7:0]);
            if (m_axi_wstrb[1]) write_byte(write_addr + 1, m_axi_wdata[15:8]);
            if (m_axi_wstrb[2]) write_byte(write_addr + 2, m_axi_wdata[23:16]);
            if (m_axi_wstrb[3]) write_byte(write_addr + 3, m_axi_wdata[31:24]);
            if (m_axi_wstrb[4]) write_byte(write_addr + 4, m_axi_wdata[39:32]);
            if (m_axi_wstrb[5]) write_byte(write_addr + 5, m_axi_wdata[47:40]);
            if (m_axi_wstrb[6]) write_byte(write_addr + 6, m_axi_wdata[55:48]);
            if (m_axi_wstrb[7]) write_byte(write_addr + 7, m_axi_wdata[63:56]);
            write_addr <= write_addr + write_step;
            write_left <= write_left - 1;
            if (m_axi_wlast) begin
                if (write_left != 1) $fatal(1, "early renderer WLAST left=%0d addr=%08x awlen=%0d", write_left, write_addr, m_axi_awlen);
                write_active <= 0;
                m_axi_bvalid <= 1;
                m_axi_bid <= write_id;
                m_axi_bresp <= (write_error || !write_word_mapped(write_addr, m_axi_wstrb[3:0]) || !write_word_mapped(write_addr + 4, m_axi_wstrb[7:4])) ? 2 : 0;
            end
        end
        if (dut_bvalid && m_axi_bready) m_axi_bvalid <= 0;
    end

`ifdef RASTERIX_VARIANT_EF
    // Memory deadlock evidence.  Every accepted renderer read address goes
    // into a 48-entry history (TRACE_AXI=2 also prints it live).  When the
    // renderer is busy and no handshake on any memory channel or the command
    // stream has happened for DEADLOCK_LIMIT cycles, the run dumps which
    // crossbar port owns the presented read beat, the in-order response
    // queue, per-port channel state and the fragment-pipeline joins, then
    // fails instead of polling to the completion timeout.
    integer trace_axi;
    integer deadlock_limit;
    integer idle_cycles;
    integer ar_hist_n;
    integer dump_k;
    reg [5:0] ar_hist_id [0:47];
    reg [31:0] ar_hist_addr [0:47];
    reg [7:0] ar_hist_len [0:47];
    integer ar_hist_cycle [0:47];
    wire memory_progress = (m_axi_arvalid && m_axi_arready) || (m_axi_rvalid && m_axi_rready) ||
                           (m_axi_awvalid && m_axi_awready) || (m_axi_wvalid && m_axi_wready) ||
                           (m_axi_bvalid && m_axi_bready) || (s_cmd_axis_tvalid && s_cmd_axis_tready);
    task dump_memory_state;
        begin
            $display("MEMSTATE cycle=%0d idle_for=%0d counters ar=%0d r=%0d aw=%0d w=%0d b=%0d",
                     cycle_count, idle_cycles, dut.dbg_ar_count, dut.dbg_r_count,
                     dut.dbg_aw_count, dut.dbg_w_count, dut.dbg_b_count);
            $display("MEMSTATE m_axi ar=%b/%b r=%b/%b rid=%0d (xbar port %0d) rlast=%b aw=%b/%b w=%b/%b b=%b/%b tb_write_active=%b",
                     m_axi_arvalid, m_axi_arready, m_axi_rvalid, m_axi_rready, m_axi_rid, m_axi_rid[5:3],
                     m_axi_rlast, m_axi_awvalid, m_axi_awready, m_axi_wvalid, m_axi_wready,
                     m_axi_bvalid, m_axi_bready, write_active);
            $display("MEMSTATE xbar ports[5:0] ar=%b/%b r=%b/%b aw=%b/%b w=%b/%b b=%b/%b",
                     dut.renderer.xbar_axi_arvalid, dut.renderer.xbar_axi_arready,
                     dut.renderer.xbar_axi_rvalid, dut.renderer.xbar_axi_rready,
                     dut.renderer.xbar_axi_awvalid, dut.renderer.xbar_axi_awready,
                     dut.renderer.xbar_axi_wvalid, dut.renderer.xbar_axi_wready,
                     dut.renderer.xbar_axi_bvalid, dut.renderer.xbar_axi_bready);
            if (shared_channel) begin
                $display("MEMSTATE shared response engine active=%b id=%0d (port %0d) addr=%08x beats_left=%0d queued=%0d",
                         shared_active, shared_id, shared_id[5:3], shared_addr, shared_left, shared_q_count);
                for (dump_k = 0; dump_k < shared_q_count; dump_k = dump_k + 1)
                    $display("MEMSTATE   queue[%0d] id=%0d (port %0d) addr=%08x beats=%0d", dump_k,
                             shared_q_id[dump_k], shared_q_id[dump_k] >> 3,
                             shared_q_addr[dump_k], shared_q_len[dump_k]);
            end
            for (dump_k = (ar_hist_n > 48) ? ar_hist_n - 48 : 0; dump_k < ar_hist_n; dump_k = dump_k + 1)
                $display("MEMSTATE   ar_history cycle=%0d port=%0d id=%0d addr=%08x len=%0d",
                         ar_hist_cycle[dump_k % 48], ar_hist_id[dump_k % 48] >> 3,
                         ar_hist_id[dump_k % 48], ar_hist_addr[dump_k % 48], ar_hist_len[dump_k % 48]);
            $display("MEMSTATE pipeline sem=%b/%b semcount=%0d bc2=%b/%b color_ar=%b/%b depth_ar=%b/%b tmu_req=%b/%b tmu_texel=%b/%b frag=%b/%b color_r=%b/%b depth_r=%b/%b concat_out=%b/%b concat_full=%b concat_empty=%b color_w=%b/%b depth_w=%b/%b",
                     dut.renderer.rixef.graphicCore.semaphoreRasterizerValid,
                     dut.renderer.rixef.graphicCore.semaphoreRasterizerReady,
                     dut.renderer.rixef.graphicCore.concatSem.valuesCounter,
                     dut.renderer.rixef.graphicCore.bc2_valid,
                     dut.renderer.rixef.graphicCore.bc2_ready,
                     dut.renderer.rixef.graphicCore.m_color_arvalid,
                     dut.renderer.rixef.graphicCore.m_color_arready,
                     dut.renderer.rixef.graphicCore.m_depth_arvalid,
                     dut.renderer.rixef.graphicCore.m_depth_arready,
                     dut.renderer.rixef.graphicCore.tr0_valid,
                     dut.renderer.rixef.graphicCore.tr0_ready,
                     dut.renderer.rixef.graphicCore.tr0_texel_valid,
                     dut.renderer.rixef.graphicCore.tr0_texel_ready,
                     dut.renderer.rixef.graphicCore.framebuffer_tvalid,
                     dut.renderer.rixef.graphicCore.framebuffer_tready,
                     dut.renderer.rixef.graphicCore.m_color_rvalid,
                     dut.renderer.rixef.graphicCore.m_color_rready,
                     dut.renderer.rixef.graphicCore.m_depth_rvalid,
                     dut.renderer.rixef.graphicCore.m_depth_rready,
                     dut.renderer.rixef.graphicCore.fragment_stream_out_tvalid,
                     dut.renderer.rixef.graphicCore.fragment_stream_out_tready,
                     dut.renderer.rixef.graphicCore.streamConcatFifo.stream_full,
                     dut.renderer.rixef.graphicCore.streamConcatFifo.stream_empty,
                     dut.renderer.rixef.graphicCore.m_color_wvalid,
                     dut.renderer.rixef.graphicCore.m_color_wready,
                     dut.renderer.rixef.graphicCore.m_depth_wvalid,
                     dut.renderer.rixef.graphicCore.m_depth_wready);
        end
    endtask
    always @(posedge clk) begin
        if (!resetn) begin
            idle_cycles <= 0;
            ar_hist_n <= 0;
        end else begin
            if (m_axi_arvalid && m_axi_arready) begin
                ar_hist_id[ar_hist_n % 48] <= m_axi_arid;
                ar_hist_addr[ar_hist_n % 48] <= m_axi_araddr;
                ar_hist_len[ar_hist_n % 48] <= m_axi_arlen;
                ar_hist_cycle[ar_hist_n % 48] <= cycle_count;
                ar_hist_n <= ar_hist_n + 1;
                if (trace_axi > 1)
                    $display("AXI_AR cycle=%0d port=%0d id=%0d addr=%08x len=%0d",
                             cycle_count, m_axi_arid[5:3], m_axi_arid, m_axi_araddr, m_axi_arlen);
            end
            if (^{m_axi_arvalid, m_axi_arready, m_axi_rvalid, m_axi_rready,
                  m_axi_awvalid, m_axi_awready, m_axi_wvalid, m_axi_wready,
                  m_axi_bvalid, m_axi_bready} === 1'bx)
                $fatal(1, "unknown renderer AXI handshake at cycle %0d", cycle_count);
            if (memory_progress || mem_freeze || !dut.renderer.perfBusy) idle_cycles <= 0;
            else idle_cycles <= idle_cycles + 1;
            if (memfetch && m_axi_arvalid && m_axi_arready &&
                m_axi_arid[5:3] == 3'd0) begin
                if (m_axi_araddr[5:0] != 0 || m_axi_arlen != 8'd7 ||
                    m_axi_arsize != 3'd3 || m_axi_arburst != 2'b01)
                    $fatal(1, "memfetch AR is not a 64-byte aligned INCR burst: addr=%08x len=%0d size=%0d burst=%0d",
                           m_axi_araddr, m_axi_arlen, m_axi_arsize, m_axi_arburst);
                memfetch_ar_count = memfetch_ar_count + 1;
            end
            if (trace_axi && (cycle_count % 250000) == 0)
                $display("HEARTBEAT cycle=%0d busy=%b ar=%0d r=%0d aw=%0d w=%0d b=%0d", cycle_count,
                         dut.renderer.perfBusy, dut.dbg_ar_count, dut.dbg_r_count,
                         dut.dbg_aw_count, dut.dbg_w_count, dut.dbg_b_count);
            if ((deadlock_limit != 0) && (idle_cycles == deadlock_limit)) begin
                $display("DEADLOCK cycle=%0d: renderer busy with no memory or command handshake for %0d cycles",
                         cycle_count, idle_cycles);
                dump_memory_state;
                $fatal(1, "memory deadlock");
            end
        end
    end
`endif

    // Framebuffer command evidence: correlate every OP_FRAMEBUFFER the parser
    // accepts with the per-port address requests the handlers raise, so a
    // crossbar stall can be attributed to a concrete command word.
    reg [31:0] last_fb_word;
    reg [2:0] fb_avalid_prev;
`ifndef RASTERIX_VARIANT_EF
    always @(posedge clk) begin
        if (resetn &&
            (dut.renderer.rixif.graphicCore.commandParser.state == 1) &&
            dut.renderer.rixif.graphicCore.commandParser.s_cmd_axis_tvalid &&
            dut.renderer.rixif.graphicCore.commandParser.s_cmd_axis_tready &&
            (dut.renderer.rixif.graphicCore.commandParser.s_cmd_axis_tdata[31:28] == 4'h2)) begin
            last_fb_word <= dut.renderer.rixif.graphicCore.commandParser.s_cmd_axis_tdata;
            $display("FB_OP cycle=%0d word=%08x commit=%b memset=%b swap=%b read=%b sel[cds]=%b%b%b size=%0d",
                     cycle_count,
                     dut.renderer.rixif.graphicCore.commandParser.s_cmd_axis_tdata,
                     dut.renderer.rixif.graphicCore.commandParser.s_cmd_axis_tdata[0],
                     dut.renderer.rixif.graphicCore.commandParser.s_cmd_axis_tdata[1],
                     dut.renderer.rixif.graphicCore.commandParser.s_cmd_axis_tdata[2],
                     dut.renderer.rixif.graphicCore.commandParser.s_cmd_axis_tdata[3],
                     dut.renderer.rixif.graphicCore.commandParser.s_cmd_axis_tdata[6],
                     dut.renderer.rixif.graphicCore.commandParser.s_cmd_axis_tdata[5],
                     dut.renderer.rixif.graphicCore.commandParser.s_cmd_axis_tdata[4],
                     dut.renderer.rixif.graphicCore.commandParser.s_cmd_axis_tdata[27:8]);
        end
        if (resetn && (dut.renderer.framebuffer_avalid != fb_avalid_prev)) begin
            $display("FB_AVALID cycle=%0d ports=%b last_fb_word=%08x color[state=%0d avalid=%b beats=%0d] depth[state=%0d avalid=%b beats=%0d] xbar[active=%b port=%0d count=%0d]",
                     cycle_count, dut.renderer.framebuffer_avalid, last_fb_word,
                     dut.renderer.rixif.colorBuffer.commandHandler.cmdState,
                     dut.renderer.rixif.colorBuffer.commandHandler.m_avalid,
                     dut.renderer.rixif.colorBuffer.commandHandler.m_abeats,
                     dut.renderer.rixif.genDepthBuffer.depthBuffer.commandHandler.cmdState,
                     dut.renderer.rixif.genDepthBuffer.depthBuffer.commandHandler.m_avalid,
                     dut.renderer.rixif.genDepthBuffer.depthBuffer.commandHandler.m_abeats,
                     dut.renderer.axisToAxiCrossbar.transferActive,
                     dut.renderer.axisToAxiCrossbar.portSelect,
                     dut.renderer.axisToAxiCrossbar.axisToAxiAdapter.counter);
        end
        fb_avalid_prev <= dut.renderer.framebuffer_avalid;
    end
`endif

`ifdef FIFO_PATH
    task axi_write;
        input [15:0] addr;
        input [31:0] data;
        begin
            gp_store(GP_CSR | addr, data);
        end
    endtask
    task axi_read;
        input [15:0] addr;
        output [31:0] data;
        begin
            gp_read(GP_CSR | addr, data);
        end
    endtask
    // Replays every packet rix_drv.c commits for the scene: wait for TDFV,
    // stage the words over the selected transport, commit with TLF and
    // require ISR free of TSE/TPOE, as the firmware does.
    task fifo_submit;
        input integer start_word;
        input integer word_count;
        integer packet, base, n, words, first, dma;
        reg [31:0] value;
        begin
            base = 0;
            for (packet = 0; packet < fifo_packets; packet = packet + 1) begin
                words = fifo_packet_words[packet];
                first = fifo_packet_dma_first[packet];
                dma = fifo_packet_dma_words[packet];
                value = 0;
                while (value < words) gp_read(GP_FIFO | FIFO_TDFV, value);
                if (fifo_transport == "pl330-early") begin
                    if (dma == 0) $fatal(1, "pl330-early needs a DMA packet");
                    for (n = 0; n < first; n = n + 1)
                        gp_write(GP_FIFO_DATA, BURST_INCR, 1, base + n, 0);
                    gp_wait_writes;
                    gp_store(GP_FIFO | FIFO_TLF, words * 4);
                    fifo_dma(base + first, dma);
                    gp_read(GP_FIFO | FIFO_ISR, value);
                    repeat (2000) @(posedge clk);
                    $display("RESULT scene=%0s transport=pl330-early isr=%08x tdfd_words=%0d stream_beats=%0d",
                             scene, value, words, fifo_stream_beats);
                    if ((value & FIFO_ISR_TSE) == 0 || fifo_stream_beats != 0)
                        $fatal(1, "an early TLF was not rejected");
                    $display("PASS scene=%0s early TLF rejected (ISR.TSE), nothing streamed", scene);
                    $finish;
                end
                n = 0;
                while (n < words) begin
                    if (fifo_transport != "mmio" && dma != 0 && n == first) begin
                        fifo_dma(base + n, dma);
                        n = n + dma;
                    end else begin
                        gp_write(GP_FIFO_DATA, BURST_INCR, 1, base + n, 0);
                        gp_wait_writes;
                        n = n + 1;
                    end
                end
                gp_store(GP_FIFO | FIFO_TLF, words * 4);
                gp_read(GP_FIFO | FIFO_ISR, value);
                if ((value & FIFO_ISR_ERRORS) != 0)
                    $fatal(1, "FIFO_PATH packet %0d rejected: ISR=%08x", packet, value);
                base = base + words;
            end
        end
    endtask
`else
    task axi_write;
        input [15:0] addr;
        input [31:0] data;
        begin
            @(posedge clk);
            s_axi_awaddr <= addr; s_axi_awvalid <= 1;
            s_axi_wdata <= data; s_axi_wstrb <= 4'hf; s_axi_wvalid <= 1;
            while (!(s_axi_awvalid && s_axi_awready)) @(posedge clk);
            s_axi_awvalid <= 0;
            while (!(s_axi_wvalid && s_axi_wready)) @(posedge clk);
            s_axi_wvalid <= 0;
            while (!s_axi_bvalid) @(posedge clk);
            @(posedge clk);
        end
    endtask
    task axi_read;
        input [15:0] addr;
        output [31:0] data;
        begin
            @(posedge clk);
            s_axi_araddr <= addr; s_axi_arvalid <= 1;
            while (!(s_axi_arvalid && s_axi_arready)) @(posedge clk);
            s_axi_arvalid <= 0;
            while (!s_axi_rvalid) @(posedge clk);
            data = s_axi_rdata;
            @(posedge clk);
        end
    endtask
    // Models the AXI FIFO MM-S TX stream after a complete TDFD/TLF packet.
    // The producer advances strictly on completed AXI-Stream handshakes: the
    // wait condition samples tvalid/tready of the cycle each posedge closes,
    // so a word can never be replaced before its acceptance edge nor held
    // across one (which the DUT reads as a dropped or duplicated command).
    // DMA_BURST preserves these packet boundaries while changing only producer
    // writes, so both transports share this sink-side model.
    task fifo_submit;
        input integer start_word;
        input integer word_count;
        integer n;
        begin
            @(posedge clk);
            for (n = 0; n < word_count; n = n + 1) begin
                s_cmd_axis_tdata <= command_words[start_word + n];
                s_cmd_axis_tlast <= (n == word_count - 1);
                s_cmd_axis_tvalid <= 1;
                do @(posedge clk);
                while (!(s_cmd_axis_tvalid && s_cmd_axis_tready));
            end
            s_cmd_axis_tvalid <= 0;
            s_cmd_axis_tlast <= 0;
        end
    endtask
`endif
    task dump_ppm;
        input [8*512-1:0] name;
        integer fd, x, y;
        reg [15:0] pixel;
        reg [7:0] red, green, blue;
        begin
            fd = $fopen(name, "wb");
            if (fd == 0) $fatal(1, "cannot open ppm");
            $fwrite(fd, "P6\n640 480\n255\n");
            for (y = 0; y < HEIGHT; y = y + 1) begin
                for (x = 0; x < WIDTH; x = x + 1) begin
                    pixel = color_pixel_at(framebuffer_addr + ((HEIGHT - 1 - y) * WIDTH + x) * 2);
                    red = {pixel[15:11], 3'b000};
                    green = {pixel[10:5], 2'b00};
                    blue = {pixel[4:0], 3'b000};
                    $fwrite(fd, "%c%c%c", red, green, blue);
                end
            end
            $fclose(fd);
        end
    endtask
    // Sparse DDR input: $readmemh-style @<byte-address> markers followed by
    // one byte per line. Unspecified bytes remain zero.
    task load_ddr;
        input [8*512-1:0] name;
        integer fd;
        integer scan_result;
        reg [8*1024-1:0] line;
        reg [31:0] load_addr;
        reg [7:0] load_value;
        begin
            fd = $fopen(name, "r");
            if (fd == 0) $fatal(1, "cannot open DDR preload %0s", name);
            load_addr = 0;
            while (!$feof(fd)) begin
                line = 0;
                scan_result = $fgets(line, fd);
                if ($sscanf(line, "@%h", load_addr) == 1) begin
                end else if ($sscanf(line, "%h", load_value) == 1) begin
                    write_byte(load_addr, load_value);
                    load_addr = load_addr + 1;
                end
            end
            $fclose(fd);
        end
    endtask
    task print_timeout;
        begin
            $display("TIMEOUT cycle=%0d status=%08x stream=%b/%b renderer busy=%b",
                     cycle_count, s_axi_rdata, s_cmd_axis_tvalid, s_cmd_axis_tready,
                     dut.renderer.perfBusy);
`ifdef RASTERIX_VARIANT_EF
            $display("DSE state=%0d EF parser state=%0d fbctl=%0d color apply/applied=%b/%b depth=%b/%b", 
                     dut.renderer.dma.state, dut.renderer.rixef.graphicCore.commandParser.state,
                     dut.renderer.rixef.graphicCore.commandParser.fbControlState,
                     dut.renderer.rixef.graphicCore.commandParser.colorBufferApply,
                     dut.renderer.rixef.graphicCore.commandParser.colorBufferApplied,
                     dut.renderer.rixef.graphicCore.commandParser.depthBufferApply,
                     dut.renderer.rixef.graphicCore.commandParser.depthBufferApplied);
            $display("EF renderer busy=%b triangle=%b stall=%b",
                     dut.renderer.perfBusy, dut.renderer.perfTriangleRendering,
                     dut.renderer.perfRasterizerStall);
            dump_memory_state;
`else
            $display("DSE state=%0d cmd parser state=%0d fbctl=%0d color apply/applied=%b/%b depth=%b/%b", 
                     dut.renderer.dma.state, dut.renderer.rixif.graphicCore.commandParser.state,
                     dut.renderer.rixif.graphicCore.commandParser.fbControlState,
                     dut.renderer.rixif.graphicCore.commandParser.colorBufferApply,
                     dut.renderer.rixif.graphicCore.commandParser.colorBufferApplied,
                     dut.renderer.rixif.graphicCore.commandParser.depthBufferApply,
                     dut.renderer.rixif.graphicCore.commandParser.depthBufferApplied);
            $display("color handler state=%0d applied=%b avalid=%b depth state=%0d applied=%b avalid=%b",
                     dut.renderer.rixif.colorBuffer.commandHandler.cmdState,
                     dut.renderer.rixif.colorBuffer.commandHandler.applied,
                     dut.renderer.rixif.colorBuffer.commandHandler.m_avalid,
                     dut.renderer.rixif.genDepthBuffer.depthBuffer.commandHandler.cmdState,
                     dut.renderer.rixif.genDepthBuffer.depthBuffer.commandHandler.applied,
                     dut.renderer.rixif.genDepthBuffer.depthBuffer.commandHandler.m_avalid);
            $display("xbar active=%b port=%0d adapter streaming=%b address_done=%b count=%0d renderer busy=%b",
                     dut.renderer.axisToAxiCrossbar.transferActive, dut.renderer.axisToAxiCrossbar.portSelect,
                     dut.renderer.axisToAxiCrossbar.axisToAxiAdapter.streamingDone,
                     dut.renderer.axisToAxiCrossbar.axisToAxiAdapter.addressGenerationDone,
                     dut.renderer.axisToAxiCrossbar.axisToAxiAdapter.counter, dut.renderer.perfBusy);
`endif
        end
    endtask

    reg [8*512-1:0] command_file;
    reg [8*512-1:0] commands_file;
    reg [8*512-1:0] ddr_file;
    reg [8*512-1:0] patch_file;
    reg [8*512-1:0] cmd_ddr_file;
    reg [8*512-1:0] texture_file;
    reg [8*512-1:0] ppm_file;
    reg [8*32-1:0] scene;
    reg [31:0] framebuffer_addr;
    reg [31:0] status;
    reg [31:0] completed_before;
    reg [31:0] busy_cycles;
    integer cmd_count;
    integer submission_offset;
    integer submission_words;
    integer submission_index;
    integer command_complete;
    integer multi_command;
    integer capture_mode;
    integer size_probe;
    integer patch_after;
    integer timeout;
    integer disable_during_work;
    integer poll_limit;
    integer envelope_offset;
    reg [15:0] sample0, sample_mid, sample_out;

    // Byte-granular color write strobes: every 16-bit pixel lane whose two
    // strobe bits are 01 or 10.  A partial colour mask keeps the
    // destination's components in the fragment pipeline and writes the
    // pixel whole, so no write may have them; ef-mask draws with G-only and
    // B-only masks, which before that wrote one byte of the pixel.
`ifdef RASTERIX_VARIANT_EF
    integer asym_strobe_01;
    integer asym_strobe_10;
    integer asym_lane;
    always @(posedge clk) begin
        if (resetn && dut.renderer.rixef.m_color_axi_wvalid &&
            dut.renderer.rixef.m_color_axi_wready) begin
            for (asym_lane = 0; asym_lane < 8; asym_lane = asym_lane + 2) begin
                if (dut.renderer.rixef.color_axi_wstrb[asym_lane +: 2] == 2'b01)
                    asym_strobe_01 = asym_strobe_01 + 1;
                if (dut.renderer.rixef.color_axi_wstrb[asym_lane +: 2] == 2'b10)
                    asym_strobe_10 = asym_strobe_10 + 1;
            end
        end
    end
`endif
`ifdef RASTERIX_VARIANT_EF
    wire ef_parser_drained =
        (dut.renderer.rixef.graphicCore.commandParser.fbControlState == 0) &&
        (dut.renderer.rixef.graphicCore.commandParser.fbControlClearState == 0) &&
        (dut.renderer.rixef.graphicCore.commandParser.state == 1) &&
        !dut.renderer.rixef.graphicCore.rasterizerRunning &&
        !dut.renderer.rixef.graphicCore.pixelInPipeline &&
        !dut.renderer.rixef.graphicCore.dataInTriangleInterpolator;

`ifndef FIFO_PATH
    // Automatic idle clock gating (CSR 0x5C), on the DUT's own BUFGCE output
    // dut.renderer_clk, driven by the ef-stencil-mask stream.  clk is the
    // 100 MHz renderer clock, so GATE_IDLE_CYCLES is the required idle time.
    localparam [15:0] CSR_CLOCK = 16'h005c;
    localparam integer GATE_IDLE_CYCLES = 65536;
    localparam integer GATE_SLACK_CYCLES = 4096;
    localparam integer GATE_HOLD_CYCLES = GATE_IDLE_CYCLES + 4096;
    integer gate_renderer_edges = 0;
    integer gate_reset_edges = 0;
    integer gate_last_edge_cycle = 0;
    integer gate_last_activity_cycle = 0;
    reg gate_expect_running = 0;

    always @(posedge dut.renderer_clk) gate_renderer_edges = gate_renderer_edges + 1;
    always @(posedge dut.renderer.aclk)
        if (!dut.renderer.resetn) gate_reset_edges = gate_reset_edges + 1;

    // Sampled 2 ns after each edge, while clk is high: the gated clock is high
    // then exactly when the renderer received that edge.
    always @(posedge clk) begin : gate_monitor
        reg activity;
        activity = (s_cmd_axis_tvalid && s_cmd_axis_tready) ||
                   (m_axi_arvalid && m_axi_arready) || (dut_rvalid && m_axi_rready) ||
                   (m_axi_awvalid && m_axi_awready) || (m_axi_wvalid && m_axi_wready) ||
                   (dut_bvalid && m_axi_bready);
        #2;
        if (clock_gate_probe && resetn) begin
            if (dut.renderer_clk === 1'b1) begin
                gate_last_edge_cycle = cycle_count;
                if (activity) gate_last_activity_cycle = cycle_count;
            end else begin
                if (dut.renderer_clk !== 1'b0)
                    $fatal(1, "renderer clock unknown at cycle %0d", cycle_count);
                if (activity)
                    $fatal(1, "handshake at cycle %0d with the renderer clock stopped: lost", cycle_count);
                if (gate_expect_running)
                    $fatal(1, "renderer clock stopped at cycle %0d with work outstanding or forced on",
                           cycle_count);
                if (cycle_count - gate_last_activity_cycle < GATE_IDLE_CYCLES)
                    $fatal(1, "renderer clock stopped after only %0d idle cycles",
                           cycle_count - gate_last_activity_cycle);
            end
        end
    end

    task gate_check_csr(input reg force_on, input reg asleep, input integer wakes);
        reg [31:0] csr, expected;
        begin
            expected = {16'h5243, wakes[13:0], asleep, force_on};
            axi_read(CSR_CLOCK, csr);
            if (csr !== expected)
                $fatal(1, "cycle %0d: clock CSR=%08x expected=%08x", cycle_count, csr, expected);
        end
    endtask

    // Waits for the clock to stop, then requires it to stay stopped while the
    // host reads the policy and status registers.
    task gate_wait_sleep(input integer wakes);
        integer guard, edges;
        reg [31:0] state;
        begin
            guard = 0;
            while (cycle_count - gate_last_edge_cycle < 16) begin
                @(posedge clk);
                guard = guard + 1;
                if (guard > GATE_IDLE_CYCLES + GATE_SLACK_CYCLES)
                    $fatal(1, "renderer clock still running after %0d idle cycles", guard);
            end
            edges = gate_renderer_edges;
            gate_check_csr(0, 1, wakes);
            axi_read(16'h000c, state);
            if (state[2:1] !== 2'b01)
                $fatal(1, "sleeping renderer is not reported idle: STATUS=%08x", state);
            repeat (1000) @(posedge clk);
            gate_check_csr(0, 1, wakes);
            if (gate_renderer_edges != edges || dut.renderer_clk !== 1'b0)
                $fatal(1, "renderer clock moved while asleep: %0d edges", gate_renderer_edges - edges);
            $display("CLOCK_GATE asleep cycle=%0d idle_before_stop=%0d wakes=%0d", cycle_count,
                     gate_last_edge_cycle - gate_last_activity_cycle, wakes);
        end
    endtask

    task gate_drain;
        integer guard;
        reg [31:0] state;
        begin
            guard = 0;
            state = 0;
            while (!(state[1] && ef_parser_drained && dut.renderer.idle)) begin
                repeat (16) @(posedge clk);
                axi_read(16'h000c, state);
                guard = guard + 16;
                if (guard > poll_limit) $fatal(1, "completion timeout, STATUS=%08x", state);
            end
            repeat (64) @(posedge clk);
        end
    endtask

    task gate_run_scene;
        begin
            seed_stencil_mask_scene;
            fifo_submit(0, cmd_count);
            gate_drain;
            check_stencil_mask_scene;
        end
    endtask

    // Freezes the DDR model at the next accepted read address, or at the next
    // last write beat (its response is then withheld), for longer than the
    // idle time.
    task gate_freeze_memory(input reg on_read);
        reg hit;
        integer guard;
        reg [31:0] state;
        reg [7:0] pending;
        begin
            hit = 0;
            guard = 0;
            while (!hit) begin
                @(posedge clk);
                hit = (on_read ? (m_axi_arvalid && m_axi_arready)
                               : (m_axi_wvalid && m_axi_wready && m_axi_wlast)) &&
                      !(m_axi_rvalid && !m_axi_rready) && !(m_axi_bvalid && !m_axi_bready);
                guard = guard + 1;
                if (guard > poll_limit)
                    $fatal(1, "no memory request to hold (read=%b)", on_read);
            end
            mem_freeze <= 1;
            gate_expect_running = 1;
            repeat (GATE_HOLD_CYCLES) @(posedge clk);
            axi_read(16'h000c, state);
            pending = on_read ? state[23:16] : state[15:8];
            if (pending == 0 || state[1] !== 1'b0)
                $fatal(1, "held memory request is not reported outstanding: STATUS=%08x", state);
            axi_read(CSR_CLOCK, state);
            if (state[1:0] !== 2'b00)
                $fatal(1, "asleep or forced with work outstanding: clock CSR=%08x", state);
            gate_expect_running = 0;
            mem_freeze <= 0;
            $display("CLOCK_GATE held %0s outstanding=%0d for %0d cycles without gating",
                     on_read ? "read" : "write", pending, GATE_HOLD_CYCLES);
        end
    endtask

    task clock_gate_test;
        begin
            gate_check_csr(0, 0, 0); // hard reset: Auto, awake, no wake yet
            axi_write(16'h0008, 32'h1);
            gate_run_scene;
            gate_check_csr(0, 0, 0);
            gate_wait_sleep(0);

            // The first FIFO word wakes the renderer; the stream and the
            // literal DDR check show that nothing was lost.  Meanwhile each
            // kind of memory request is held beyond the idle time.
            seed_stencil_mask_scene;
            fork
                fifo_submit(0, cmd_count);
                begin
                    gate_freeze_memory(0);
                    gate_freeze_memory(1);
                end
            join
            gate_drain;
            check_stencil_mask_scene;
            gate_check_csr(0, 0, 1);
            gate_wait_sleep(1);
            gate_run_scene;
            gate_check_csr(0, 0, 2);
            gate_wait_sleep(2);

            // Soft reset while asleep has to be clocked into the renderer.
            gate_reset_edges = 0;
            axi_write(16'h0008, 32'h3);
            repeat (64) @(posedge clk);
            if (gate_reset_edges == 0)
                $fatal(1, "soft reset while asleep never reached the renderer");
            gate_check_csr(0, 0, 3);
            gate_wait_sleep(3);

            // Always on: written while asleep, only bit 0 is writable.
            axi_write(CSR_CLOCK, 32'hffff_ffff);
            repeat (16) @(posedge clk);
            gate_check_csr(1, 0, 4);
            gate_expect_running = 1;
            repeat (GATE_HOLD_CYCLES) @(posedge clk);
            gate_check_csr(1, 0, 4);
            axi_write(16'h0008, 32'h3);
            repeat (64) @(posedge clk);
            gate_check_csr(1, 0, 4);
            gate_run_scene;
            gate_check_csr(1, 0, 4);
            gate_expect_running = 0;
            axi_write(CSR_CLOCK, 32'hffff_fffe);
            gate_wait_sleep(4);
            $display("PASS clock gate");
        end
    endtask
`endif
`endif

    initial begin
        clk = 0; resetn = 0; cycle_count = 0; latency = 2;
`ifdef FIFO_PATH
        gp_clk = 0; gp_resetn = 0; gp_awaddr = 0; gp_awlen = 0; gp_awburst = BURST_INCR;
        gp_awvalid = 0; gp_wdata = 0; gp_wlast = 0; gp_wvalid = 0; gp_araddr = 0; gp_arvalid = 0;
        gp_writes_issued = 0; gp_writes_done = 0;
        if (!$value$plusargs("FIFO=%s", fifo_file)) $fatal(1, "FIFO_PATH needs FIFO=<scene>.fifo");
        if (!$value$plusargs("FIFO_TRANSPORT=%s", fifo_transport)) fifo_transport = "mmio";
        if (fifo_transport != "mmio" && fifo_transport != "pl330" &&
            fifo_transport != "pl330-early" && fifo_transport != "memfetch")
            $fatal(1, "FIFO_TRANSPORT must be mmio, pl330, pl330-early or memfetch");
        load_fifo_trace(fifo_file);
`else
        s_axi_awaddr = 0; s_axi_awprot = 0; s_axi_awvalid = 0; s_axi_wdata = 0; s_axi_wstrb = 0; s_axi_wvalid = 0; s_axi_bready = 1;
        s_axi_araddr = 0; s_axi_arprot = 0; s_axi_arvalid = 0; s_axi_rready = 1; s_cmd_axis_tvalid = 0; s_cmd_axis_tlast = 0; s_cmd_axis_tdata = 0;
`endif
        m_axi_awready = 0; m_axi_wready = 0; m_axi_bid = 0; m_axi_bresp = 0; m_axi_bvalid = 0;
        m_axi_arready = 0; m_axi_rid = 0; m_axi_rdata = 0; m_axi_rresp = 0; m_axi_rlast = 0; m_axi_rvalid = 0;
        m_cmd_axi_arready = 0; m_cmd_axi_rid = 0; m_cmd_axi_rdata = 0; m_cmd_axi_rresp = 0; m_cmd_axi_rlast = 0; m_cmd_axi_rvalid = 0;
        cmd_read_active = 0; render_read_active = 0; write_active = 0; write_error = 0; cmd_read_left = 0; render_read_left = 0; write_left = 0;
        render_read_id = 0; render_read_size = 0;
        memfetch_ar_count = 0;
`ifdef RASTERIX_VARIANT_EF
        asym_strobe_01 = 0;
        asym_strobe_10 = 0;
`endif
        shared_channel = $test$plusargs("SHARED");
        rand_seed = 0;
        if ($value$plusargs("RAND_SEED=%d", rand_seed)) ;
        rand_state = rand_seed;
        rand_latency = 16;
        if ($value$plusargs("RAND_LATENCY=%d", rand_latency)) ;
        shared_q_count = 0; shared_served = 0; shared_reordered = 0;
        shared_active = 0; shared_addr = 0;
        shared_left = 0; shared_delay = 0; shared_id = 0; shared_size = 0;
        for (i = 0; i < 32; i = i + 1) begin
            shared_q_addr[i] = 0;
            shared_q_len[i] = 0;
            shared_q_id[i] = 0;
            shared_q_size[i] = 0;
        end
        multi_command = $value$plusargs("CMDS=%s", commands_file);
        if (multi_command == 0) begin
            if (!$value$plusargs("CMD=%s", command_file)) $fatal(1, "CMD=<scene>.hex or CMDS=<capture>.hex is required");
        end else
            command_file = commands_file;
        capture_mode = $value$plusargs("DDR=%s", ddr_file);
        memfetch = $value$plusargs("CMD_DDR=%s", cmd_ddr_file);
        size_probe = $test$plusargs("SIZE_PROBE");
        if ($value$plusargs("PATCH=%s", patch_file)) begin
            if (!$value$plusargs("PATCH_AFTER=%d", patch_after) || patch_after < 0)
                $fatal(1, "PATCH requires non-negative PATCH_AFTER");
        end
        framebuffer_addr = capture_mode ? MINIGL_COLOR_ADDR : COLOR_ADDR;
        if (!$value$plusargs("TEXTURE=%s", texture_file)) texture_file = "";
        if (!$value$plusargs("PPM=%s", ppm_file)) ppm_file = "frame.ppm";
        if (!$value$plusargs("SCENE=%s", scene)) scene = "s1";
        stencil_mask_probe = (scene == "ef-stencil-mask");
        write_stall_cycles = 0;
        if ($value$plusargs("WRITE_STALL_CYCLES=%d", write_stall_cycles)) ;
        if (stencil_mask_probe &&
            (STENCIL_CAPABILITY == 0 || multi_command || capture_mode || memfetch))
            $fatal(1, "ef-stencil-mask requires the enabled DUT and one inline CMD submission");
        clock_gate_probe = $test$plusargs("CLOCK_GATE");
        if (clock_gate_probe && !stencil_mask_probe)
            $fatal(1, "CLOCK_GATE requires SCENE=ef-stencil-mask");
        if ($value$plusargs("LATENCY=%d", latency)) ;
        trace_pipeline = 0;
        color_byte_swap = $test$plusargs("COLOR_BYTE_SWAP");
        disable_during_work = $test$plusargs("DISABLE_DURING_WORK");
        if ($value$plusargs("TRACE_PIPE=%d", trace_pipeline)) ;
`ifdef FIFO_PATH
        fifo_irq_mode = $test$plusargs("FIFO_IRQ");
        fifo_irq_seen = 0;
`endif
`ifdef RASTERIX_VARIANT_EF
        trace_axi = 0;
        if ($value$plusargs("TRACE_AXI=%d", trace_axi)) ;
        deadlock_limit = 200000;
        if ($value$plusargs("DEADLOCK_LIMIT=%d", deadlock_limit)) ;
`endif
        poll_limit = 2000000;
        if ($value$plusargs("POLL_LIMIT=%d", poll_limit)) ;
        for (i = 0; i < MEM_BYTES; i = i + 1) memory[i] = 0;
        for (i = 0; i < MINIGL_COLOR_MEMORY_BYTES; i = i + 1) color_memory[i] = 0;
        for (i = 0; i < MINIGL_DEPTH_MEMORY_BYTES; i = i + 1) depth_memory[i] = 0;
        for (i = 0; i < TEXTURE_POOL_BYTES; i = i + 1) texture_memory[i] = 0;
        if (stencil_mask_probe) seed_stencil_mask_scene;
        if (capture_mode != 0) load_ddr(ddr_file);
        if (memfetch != 0) load_ddr(cmd_ddr_file);
        if (texture_file != "") begin
            $readmemh(texture_file, texture_bytes);
            for (i = 0; i < TEXTURE_BYTES; i = i + 1) write_byte(32'h0034_0000 + i, texture_bytes[i]);
        end
        $readmemh(command_file, command_words);
        if (memfetch != 0) begin
            cmd_count = 0;
            while ((cmd_count + 1 < 262144) &&
                   (command_words[cmd_count][31:28] === 4'hb)) begin
                if (command_words[cmd_count][27:0] == 0 ||
                    command_words[cmd_count][5:0] != 0 ||
                    command_words[cmd_count + 1][5:0] != 0)
                    $fatal(1, "invalid memfetch envelope at word %0d: %08x %08x",
                           cmd_count, command_words[cmd_count],
                           command_words[cmd_count + 1]);
                cmd_count = cmd_count + 2;
            end
            if (cmd_count == 0) $fatal(1, "memfetch file contains no envelopes");
`ifdef FIFO_PATH
            cmd_count = 2;
`endif
        end else if (multi_command != 0) begin
            cmd_count = 0;
            while ((cmd_count < 262144) && (command_words[cmd_count][31:28] === 4'h9)) begin
                if (command_words[cmd_count][1:0] != 0)
                    $fatal(1, "CMDS buffer %0d has unaligned byte count", cmd_count);
                submission_words = (command_words[cmd_count] & 28'h0fff_ffff) / 4 + 2;
                if ((submission_words < 2) || (cmd_count + submission_words > 262144))
                    $fatal(1, "CMDS buffer at word %0d is invalid", cmd_count);
                cmd_count = cmd_count + submission_words;
            end
            if (cmd_count == 0) $fatal(1, "CMDS contains no DSE buffers");
        end else
            cmd_count = (command_words[0] & 28'h0fff_ffff) / 4 + 2;
`ifdef FIFO_PATH
        if (multi_command != 0) $fatal(1, "FIFO_PATH replays single-buffer scene traces only");
        // Interconnect, clock converters and FIFO reset for 32 FCLK1 cycles.
        repeat (32) @(posedge gp_clk);
        resetn = 1;
        gp_resetn = 1;
`else
        repeat (8) @(posedge clk);
        if (dut.dbg_busy_cycles != 0)
            $fatal(1, "busy-cycle CSR did not reset: %08x", dut.dbg_busy_cycles);
        resetn = 1;
`endif
        axi_read(16'h0000, status);
        if (status != 32'h52495831) $fatal(1, "bad RIX identity %08x", status);
        axi_read(16'h0004, status);
        if (status != 32'h00020005) $fatal(1, "unexpected RIX CSR version %08x", status);
        axi_read(16'h0058, status);
        if (status !== 32'h0000007f) $fatal(1, "texture capability CSR=%08x expected=0000007f", status);
        axi_write(16'h0058, 32'hffffff80);
        axi_read(16'h0058, status);
        if (status !== 32'h0000007f) $fatal(1, "texture capability CSR changed on write: %08x", status);
        if (stencil_mask_probe || scene == "ef-stencil-csr") begin
            axi_read(16'h0054, status);
            if (status !== STENCIL_CAPABILITY)
                $fatal(1, "stencil capability CSR=%08x expected=%08x", status, STENCIL_CAPABILITY);
            axi_write(16'h0054, ~STENCIL_CAPABILITY);
            axi_read(16'h0054, status);
            if (status !== STENCIL_CAPABILITY)
                $fatal(1, "stencil capability CSR changed on write: %08x expected=%08x", status, STENCIL_CAPABILITY);
            $display("PASS scene=ef-stencil-csr capability=%08x read-only", status);
            if (!stencil_mask_probe) $finish;
        end
`ifdef FIFO_PATH
        fifo_enable;
        if (fifo_irq_mode) fifo_irq_check;
`elsif RASTERIX_VARIANT_EF
        if (clock_gate_probe) begin
            clock_gate_test;
            $finish;
        end
`endif
        axi_write(16'h0008, color_byte_swap ? 3'b101 : 3'b001);
        axi_read(16'h0008, status);
        if (status[2] != color_byte_swap) $fatal(1, "RGB565 byte-swap control did not read back");
        submission_offset = 0;
        submission_index = 0;
        while (submission_offset < cmd_count) begin
            if (memfetch != 0) begin
`ifdef FIFO_PATH
                fifo_submit(0, 2);
`else
                for (envelope_offset = 0; envelope_offset < cmd_count;
                     envelope_offset = envelope_offset + 2)
                    fifo_submit(envelope_offset, 2);
`endif
                submission_words = cmd_count;
            end else begin
                submission_words = (command_words[submission_offset] & 28'h0fff_ffff) / 4 + 2;
                fifo_submit(submission_offset, submission_words);
            end
            if (disable_during_work && submission_index == 0) begin
                timeout = 0;
                axi_read(16'h000c, status);
                while (timeout < poll_limit && !status[2]) begin
                    @(posedge clk);
                    timeout = timeout + 1;
                    axi_read(16'h000c, status);
                end
                if (!status[2])
                    $fatal(1, "renderer never became busy before disable");
                axi_write(16'h0008, color_byte_swap ? 3'b100 : 3'b000);
                axi_read(16'h000c, status);
                if (status[1] || !status[2])
                    $fatal(1, "disabling intake reported idle before the renderer drained: %08x", status);
                $display("DISABLE_DRAIN busy status preserved: %08x", status);
                axi_write(16'h0008, color_byte_swap ? 3'b101 : 3'b001);
            end
            if (memfetch != 0)
                repeat (16) @(posedge clk);
            axi_read(16'h0018, busy_cycles);
            if (busy_cycles == 0) $fatal(1, "busy-cycle CSR did not increment while rendering");
            timeout = 0;
            command_complete = 0;
            while ((timeout < poll_limit) && (command_complete == 0)) begin
                axi_read(16'h000c, status);
                if (status[1]) begin
`ifdef RASTERIX_VARIANT_EF
                    /* EF STATUS.IDLE only reports the command FIFO and the
                     * memory-transaction counters drained; the framebuffer
                     * clear engine of the render core starts a few cycles
                     * after FIFO acceptance and keeps running past it.  The
                     * parser holds FB_CONTROL_WAITFOREND and
                     * FB_CONTROL_CLEAR_WAITFOREND until every selected buffer
                     * reported applied, so settle first, then gate on the
                     * parser being back between commands with idle still set. */
                    command_complete = 0;
                    while ((timeout < poll_limit) && (command_complete == 0)) begin
                        repeat (16) @(posedge clk);
                        timeout = timeout + 16;
                        axi_read(16'h000c, status);
                        if (status[1] && ef_parser_drained)
                            command_complete = 1;
                    end
`else
                    /* FIFO acceptance is not the IF framebuffer drain point:
                     * wait for the final commit before dumping a replay. */
                    while ((timeout < poll_limit) &&
                           (((last_fb_word & 32'h1) == 0) ||
                            dut.renderer.framebuffer_avalid != 0 ||
                            dut.renderer.rixif.colorBuffer.commandHandler.cmdState != 0 ||
                            dut.renderer.rixif.genDepthBuffer.depthBuffer.commandHandler.cmdState != 0 ||
                            dut.renderer.axisToAxiCrossbar.transferActive != 0)) begin
                        @(posedge clk);
                        timeout = timeout + 1;
                    end
`endif
                    if (timeout < poll_limit) begin
                        $display("RESULT scene=%0s submission=%0d cycles=%0d fifo_words=%0d transport=%0s",
                                 scene, submission_index, cycle_count, submission_words,
`ifdef FIFO_PATH
                                 fifo_transport);
                        if (fifo_stream_beats != fifo_total_words)
                            $fatal(1, "FIFO_PATH streamed %0d of %0d committed words",
                                   fifo_stream_beats, fifo_total_words);
                        $display("FIFO_PATH packets=%0d words=%0d streamed exactly",
                                 fifo_packets, fifo_total_words);
                        fifo_axi4_report;
`else
                                 memfetch ? "memfetch" :
                                 ($test$plusargs("DMA_BURST") ? "dma-fixed" : "mmio"));
`endif
                        if (shared_channel)
                            $display("SHARED_READS served=%0d reordered=%0d rand_seed=%0d",
                                     shared_served, shared_reordered, rand_seed);
                        $display("TEXPERF scene=%0s frags=%0d first=%0d last=%0d span=%0d stall=%0d fills=%0d texels=%0d",
                                 scene, tex_frag_count, tex_first_cycle, tex_last_cycle,
                                 tex_last_cycle - tex_first_cycle, tex_stall_cycles,
                                 tex_fill_count, tex_texel_count);
                        command_complete = 1;
                    end
                end
                timeout = timeout + 1;
            end
            if (command_complete == 0) begin
                axi_read(16'h000c, status);
                print_timeout;
                $fatal(1, "completion timeout");
            end
            if (submission_index == patch_after) load_ddr(patch_file);
            submission_offset = submission_offset + submission_words;
            submission_index = submission_index + 1;
        end
        repeat (16) @(posedge clk);
        axi_read(16'h0018, busy_cycles);
        repeat (16) @(posedge clk);
        axi_read(16'h0018, status);
        if (status != busy_cycles)
            $fatal(1, "busy-cycle CSR changed while idle: %08x -> %08x", busy_cycles, status);
        axi_write(16'h0008, 0);
        repeat (16) @(posedge clk);
        axi_write(16'h0008, 2);
        repeat (16) @(posedge clk);
        axi_write(16'h0008, 0);
        repeat (16) @(posedge clk);
        axi_read(16'h0018, status);
        if (status != 0) $fatal(1, "busy-cycle CSR did not reset on soft reset: %08x", status);
        if (stencil_mask_probe) begin
            check_stencil_mask_scene;
            $finish;
        end
        dump_ppm(ppm_file);
        begin : fb_digest
            // FNV-1a over the stored bytes: the colour buffer as stored, as 16-bit pairs
            // with the two bytes exchanged, and the depth buffer.  With the colour byte
            // swap on, `raw` of a scene must equal `pairswapped` with the swap off (and
            // vice versa), and `depth` must not change.
            reg [31:0] raw_hash, swapped_hash, depth_hash;
            reg [31:0] depth_base;
            integer k;
            raw_hash = 32'h811c9dc5;
            swapped_hash = 32'h811c9dc5;
            depth_hash = 32'h811c9dc5;
            depth_base = capture_mode ? MINIGL_DEPTH_ADDR : 32'h002A_0000;
            for (k = 0; k < COLOR_BYTES; k = k + 2) begin
                raw_hash = (raw_hash ^ byte_at(framebuffer_addr + k)) * 32'h01000193;
                raw_hash = (raw_hash ^ byte_at(framebuffer_addr + k + 1)) * 32'h01000193;
                swapped_hash = (swapped_hash ^ byte_at(framebuffer_addr + k + 1)) * 32'h01000193;
                swapped_hash = (swapped_hash ^ byte_at(framebuffer_addr + k)) * 32'h01000193;
            end
            for (k = 0; k < DEPTH_BYTES; k = k + 1)
                depth_hash = (depth_hash ^ byte_at(depth_base + k)) * 32'h01000193;
            $display("FB_DIGEST scene=%0s swap=%0d raw=%08x pairswapped=%08x depth=%08x",
                     scene, color_byte_swap, raw_hash, swapped_hash, depth_hash);
        end
        for (i = 0; i < COLOR_BYTES; i = i + 1)
            if (^byte_at(framebuffer_addr + i) === 1'bx)
                $fatal(1, "framebuffer contains unknown byte at %0d", i);
        if (color_byte_swap &&
            {byte_at(framebuffer_addr), byte_at(framebuffer_addr + 1)} != 16'hf800)
            $fatal(1, "byte-swapped RGB565 clear is not big-endian");
        if (memfetch != 0) begin
            if (memfetch_ar_count == 0)
                $fatal(1, "memfetch issued no command-list reads");
            $display("MEMFETCH command_read_bursts=%0d fifo_words=%0d tlf_bytes_per_envelope=8",
                     memfetch_ar_count,
`ifdef FIFO_PATH
                     fifo_total_words);
`else
                     cmd_count);
`endif
        end
`ifdef RASTERIX_VARIANT_EF
        $display("ASYM_STROBES lane_pairs_01=%0d lane_pairs_10=%0d",
                 asym_strobe_01, asym_strobe_10);
        if (asym_strobe_01 != 0 || asym_strobe_10 != 0)
            $fatal(1, "scene %0s wrote part of an RGB565 pixel (01=%0d, 10=%0d)",
                   scene, asym_strobe_01, asym_strobe_10);
`endif
        if (capture_mode != 0 || size_probe != 0) begin
            $display("PASS scene=%0s submissions=%0d", scene, submission_index);
        end else begin
            begin : CountNonClear
                integer non_clear_count, first_nc_addr;
                reg [15:0] first_nc_val;
                non_clear_count = 0; first_nc_addr = -1; first_nc_val = 0;
                for (i = 0; i < COLOR_BYTES; i = i + 2) begin
                    if (color_pixel_at(framebuffer_addr + i) != 16'hf800) begin
                        if (non_clear_count == 0) begin
                            first_nc_addr = i;
                            first_nc_val = color_pixel_at(framebuffer_addr + i);
                        end
                        non_clear_count = non_clear_count + 1;
                    end
                end
                $display("NON_CLEAR_PIXELS = %0d first_addr=%x first_val=%04x", non_clear_count, first_nc_addr, first_nc_val);
            end
            sample0 = color_pixel_at(framebuffer_addr);
            sample_out = color_pixel_at(framebuffer_addr + ((HEIGHT - 1 - 10) * WIDTH + 10) * 2);
            if (scene == "s4" || scene == "ef-s4")
                sample_mid = color_pixel_at(framebuffer_addr + ((HEIGHT - 1 - 330) * WIDTH + 200) * 2);
            else
                sample_mid = color_pixel_at(framebuffer_addr + ((HEIGHT - 1 - 240) * WIDTH + 320) * 2);
            $display("SAMPLES scene=%0s clear=%04x interior=%04x exterior=%04x", scene, sample0, sample_mid, sample_out);
            if (sample0 !== 16'hf800 || sample_out !== 16'hf800) $fatal(1, "clear/exterior expected red got %04x %04x", sample0, sample_out);
            if (scene != "s1" && scene != "ef-s1" &&
                (sample_mid === 16'hf800 || (^sample_mid === 1'bx)))
                $fatal(1, "triangle interior is clear or unknown: %04x", sample_mid);
            $display("PASS scene=%0s samples=%04x/%04x/%04x", scene, sample0, sample_mid, sample_out);
        end
        $finish;
    end
`ifdef RASTERIX_VARIANT_EF
    // Texture reader (TMU0) throughput counters: fragments accepted by the
    // reader, cycles the TMU waits for it, texel quads returned, and line
    // fills requested on the TMU0 AXI port.
    integer tex_frag_count = 0;
    integer tex_first_cycle = 0;
    integer tex_last_cycle = 0;
    integer tex_stall_cycles = 0;
    integer tex_fill_count = 0;
    integer tex_texel_count = 0;
    always @(posedge clk) begin
        if (resetn) begin
            if (dut.renderer.rixef.graphicCore.tr0_valid && dut.renderer.rixef.graphicCore.tr0_ready) begin
                if (tex_frag_count == 0) tex_first_cycle <= cycle_count;
                tex_frag_count <= tex_frag_count + 1;
            end
            if (dut.renderer.rixef.graphicCore.tr0_valid && !dut.renderer.rixef.graphicCore.tr0_ready)
                tex_stall_cycles <= tex_stall_cycles + 1;
            if (dut.renderer.rixef.graphicCore.tr0_texel_valid && dut.renderer.rixef.graphicCore.tr0_texel_ready) begin
                tex_last_cycle <= cycle_count;
                tex_texel_count <= tex_texel_count + 1;
            end
            if (dut.renderer.rixef.graphicCore.m_tmu0_axi_arvalid && dut.renderer.rixef.graphicCore.m_tmu0_axi_arready)
                tex_fill_count <= tex_fill_count + 1;
        end
    end
`endif
endmodule
