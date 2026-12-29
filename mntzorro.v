`timescale 1 ns / 1 ps
/*
 * MNT ZZ9000 Amiga Graphics and Coprocessor Card Firmware
 * Zorro 2/3 AXI4-Lite Interface, 24-bit Video Capture (AXI DMA)
 *
 * Copyright (C) 2019-2026, Lucie L. Hartmann <lucie@mntre.com>
 *                          MNT Research GmbH, Berlin
 *                          https://mntre.com
 * Copyright (C) 2026,      Dimitris Panokostas <midwan@gmail.com>
 *
 * Contributors: _Bnu, shanshe
 *
 * More Info: https://mntre.com/zz9000
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 * GNU General Public License v3.0 or later
 *
 * https://spdx.org/licenses/GPL-3.0-or-later.html
 *
 */

// ZORRO2/3 switch
//`define ZORRO2 
`define ZORRO3

// use only together with ZORRO2:
//`define VARIANT_ZZ9500        // uses Denise adapter/A500 specific video capture
//`define VARIANT_2MB           // uses only 2MB address space
`define VARIANT_SUPERDENISE   // for A500+ and super denise

//`define VARIANT_FW20
`define VARIANT_Z3_FASTRAM
`ifndef VARIANT_DISABLE_AUTOBOOT
`define VARIANT_AUTOBOOT        // enable autoboot ROM
`endif

`define C_S_AXI_DATA_WIDTH 32
`define C_S_AXI_ADDR_WIDTH 5

`ifndef VCAP_DIAG_BUILD_ID
`define VCAP_DIAG_BUILD_ID 32'h00000000
`endif

// ZORRO_BUS_PROBE (ZZ9000_BUS_PROBE=1 at build time) adds the Zorro III bus
// probe of docs/zorro-bus-probe.md. Release images are built without it.
`ifndef ZORRO3
`undef ZORRO_BUS_PROBE
`endif

// Videocap sampler variant selection. This block must stay below the AXI
// width definitions: build_variant_bitstreams.sh replaces everything from
// the variant switch through C_S_AXI_DATA_WIDTH for each board target.
// Keep this order aligned with the capture-clock phase chain: the committed
// default defines both ZORRO3 and VARIANT_SUPERDENISE, and must select the
// video-slot path.

// Denise-adapter capture family. The ZZ9500CX ribbon presents the same
// signals whether the host Denise is OCS (VARIANT_ZZ9500) or ECS/Super
// Denise (VARIANT_SUPERDENISE): 4-bit RGB on R3..R0/G3..R0/B3..B0 and
// CSYNC-only sync. Super Denise changes nothing the sampler can see, so
// both variants must share one capture configuration. Issue #76: a
// SUPERDENISE-only 8-bit sampling mode read unconnected RGB pins and
// produced a washed-out picture. ZORRO3 video-slot boards never carry a
// Denise adapter, and the committed default keeps VARIANT_SUPERDENISE
// defined alongside ZORRO3, so gate the whole family on !ZORRO3.
`ifndef ZORRO3
`ifdef VARIANT_ZZ9500
`define VCAP_DENISE_ADAPTER
`endif
`ifdef VARIANT_SUPERDENISE
`define VCAP_DENISE_ADAPTER
`endif
`endif

`ifdef ZORRO3
  `define VCAP_RGB_MODE     0
  `define VCAP_CSYNC_VSYNC  0
`elsif VCAP_DENISE_ADAPTER
  `define VCAP_RGB_MODE     1
  `define VCAP_CSYNC_VSYNC  1
`else
  `define VCAP_RGB_MODE     2
  `define VCAP_CSYNC_VSYNC  0
`endif
`ifdef ZORRO3
  `define VCAP_FULLRATE_INT 1
`elsif VCAP_DENISE_ADAPTER
  `define VCAP_FULLRATE_INT 0
`else
  `define VCAP_FULLRATE_INT 1
`endif

`ifdef VARIANT_2MB
`define RAM_SIZE 32'h200000 // 2MB for Zorro 2
`else
`define RAM_SIZE 32'h400000 // 4MB for Zorro 2
`endif
`define REG_SIZE 32'h01000
`define AUTOCONF_LOW  24'he80000
`define AUTOCONF_HIGH 24'he80080
`define Z3_SIZE_64MB 32'h04000000
`define Z3_SIZE_128MB 32'h08000000
`define Z3_SIZE_256MB 32'h10000000 // 256MB for Zorro 3
`define ARM_MEMORY_START          32'h001f0000
// Fixed DDR base for the Z3 fast-RAM PIC (VARIANT_Z3_FASTRAM). The fast
// window must remain independent of where AmigaOS autoconfig puts either PIC.
// Its 2 MiB alignment keeps it adjacent to the top-belt MMU boundary; the
// translation delta does not require 256 MiB alignment. Keep in sync with
// Z3_FASTRAM_DDR_* in ZZ9000_proto.sdk/ZZ9000OS/src/memorymap.h.
`define Z3_FASTRAM_ARM_BASE       32'h2fe00000
`define VIDEOCAP_ADDR             32'h01000000 // ARM_MEMORY_START+0xe0_0000
// Top belt: one NC audio/boot section followed by one SO Ethernet/storage
// section. Keep these in sync with memorymap.h and build_bootimage.sh.
`define BOOT_ROM_ADDRESS          32'h3fef0000 // 8 KiB boot ROM
`define TX_FRAME_ADDRESS          32'h3ff10000 // ethernet tx buffer
`define RX_FRAME_ADDRESS          32'h3ff20000 // ethernet rx buffer (unused?)
`define RX_BACKLOG_ADDRESS        32'h3ff30000 // 128 slots x 2 KiB
`define USB_BLOCK_STORAGE_ADDRESS 32'h3ff70000 // shared SD boot / USB proxy buffer
`define FRAME_SIZE 24'h2048 // max ethernet frame size

`define C_M00_AXI_TARGET_SLAVE_BASE_ADDR 32'h10000000
`define C_M00_AXI_ID_WIDTH   1
`define C_M00_AXI_ADDR_WIDTH 32
`define C_M00_AXI_DATA_WIDTH 32
`define C_M00_AXI_AWUSER_WIDTH 0
`define C_M00_AXI_ARUSER_WIDTH 0
`define C_M00_AXI_WUSER_WIDTH 0
`define C_M00_AXI_RUSER_WIDTH 0
`define C_M00_AXI_BUSER_WIDTH 0

module MNTZorro_v0_1_S00_AXI
  (
   output wire arm_interrupt,

   inout wire [22:0] ZORRO_ADDR,
   inout wire [15:0] ZORRO_DATA,

   output wire ZORRO_INT6,
   output wire ZORRO_DATADIR,
   output wire ZORRO_ADDRDIR,
   output wire ZORRO_ADDRDIR2,
   output wire ZORRO_NBRN,
   input  wire ZORRO_NBGN,

   input wire ZORRO_READ,
   //input wire ZORRO_NMTCR,
   input wire ZORRO_NUDS,
   input wire ZORRO_NLDS,
   input wire ZORRO_NDS1,
   input wire ZORRO_NDS0,
   input wire ZORRO_NCCS,
   input wire ZORRO_NFCS,
   input wire ZORRO_DOE,
   input wire ZORRO_NIORST,
   input wire ZORRO_NCFGIN,
   input wire ZORRO_E7M,
   input wire ZORRO_C28D,

   input wire VCAP_VSYNC,
   input wire VCAP_HSYNC,
   input wire VCAP_G0,
   input wire VCAP_G1,
   input wire VCAP_G2,
   input wire VCAP_G3,
   input wire VCAP_G4,
   input wire VCAP_G5,
   input wire VCAP_G6,
   input wire VCAP_G7,

   input wire VCAP_B7,
   input wire VCAP_B6,
   input wire VCAP_B5,
   input wire VCAP_B4,
   input wire VCAP_B3,
   input wire VCAP_B2,
   input wire VCAP_B1,
   input wire VCAP_B0,

   input wire VCAP_R7,
   input wire VCAP_R6,
   input wire VCAP_R5,
   input wire VCAP_R4,
   input wire VCAP_R3,
   input wire VCAP_R2,
   input wire VCAP_R1,
   input wire VCAP_R0,

   output wire ZORRO_NCFGOUT,
   output wire ZORRO_NSLAVE,
   output wire ZORRO_NCINH,
   output wire ZORRO_NDTACK,

   //  HP master interface to write to PS memory directly
   input wire m00_axi_aclk,
   input wire m00_axi_aresetn,
   // write address channel
   input wire m00_axi_awready,
   output wire [`C_M00_AXI_ADDR_WIDTH-1 : 0] m00_axi_awaddr,
   output reg [3:0] m00_axi_awlen,
   output reg [2:0] m00_axi_awsize,
   output reg [1:0] m00_axi_awburst,
   output reg m00_axi_awlock,
   output reg [3:0] m00_axi_awcache,
   output reg [2:0] m00_axi_awprot,
   //output reg [3:0] m00_axi_awqos,
   output wire m00_axi_awvalid,

   // write channel
   input wire m00_axi_wready,
   output wire [`C_M00_AXI_DATA_WIDTH-1 : 0] m00_axi_wdata,
   output wire [`C_M00_AXI_DATA_WIDTH/8-1 : 0] m00_axi_wstrb,
   output reg m00_axi_wlast,
   output wire m00_axi_wvalid,

   // buffered write response channel
   input wire [1 : 0] m00_axi_bresp,
   input wire m00_axi_bvalid,
   output reg m00_axi_bready,

   // read address channel
   input wire m00_axi_arready,
   output reg [`C_M00_AXI_ADDR_WIDTH-1 : 0] m00_axi_araddr,
   output reg [3 : 0] m00_axi_arlen,
   output reg [2 : 0] m00_axi_arsize,
   output reg [1 : 0] m00_axi_arburst,
   output reg m00_axi_arlock,
   output reg [3 : 0] m00_axi_arcache,
   output reg [2 : 0] m00_axi_arprot,
   //output reg [3 : 0] m00_axi_arqos,
   output reg m00_axi_arvalid,

   output reg m00_axi_rready,
   input wire [`C_M00_AXI_DATA_WIDTH-1 : 0] m00_axi_rdata,
   input wire [1 : 0] m00_axi_rresp,
   input wire m00_axi_rlast,
   input wire m00_axi_rvalid,

   // HP master interface 2 to write to PS memory directly (for videocap)
   input wire m01_axi_aclk,
   input wire m01_axi_aresetn,
   // write address channel
   input wire m01_axi_awready,
   output wire [`C_M00_AXI_ADDR_WIDTH-1 : 0] m01_axi_awaddr,
   output reg [7:0] m01_axi_awlen,
   output reg [2:0] m01_axi_awsize,
   output reg [1:0] m01_axi_awburst,
   output reg m01_axi_awlock,
   output reg [3:0] m01_axi_awcache,
   output reg [2:0] m01_axi_awprot,
   output wire [3:0] m01_axi_awqos,
   output wire m01_axi_awvalid,
   // write channel
   input wire m01_axi_wready,
   output wire [`C_M00_AXI_DATA_WIDTH-1 : 0] m01_axi_wdata,
   output wire [`C_M00_AXI_DATA_WIDTH/8-1 : 0] m01_axi_wstrb,
   output reg m01_axi_wlast,
   output wire m01_axi_wvalid,
   // buffered write response channel
   input wire [1 : 0] m01_axi_bresp,
   input wire m01_axi_bvalid,
   output reg m01_axi_bready,

   // video_formatter control interface
   output reg [31:0] video_control_data_out,
   output reg [7:0]  video_control_op_out,
   output reg video_control_interlace_out,
   output wire video_capture_anchor_toggle,
   output reg [7:0] scanline_intensity_out,
   output reg [1:0] scanline_width_out,
   output reg        scanline_parity_out,
   output reg [7:0] scanline_intensity2_out,
   input wire [1:0] video_control_vblank_in,
   // Coherent diagnostic snapshot, already in S_AXI_ACLK (FCLK0).
   input wire [63:0] source_sync_diagnostic,
   
   // ZZ9000AX peripheral reset
   output reg zz9000ax_reset_out,

   // Xilinx AXI4-Lite implementation starts here ==============================

   // Global Clock Signal
   input wire  S_AXI_ACLK,
   // Global Reset Signal. This Signal is Active LOW
   input wire  S_AXI_ARESETN,
   // Write address (issued by master, acceped by Slave)
   input wire [`C_S_AXI_ADDR_WIDTH-1 : 0] S_AXI_AWADDR,
   // Write channel Protection type. This signal indicates the
   // privilege and security level of the transaction, and whether
   // the transaction is a data access or an instruction access.
   input wire [2 : 0] S_AXI_AWPROT,
   // Write address valid. This signal indicates that the master signaling
   // valid write address and control information.
   input wire  S_AXI_AWVALID,
   // Write address ready. This signal indicates that the slave is ready
   // to accept an address and associated control signals.
   output wire  S_AXI_AWREADY,
   // Write data (issued by master, acceped by Slave)
   input wire [`C_S_AXI_DATA_WIDTH-1 : 0] S_AXI_WDATA,
   // Write strobes. This signal indicates which byte lanes hold
   // valid data. There is one write strobe bit for each eight
   // bits of the write data bus.
   input wire [(`C_S_AXI_DATA_WIDTH/8)-1 : 0] S_AXI_WSTRB,
   // Write valid. This signal indicates that valid write
   // data and strobes are available.
   input wire  S_AXI_WVALID,
   // Write ready. This signal indicates that the slave
   // can accept the write data.
   output wire  S_AXI_WREADY,
   // Write response. This signal indicates the status
   // of the write transaction.
   output wire [1 : 0] S_AXI_BRESP,
   // Write response valid. This signal indicates that the channel
   // is signaling a valid write response.
   output wire  S_AXI_BVALID,
   // Response ready. This signal indicates that the master
   // can accept a write response.
   input wire  S_AXI_BREADY,
   // Read address (issued by master, acceped by Slave)
   input wire [`C_S_AXI_ADDR_WIDTH-1 : 0] S_AXI_ARADDR,
   // Protection type. This signal indicates the privilege
   // and security level of the transaction, and whether the
   // transaction is a data access or an instruction access.
   input wire [2 : 0] S_AXI_ARPROT,
   // Read address valid. This signal indicates that the channel
   // is signaling valid read address and control information.
   input wire  S_AXI_ARVALID,
   // Read address ready. This signal indicates that the slave is
   // ready to accept an address and associated control signals.
   output wire  S_AXI_ARREADY,
   // Read data (issued by slave)
   output wire [`C_S_AXI_DATA_WIDTH-1 : 0] S_AXI_RDATA,
   // Read response. This signal indicates the status of the
   // read transfer.
   output wire [1 : 0] S_AXI_RRESP,
   // Read valid. This signal indicates that the channel is
   // signaling the required read data.
   output wire  S_AXI_RVALID,
   // Read ready. This signal indicates that the master can
   // accept the read data and response information.
   input wire  S_AXI_RREADY
   );

  // AXI4LITE signals
  reg [`C_S_AXI_ADDR_WIDTH-1 : 0]   axi_awaddr;
  reg   axi_awready;
  reg   axi_wready;
  reg [1 : 0]   axi_bresp;
  reg   axi_bvalid;
  reg [`C_S_AXI_ADDR_WIDTH-1 : 0]   axi_araddr;
  reg   axi_arready;
  reg [`C_S_AXI_DATA_WIDTH-1 : 0]   axi_rdata;
  reg [1 : 0]   axi_rresp;
  reg   axi_rvalid;

  // Example-specific design signals
  // local localparam for addressing 32 bit / 64 bit C_S_AXI_DATA_WIDTH
  // ADDR_LSB is used for addressing 32/64 bit registers/memories
  // ADDR_LSB = 2 for 32 bits (n downto 2)
  // ADDR_LSB = 3 for 64 bits (n downto 3)
  localparam integer ADDR_LSB = (`C_S_AXI_DATA_WIDTH/32) + 1;
  localparam integer OPT_MEM_ADDR_BITS = 2;
  //----------------------------------------------
  //-- Signals for user logic register space example
  //------------------------------------------------
  //-- Number of Slave Registers 4
  reg [`C_S_AXI_DATA_WIDTH-1:0] slv_reg0;
  reg [`C_S_AXI_DATA_WIDTH-1:0] slv_reg1;
  reg [`C_S_AXI_DATA_WIDTH-1:0] slv_reg2;
  reg [`C_S_AXI_DATA_WIDTH-1:0] slv_reg3;
  reg [`C_S_AXI_DATA_WIDTH-1:0] slv_reg4;
  reg [`C_S_AXI_DATA_WIDTH-1:0] slv_reg5;
  reg [`C_S_AXI_DATA_WIDTH-1:0] slv_reg6; // issue #25: Z3 fast-RAM readiness gate (PS-written)
  wire   slv_reg_rden;
  wire   slv_reg_wren;
  reg [`C_S_AXI_DATA_WIDTH-1:0]  reg_data_out;
  integer  byte_index;
  reg  aw_en;

  reg [`C_S_AXI_DATA_WIDTH-1:0] out_reg0;
  reg [`C_S_AXI_DATA_WIDTH-1:0] out_reg1;
  reg [`C_S_AXI_DATA_WIDTH-1:0] out_reg2;
  reg [`C_S_AXI_DATA_WIDTH-1:0] out_reg3;
  reg [63:0] source_sync_read_snapshot;

  // I/O Connections assignments

  assign S_AXI_AWREADY  = axi_awready;
  assign S_AXI_WREADY = axi_wready;
  assign S_AXI_BRESP  = axi_bresp;
  assign S_AXI_BVALID = axi_bvalid;
  assign S_AXI_ARREADY  = axi_arready;
  assign S_AXI_RDATA  = axi_rdata;
  assign S_AXI_RRESP  = axi_rresp;
  assign S_AXI_RVALID = axi_rvalid;
  // Implement axi_awready generation
  // axi_awready is asserted for one S_AXI_ACLK clock cycle when both
  // S_AXI_AWVALID and S_AXI_WVALID are asserted. axi_awready is
  // de-asserted when reset is low.

  always @( posedge S_AXI_ACLK )
    begin
      if ( S_AXI_ARESETN == 1'b0 )
        begin
          axi_awready <= 1'b0;
          aw_en <= 1'b1;
        end
      else
        begin
          if (~axi_awready && S_AXI_AWVALID && S_AXI_WVALID && aw_en)
            begin
              // slave is ready to accept write address when
              // there is a valid write address and write data
              // on the write address and data bus. This design
              // expects no outstanding transactions.
              axi_awready <= 1'b1;
              aw_en <= 1'b0;
            end
          else if (S_AXI_BREADY && axi_bvalid)
            begin
              aw_en <= 1'b1;
              axi_awready <= 1'b0;
            end
               else
                 begin
                   axi_awready <= 1'b0;
                 end
        end
    end

  // Implement axi_awaddr latching
  // This process is used to latch the address when both
  // S_AXI_AWVALID and S_AXI_WVALID are valid.

  always @( posedge S_AXI_ACLK )
    begin
      if ( S_AXI_ARESETN == 1'b0 )
        begin
          axi_awaddr <= 0;
        end
      else
        begin
          if (~axi_awready && S_AXI_AWVALID && S_AXI_WVALID && aw_en)
            begin
              // Write Address latching
              axi_awaddr <= S_AXI_AWADDR;
            end
        end
    end

  // Implement axi_wready generation
  // axi_wready is asserted for one S_AXI_ACLK clock cycle when both
  // S_AXI_AWVALID and S_AXI_WVALID are asserted. axi_wready is
  // de-asserted when reset is low.

  always @( posedge S_AXI_ACLK )
    begin
      if ( S_AXI_ARESETN == 1'b0 )
        begin
          axi_wready <= 1'b0;
        end
      else
        begin
          if (~axi_wready && S_AXI_WVALID && S_AXI_AWVALID && aw_en )
            begin
              // slave is ready to accept write data when
              // there is a valid write address and write data
              // on the write address and data bus. This design
              // expects no outstanding transactions.
              axi_wready <= 1'b1;
            end
          else
            begin
              axi_wready <= 1'b0;
            end
        end
    end

  // Implement memory mapped register select and write logic generation
  // The write data is accepted and written to memory mapped registers when
  // axi_awready, S_AXI_WVALID, axi_wready and S_AXI_WVALID are asserted. Write strobes are used to
  // select byte enables of slave registers while writing.
  // These registers are cleared when reset (active low) is applied.
  // Slave register write enable is asserted when valid address and data are available
  // and the slave is ready to accept the write address and write data.
  assign slv_reg_wren = axi_wready && S_AXI_WVALID && axi_awready && S_AXI_AWVALID;

  always @( posedge S_AXI_ACLK )
    begin
      if ( S_AXI_ARESETN == 1'b0 )
        begin
          slv_reg0 <= 0;
          slv_reg1 <= 0;
          slv_reg2 <= 0;
          slv_reg3 <= 0;
          slv_reg4 <= 0;
          slv_reg5 <= 0;
          slv_reg6 <= 0;
        end
      else begin
        if (slv_reg_wren)
          begin
            case ( axi_awaddr[ADDR_LSB+OPT_MEM_ADDR_BITS:ADDR_LSB] )
              3'h0:
                for ( byte_index = 0; byte_index <= (`C_S_AXI_DATA_WIDTH/8)-1; byte_index = byte_index+1 )
                  if ( S_AXI_WSTRB[byte_index] == 1 ) begin
                    // Respective byte enables are asserted as per write strobes
                    // Slave register 0
                    slv_reg0[(byte_index*8) +: 8] <= S_AXI_WDATA[(byte_index*8) +: 8];
                  end
              3'h1:
                for ( byte_index = 0; byte_index <= (`C_S_AXI_DATA_WIDTH/8)-1; byte_index = byte_index+1 )
                  if ( S_AXI_WSTRB[byte_index] == 1 ) begin
                    // Respective byte enables are asserted as per write strobes
                    // Slave register 1
                    slv_reg1[(byte_index*8) +: 8] <= S_AXI_WDATA[(byte_index*8) +: 8];
                  end
              3'h2:
                for ( byte_index = 0; byte_index <= (`C_S_AXI_DATA_WIDTH/8)-1; byte_index = byte_index+1 )
                  if ( S_AXI_WSTRB[byte_index] == 1 ) begin
                    // Respective byte enables are asserted as per write strobes
                    // Slave register 2
                    slv_reg2[(byte_index*8) +: 8] <= S_AXI_WDATA[(byte_index*8) +: 8];
                  end
              3'h3:
                for ( byte_index = 0; byte_index <= (`C_S_AXI_DATA_WIDTH/8)-1; byte_index = byte_index+1 )
                  if ( S_AXI_WSTRB[byte_index] == 1 ) begin
                    // Respective byte enables are asserted as per write strobes
                    // Slave register 3
                    slv_reg3[(byte_index*8) +: 8] <= S_AXI_WDATA[(byte_index*8) +: 8];
                  end
              3'h4:
                for ( byte_index = 0; byte_index <= (`C_S_AXI_DATA_WIDTH/8)-1; byte_index = byte_index+1 )
                  if ( S_AXI_WSTRB[byte_index] == 1 ) begin
                    // Respective byte enables are asserted as per write strobes
                    // Slave register 4
                    slv_reg4[(byte_index*8) +: 8] <= S_AXI_WDATA[(byte_index*8) +: 8];
                  end
              3'h5:
                for ( byte_index = 0; byte_index <= (`C_S_AXI_DATA_WIDTH/8)-1; byte_index = byte_index+1 )
                  if ( S_AXI_WSTRB[byte_index] == 1 ) begin
                    // Respective byte enables are asserted as per write strobes
                    // Slave register 5
                    slv_reg5[(byte_index*8) +: 8] <= S_AXI_WDATA[(byte_index*8) +: 8];
                  end
              3'h6:
                for ( byte_index = 0; byte_index <= (`C_S_AXI_DATA_WIDTH/8)-1; byte_index = byte_index+1 )
                  if ( S_AXI_WSTRB[byte_index] == 1 ) begin
                    // Slave register 6 (issue #25: Z3 fast-RAM readiness flag)
                    slv_reg6[(byte_index*8) +: 8] <= S_AXI_WDATA[(byte_index*8) +: 8];
                  end
              default : begin
                slv_reg0 <= slv_reg0;
                slv_reg1 <= slv_reg1;
                slv_reg2 <= slv_reg2;
                slv_reg3 <= slv_reg3;
                slv_reg4 <= slv_reg4;
                slv_reg5 <= slv_reg5;
                slv_reg6 <= slv_reg6;
              end
            endcase
          end
      end
    end

  // Implement write response logic generation
  // The write response and response valid signals are asserted by the slave
  // when axi_wready, S_AXI_WVALID, axi_wready and S_AXI_WVALID are asserted.
  // This marks the acceptance of address and indicates the status of
  // write transaction.

  always @( posedge S_AXI_ACLK )
    begin
      if ( S_AXI_ARESETN == 1'b0 )
        begin
          axi_bvalid  <= 0;
          axi_bresp   <= 2'b0;
        end
      else
        begin
          if (axi_awready && S_AXI_AWVALID && ~axi_bvalid && axi_wready && S_AXI_WVALID)
            begin
              // indicates a valid write response is available
              axi_bvalid <= 1'b1;
              axi_bresp  <= 2'b0; // 'OKAY' response
            end                   // work error responses in future
          else
            begin
              if (S_AXI_BREADY && axi_bvalid)
                //check if bready is asserted while bvalid is high)
                //(there is a possibility that bready is always asserted high)
                begin
                  axi_bvalid <= 1'b0;
                end
            end
        end
    end

  // Implement axi_arready generation
  // axi_arready is asserted for one S_AXI_ACLK clock cycle when
  // S_AXI_ARVALID is asserted. axi_awready is
  // de-asserted when reset (active low) is asserted.
  // The read address is also latched when S_AXI_ARVALID is
  // asserted. axi_araddr is reset to zero on reset assertion.

  always @( posedge S_AXI_ACLK )
    begin
      if ( S_AXI_ARESETN == 1'b0 )
        begin
          axi_arready <= 1'b0;
          axi_araddr  <= 32'b0;
        end
      else
        begin
          if (~axi_arready && S_AXI_ARVALID)
            begin
              // indicates that the slave has acceped the valid read address
              axi_arready <= 1'b1;
              // Read address latching
              axi_araddr  <= S_AXI_ARADDR;
            end
          else
            begin
              axi_arready <= 1'b0;
            end
        end
    end

  // Implement axi_arvalid generation
  // axi_rvalid is asserted for one S_AXI_ACLK clock cycle when both
  // S_AXI_ARVALID and axi_arready are asserted. The slave registers
  // data are available on the axi_rdata bus at this instance. The
  // assertion of axi_rvalid marks the validity of read data on the
  // bus and axi_rresp indicates the status of read transaction.axi_rvalid
  // is deasserted on reset (active low). axi_rresp and axi_rdata are
  // cleared to zero on reset (active low).
  always @( posedge S_AXI_ACLK )
    begin
      if ( S_AXI_ARESETN == 1'b0 )
        begin
          axi_rvalid <= 0;
          axi_rresp  <= 0;
        end
      else
        begin
          if (axi_arready && S_AXI_ARVALID && ~axi_rvalid)
            begin
              // Valid read data is available at the read data bus
              axi_rvalid <= 1'b1;
              axi_rresp  <= 2'b0; // 'OKAY' response
            end
          else if (axi_rvalid && S_AXI_RREADY)
            begin
              // Read data is accepted by the master
              axi_rvalid <= 1'b0;
            end
        end
    end

  // Output register or memory read data
  always @( posedge S_AXI_ACLK )
    begin
      if ( S_AXI_ARESETN == 1'b0 )
        begin
          axi_rdata  <= 0;
          source_sync_read_snapshot <= 64'd0;
        end
      else
        begin
          // When there is a valid read address (S_AXI_ARVALID) with
          // acceptance of read address by the slave (axi_arready),
          // output the read dada
          if (slv_reg_rden)
            begin
              axi_rdata <= reg_data_out;     // register read data
              // REG4 returns the live low word and freezes its matching
              // high word for REG5. Writes retain their existing meanings.
              if (axi_araddr[ADDR_LSB+OPT_MEM_ADDR_BITS:ADDR_LSB] == 3'h4)
                source_sync_read_snapshot <= source_sync_diagnostic;
            end
        end
    end

  // end of AXI-Lite interface ==================================================

  /* Zorro control-input synchronizers.  ASYNC_REG keeps each chain's
   * stages placed together; widths match the deepest stage actually
   * consumed (Z2 needs 5 znAS stages, Z3 samples znFCS/znDS after two).
   * The Z3-phase data/address inputs are deliberately NOT chained here:
   * they are sampled against the strobe edges by design (see z3_din_*). */
  (* ASYNC_REG = "TRUE" *) reg [4:0] znAS_sync;
  (* ASYNC_REG = "TRUE" *) reg [2:0] znUDS_sync;
  (* ASYNC_REG = "TRUE" *) reg [2:0] znLDS_sync;
  (* ASYNC_REG = "TRUE" *) reg [2:0] zREAD_sync;

  (* ASYNC_REG = "TRUE" *) reg [1:0] znFCS_sync;
  (* ASYNC_REG = "TRUE" *) reg [1:0] zDOE_sync = 0;
  (* ASYNC_REG = "TRUE" *) reg [1:0] znDS1_sync;
  (* ASYNC_REG = "TRUE" *) reg [1:0] znDS0_sync;
  (* ASYNC_REG = "TRUE" *) reg [1:0] znRST_sync;
  (* ASYNC_REG = "TRUE" *) reg [2:0] znCFGIN_sync;

  reg [23:0] zaddr; // zorro 2 address
  reg [23:0] zaddr_sync;
  reg [23:0] zaddr_sync2;
  reg [15:0] zdata_in_sync;
  reg [15:0] zdata_in_sync2;
  reg z2_addr_valid;
  reg [23:0] z2_mapped_addr;
  reg z2_read;
  reg z2_write;
  reg z2_datastrobe_synced;
  reg z2_write_fast = 0;
  reg z2addr_ddr_write;
  reg z2addr_in_ram;
  reg z2addr_in_reg;
  reg z2addr_autoconfig;
  reg [31:0] ram_low  ;//= 32'h600000;
  reg [31:0] ram_high ;//= 32'ha00000;
  reg [31:0] reg_low  ;//= 32'h601000;
  reg [31:0] reg_high ;//= 32'h602000;
  reg z2_uds;
  reg z2_lds;

  reg [31:0] z3_ram_low  ;//= 32'h50000000;
  reg [31:0] z3_fast_low ;
  reg [31:0] z3_ram_high ;//= 32'h50000000 + `Z3_RAM_SIZE -4;
  reg [31:0] z3_fast_high;
  // Precomputed subtrahend so the fast-window translation stays a single
  // subtraction: z3addr - z3_fast_ddr_delta, with the AXI side adding
  // ARM_MEMORY_START back, yields Z3_FASTRAM_ARM_BASE + (z3addr - z3_fast_low).
  reg [31:0] z3_fast_ddr_delta;
  reg [31:0] z3_reg_low  ;//= 32'h50001000;
  reg [31:0] z3_reg_high ;//= 32'h50002000;
  reg [15:0] data_z3_hi16;
  reg [15:0] data_z3_low16;
  reg z3_curpic = 0;
  // issue #25: registered copy of slv_reg6[0]. The PS sets it once the Zynq is
  // up and the Z3 fast-RAM DDR window is ready, gating the fast-RAM autoconfig PIC.
  reg fastram_ready = 0;
  // Zorro III memory writes have two paths, chosen by the PS in slv_reg6[1].
  // 1 (fast): the strobes are read one clock after the first is seen, and
  // DTACK goes out in the clock that posts the write to AXI. 0 (safe): the
  // strobes are read a clock later and DTACK waits for the AXI handshake, as
  // in every bitstream before this bit existed. The bit powers up as 0. A
  // cycle keeps the path it found when it left Z3_IDLE.
  reg z3_write_fast_req = 0;
  reg z3_write_fast = 0;
  // slv_reg6[2] adds the early path for writes to card memory: DTACK goes out
  // on the first edge that knows the address, before the master's data
  // strobes. The Zorro III specification allows that ("the bus master
  // doesn't sample /DTACK until after the data strobes are asserted, so a
  // slave can actually assert /DTACK any time after /FCS"); the data is taken
  // at the strobes and posted when all four have settled. A write that
  // cannot be posted yet (the one before it still waits for AXI) takes the
  // path of slv_reg6[1]. slv_reg6[3] turns on the read-ahead line for card
  // memory (see mpf_buf). Both power up as 0.
  reg z3_write_early = 0;
  reg z3_read_ahead = 0;
  reg [31:0] z3_early_addr = 0;
  reg [31:0] z3_early_data = 0;
  reg [3:0]  z3_early_strobes = 0;

  reg [15:0] z3_din_high_s2;
  reg [15:0] z3_din_low_s2;
  reg [31:0] z3addr;
  reg [31:0] last_z3addr;
  reg [31:0] z3addr2;
  reg [31:0] z3_mapped_addr;
  reg [31:0] z3_read_addr;
  reg [15:0] z3_read_data;
  reg z3_fcs_state;
  // The cycle the FSM is working on has ended on the bus: /FCS is high, or
  // was high since the FSM left idle and another cycle has begun since.
  reg z3_cycle_lost = 0;
  wire z3_cycle_over = z3_fcs_state || z3_cycle_lost;
  reg z3_end_cycle;

  reg z3addr_in_ram;
  reg z3addr_in_reg;
  reg z3addr_autoconfig;
  // The decode of a cycle ahead of z3addr_in_ram, for the early write path
  // and the read-ahead line. z3addr2 is the address as sampled one clock
  // ago, so on the edge that sees /FCS fall it already holds the address of
  // the new cycle. Card memory is what lies above the small windows of the
  // main board (offsets from 0x10000) and the fast RAM board.
  reg [31:0] z3_mem_low = 0;   // first address past the small windows; 0: not configured
  wire       z3pre_main = (z3_mem_low != 0) && (z3addr2 >= z3_mem_low) && (z3addr2 < z3_ram_high);
`ifdef VARIANT_Z3_FASTRAM
  wire       z3pre_fast = (z3addr2 >= z3_fast_low) && (z3addr2 < z3_fast_high);
`else
  wire       z3pre_fast = 1'b0;
`endif
  // /FCS falls on this edge, on an address in card memory
  wire       z3pre_mem_now = (znFCS_sync[1:0] == 2'b10) && (z3pre_main || z3pre_fast);
  reg        z3pre_mem = 0;    // ... fell on the edge before

`ifdef ZORRO3
  reg ZORRO3 = 1;
`else
  reg ZORRO3 = 0;
`endif
  reg dataout_z3;
  reg dataout_enable;
  reg slaven;
  reg dtack;

  reg z_reset;
  reg z_reset_delayed;
  reg z_cfgin;
  reg z3_confdone;

  reg zorro_read;
  reg zorro_write;

  reg zorro_interrupt_req = 0;
  reg zorro_interrupt_pulse = 1;
  assign ZORRO_INT6 = zorro_interrupt_pulse;

  reg [15:0] data_in;
  reg [31:0] rr_data;
  reg [15:0] data_out;
  reg [15:0] regdata_in;

  // ram arbiter
  reg zorro_ram_read_request;
  reg zorro_ram_write_request;
  reg [31:0] zorro_ram_write_data;
  reg [3:0] zorro_ram_write_bytes;

  // Z3 read preload; the original design notes A2000 data bus glitches when 0.
  // Z2 reads don't preload it: driving 0xffff while the read data was fetched
  // kept an A2000 with a 68040 card from booting (MNT 93501420 dropped it too).
  reg [15:0] default_data = 'hffff;
  reg [1:0] zorro_write_capture_bytes;
  reg [15:0] zorro_write_capture_data;

  // z3 strobes
  reg z3_ds3;
  reg z3_ds2;
  reg z3_ds1;
  reg z3_ds0;

  // level shifter direction pins
  assign ZORRO_DATADIR     = ZORRO_DOE & (dataout_enable | dataout_z3); // d2-d9  d10-15, d0-d1
  assign ZORRO_ADDRDIR     = ZORRO_DOE & (dataout_z3); // a16-a23 <- input  a8-a15 <- input
  assign ZORRO_ADDRDIR2    = 0;
  assign ZORRO_NBRN = 1; // TODO busmastering

  // data/addr out signals are gated by master's DOE signal
  wire ZORRO_DATA_T = ~(ZORRO_DOE & (dataout_enable | dataout_z3));
  wire ZORRO_ADDR_T = ~(ZORRO_DOE & dataout_z3);
  wire [15:0] ZORRO_DATA_IN;
  wire [22:0] ZORRO_ADDR_IN;

  // autoconf output signal
  reg z_confout = 0;
  assign ZORRO_NCFGOUT = ZORRO_NCFGIN?1'b1:(~z_confout);

  reg z_ovr = 0;
`ifdef ZORRO3
  wire [31:0] z3_addr_phase_bus = {ZORRO_DATA_IN[15:8], ZORRO_ADDR_IN[22:1], 2'b00};
  wire z3_addr_phase_autoconfig = (z3_addr_phase_bus[31:16] == 16'hff00);
  wire z3_addr_phase_in_reg = (z3_addr_phase_bus >= z3_reg_low) && (z3_addr_phase_bus < z3_reg_high);
`ifdef VARIANT_Z3_FASTRAM
  wire z3_addr_phase_in_ram = ((z3_addr_phase_bus >= z3_ram_low) && (z3_addr_phase_bus < z3_ram_high)) ||
                              ((z3_addr_phase_bus >= z3_fast_low) && (z3_addr_phase_bus < z3_fast_high));
`else
  wire z3_addr_phase_in_ram = (z3_addr_phase_bus >= z3_ram_low) && (z3_addr_phase_bus < z3_ram_high);
`endif
  // Autoconfig claims must still be qualified by raw /CFGIN so ZZ9000 does not
  // assert /SLAVE+/CINH while another card owns the autoconfig slot.  Do not use
  // the synchronized z_cfgin here: its ACLK latency is too slow for the Z3
  // address phase, where /SLAVE+/CINH must be valid shortly after /FCS falls.
  wire z3_addr_phase_match = (!z_confout && !ZORRO_NCFGIN && z3_addr_phase_autoconfig) ||
                             (z_confout && (z3_addr_phase_in_reg || z3_addr_phase_in_ram));
  wire z3_fcs_reset = !ZORRO_NIORST;
  wire z3_nslave_out;
  wire z3_ncinh_out;
  wire z3_addr_phase_claim = z3_ncinh_out;

  // Use /FCS as a DDR output clock: the falling edge captures the decoded
  // address-phase claim, and the rising edge releases it for the next cycle.
  ODDR #(
    .DDR_CLK_EDGE("OPPOSITE_EDGE"),
    .INIT(1'b1),
    .SRTYPE("ASYNC")
  ) z3_nslave_oddr (
    .Q(z3_nslave_out),
    .C(ZORRO_NFCS),
    .CE(1'b1),
    .D1(1'b1),
    .D2(!z3_addr_phase_match),
    .R(1'b0),
    .S(z3_fcs_reset)
  );

  ODDR #(
    .DDR_CLK_EDGE("OPPOSITE_EDGE"),
    .INIT(1'b0),
    .SRTYPE("ASYNC")
  ) z3_ncinh_oddr (
    .Q(z3_ncinh_out),
    .C(ZORRO_NFCS),
    .CE(1'b1),
    .D1(1'b0),
    .D2(z3_addr_phase_match),
    .R(z3_fcs_reset),
    .S(1'b0)
  );

  assign ZORRO_NCINH = z3_ncinh_out; // inverse
  assign ZORRO_NSLAVE = z3_nslave_out;
`else
  assign ZORRO_NCINH = z_ovr?1'b1:1'b0; // inverse
  assign ZORRO_NSLAVE = (ZORRO_DOE & slaven)?1'b0:1'b1; // cannot gate by FCS for Z2
`endif
`ifdef ZORRO3
  // DOE turns the data drivers and DTACK on at the pins. A read that the
  // card can answer before DOE (the read-ahead line) would otherwise get
  // both at the same instant, and the bus transceivers take longer to turn
  // round than the DTACK transistor does to pull. While the card drives
  // data, DTACK therefore waits until DOE has been seen up for a clock
  // (zDOE_sync[1]): the drivers have been on for 10 to 20 ns by then.
  // Writes do not drive data and keep DTACK from the DOE pin.
  wire dtack_pin = dtack & (zDOE_sync[1] | ~(dataout_enable | dataout_z3));
`else
  wire dtack_pin = dtack;
`endif
`ifdef ZORRO_BUS_PROBE
  // bus probe experiment: DTACK straight from the data strobe pins while the
  // state machine has a memory write armed
  reg bp_gate_armed = 0;
  wire bp_gate_dtack = bp_gate_armed &&
                       !(ZORRO_NUDS && ZORRO_NLDS && ZORRO_NDS1 && ZORRO_NDS0);
  assign ZORRO_NDTACK = (ZORRO_DOE & (dtack_pin | bp_gate_dtack)) ?1'b1:1'b0;
`else
  assign ZORRO_NDTACK = (ZORRO_DOE & dtack_pin) ?1'b1:1'b0; // inverse, pull-down transistor on output
`endif
  wire [22:0] z3_addr_out = {data_z3_low16, 7'bZZZ_ZZZZ}; // FIXME this creates tri-cell warning?
  //wire [22:0] z3_addr_out = {data_z3_low16, 7'b111_1111}; // FIXME this creates tri-cell warning?

  genvar i;

  generate
    for (i=0; i < 16; i=i+1) begin : ZORRO_DATABUS
      IOBUF u_iobuf_dq
           (
            .I  (ZORRO3 ? data_z3_hi16[i] : data_out[i]),
            .T  (ZORRO_DATA_T),
            .IO (ZORRO_DATA[i]),
            .O  (ZORRO_DATA_IN[i])
            );
    end
  endgenerate

  generate
    for (i=0; i < 23; i=i+1) begin : ZORRO_ADDRBUS
      IOBUF u_iobuf_dq
           (
            .I  (z3_addr_out[i]),
            .T  (ZORRO_ADDR_T),
            .IO (ZORRO_ADDR[i]),
            .O  (ZORRO_ADDR_IN[i])
            );
    end
  endgenerate

`ifdef VARIANT_FW20
    assign arm_interrupt = zorro_ram_write_request | zorro_ram_read_request;
`else
    assign arm_interrupt = video_control_vblank_in[1];
`endif
  // -- synchronizers ------------------------------------------
  always @(posedge S_AXI_ACLK) begin
    znUDS_sync  <= {znUDS_sync[1:0],ZORRO_NUDS};
    znLDS_sync  <= {znLDS_sync[1:0],ZORRO_NLDS};
    znAS_sync   <= {znAS_sync[3:0],ZORRO_NCCS};
    zREAD_sync  <= {zREAD_sync[1:0],ZORRO_READ};

    znDS1_sync  <= {znDS1_sync[0],ZORRO_NDS1};
    znDS0_sync  <= {znDS0_sync[0],ZORRO_NDS0};
    znFCS_sync  <= {znFCS_sync[0],ZORRO_NFCS};
    zDOE_sync   <= {zDOE_sync[0],ZORRO_DOE};
    znCFGIN_sync<= {znCFGIN_sync[1:0],ZORRO_NCFGIN};

    znRST_sync  <= {znRST_sync[0],ZORRO_NIORST};

    // Z2 ------------------------------------------------
`ifdef ZORRO2
    // READ and nAS can happen dangerously close to each other. so we delay
    // the recognition of a valid Z2 cycle 2 clocks more than the other signals.
    z2_addr_valid <= (znAS_sync[4]==0 && znAS_sync[3]==0);
    z2_read  <= (zREAD_sync[2] == 1'b1);
    z2_write <= (zREAD_sync[2] == 1'b0);

    zaddr <= ZORRO_ADDR_IN[22:0];
    zaddr_sync  <= zaddr;
    zaddr_sync2 <= zaddr_sync;

    z2_mapped_addr <= {zaddr_sync2[22:0],1'b0};

    z2_datastrobe_synced <= ((znUDS_sync[2]==0 && znUDS_sync[1]==0) || (znLDS_sync[2]==0 && znLDS_sync[1]==0));
    z2_uds <= (znUDS_sync[2]==0 && znUDS_sync[1]==0);
    z2_lds <= (znLDS_sync[2]==0 && znLDS_sync[1]==0);

    zdata_in_sync2 <= ZORRO_DATA_IN;
    zdata_in_sync <= zdata_in_sync2;

    z2addr_in_ram <= (z2_mapped_addr>=ram_low && z2_mapped_addr<ram_high);
    // Within the board, only offsets 0x8000 and up go straight to DDR.
    // Autoconfig aligns the base to 64 KiB.
    z2addr_ddr_write <= z2_mapped_addr[23:16] != ram_low[23:16] || z2_mapped_addr[15];
    z2addr_in_reg <= (z2_mapped_addr>=reg_low && z2_mapped_addr<reg_high);

    // FIXME was 1
    if (znAS_sync[4]==0 && z2_mapped_addr>=`AUTOCONF_LOW && z2_mapped_addr<`AUTOCONF_HIGH)
      z2addr_autoconfig <= 1'b1;
    else
      z2addr_autoconfig <= 1'b0;
`endif

    // Z3 ------------------------------------------------
`ifdef ZORRO3
    // sample z3addr on falling edge of /FCS
    // according to Z3 spec, we have max 25ns to react to falling FCS.
    case (znFCS_sync[1:0])
      2'b01: begin
        z3_fcs_state <= 1;
        z3addr <= 0;
      end
      2'b10: begin
        z3_fcs_state <= 0;
        z3addr <= z3addr2;
      end
    endcase

    z3addr2 <= {ZORRO_DATA_IN[15:8],ZORRO_ADDR_IN[22:1],2'b00};
`ifdef VARIANT_Z3_FASTRAM
    z3addr_in_ram <= ((z3addr >= z3_ram_low) && (z3addr < z3_ram_high) || (z3addr >= z3_fast_low) && (z3addr < z3_fast_high));
`else
    z3addr_in_ram <= (z3addr >= z3_ram_low) && (z3addr < z3_ram_high);
`endif
    z3addr_in_reg <= (z3addr >= z3_reg_low) && (z3addr < z3_reg_high);
    z3pre_mem <= z3pre_mem_now;

    z3_ds0 <= ~znDS0_sync[1];
    z3_ds1 <= ~znDS1_sync[1];
    z3_ds2 <= ~znLDS_sync[1];
    z3_ds3 <= ~znUDS_sync[1];

    z3addr_autoconfig <= (z3addr[31:16]=='hff00);

`ifdef VARIANT_Z3_FASTRAM
    // Fast-window accesses translate to the fixed Z3_FASTRAM_ARM_BASE DDR
    // range instead of reusing the main-window offset (see define above).
    // While the fast PIC is unconfigured, z3_fast_high is 0 and the main
    // mapping is used. The comparators mirror z3addr_in_ram above, so
    // synthesis shares them. Fast-mapped offsets start at 0x1fe10000 and
    // can never alias the <0x2000 register decode or the 0x2000..0x10000
    // eth/USB/bootrom sub-windows.
    if ((z3addr >= z3_fast_low) && (z3addr < z3_fast_high))
      z3_mapped_addr <= (z3addr-z3_fast_ddr_delta);
    else
      z3_mapped_addr <= (z3addr-z3_ram_low);
`else
    z3_mapped_addr <= (z3addr-z3_ram_low);
`endif

    z3_din_high_s2 <= ZORRO_DATA_IN;       //zD[15:0];
    z3_din_low_s2  <= ZORRO_ADDR_IN[22:7]; //zA[22:7];

    zorro_read  <= zREAD_sync[0];
    zorro_write <= ~zREAD_sync[0];
`endif

    z_reset_delayed <= (znRST_sync==2'b00);
    z_reset <= z_reset_delayed;
    z_cfgin <= (znCFGIN_sync==3'b000);
  end // always @ (posedge S_AXI_ACLK)

  reg [15:0] REVISION = 'h7a09; // z9

  localparam [15:0] SDK_REG_MAGIC_VALUE = 16'h5a39;
  localparam [15:0] SDK_REG_VERSION = 16'h0200;
  localparam [15:0] SDK_REG_MAGIC = 16'h0100;
  localparam [15:0] SDK_REG_VERSION_OFFS = 16'h0102;
  localparam [15:0] SDK_REG_DOORBELL = 16'h0108;
  localparam [15:0] SDK_REG_STATUS = 16'h010a;
  localparam [15:0] SDK_REG_IRQ_ACK = 16'h010c;
  // Z3 word writes on the low data lane arrive with bit 1 set in REGWRITE.
  localparam [15:0] SDK_REG_DOORBELL_Z3_LO = 16'h010a;
  localparam [15:0] SDK_REG_IRQ_ACK_Z3_LO = 16'h010e;
  localparam [15:0] SDK_REG_DIAG_WRITE = 16'h0110;
  localparam [15:0] SDK_REG_DIAG_WRITE_LO = 16'h0112;
  localparam [15:0] SDK_REG_DIAG_DATA = 16'h0114;
  localparam [15:0] SDK_REG_DIAG_DATA_LO = 16'h0116;
  localparam [15:0] SDK_REG_DIAG_Z3ADDR = 16'h0118;
  localparam [15:0] SDK_REG_DIAG_Z3ADDR_LO = 16'h011a;
  // Generation-2 aperture contract. Host offsets are 0x111c/0x111e because
  // the direct-register PIC starts 0x1000 bytes into the board window.
  // The ARM separately reads the exact aperture byte count through AXI slot 7.
  localparam [15:0] SDK_REG_APERTURE_INFO = 16'h011c;
  localparam [15:0] SDK_REG_APERTURE_INFO_LO = 16'h011e;
  localparam [15:0] SDK_APERTURE_ACK_TOKEN = 16'ha502;
`ifdef ZORRO3
  localparam [31:0] SDK_APERTURE_INFO_VALUE = 32'h00000000;
  localparam [31:0] SDK_APERTURE_SIZE_VALUE = 32'h00000000;
`elsif VARIANT_2MB
  // 0x5a magic, generation 2, VALID|HOST_WINDOW, 2 MiB.
  localparam [31:0] SDK_APERTURE_INFO_VALUE = 32'h5a020502;
  localparam [31:0] SDK_APERTURE_SIZE_VALUE = 32'h00200000;
`else
  // 0x5a magic, generation 2, VALID|PIP_POOL|HOST_WINDOW, 4 MiB.
  localparam [31:0] SDK_APERTURE_INFO_VALUE = 32'h5a020704;
  localparam [31:0] SDK_APERTURE_SIZE_VALUE = 32'h00400000;
`endif
  // Diagnostic snapshot of one accepted 16-beat native-capture write burst.
  // The host-visible offsets are 0x1120..0x116e because the direct-register
  // PIC starts 0x1000 bytes into the board window.
  localparam [15:0] VCAP_PROBE_DATA_BASE = 16'h0120;
  localparam [15:0] VCAP_PROBE_META = 16'h0160;
  localparam [15:0] VCAP_PROBE_META_LO = 16'h0162;
  localparam [15:0] VCAP_PROBE_TARGET = 16'h0164;
  localparam [15:0] VCAP_PROBE_TARGET_LO = 16'h0166;
  localparam [15:0] VCAP_PROBE_AWADDR = 16'h0168;
  localparam [15:0] VCAP_PROBE_AWADDR_LO = 16'h016a;
  localparam [15:0] VCAP_PROBE_CONTROL = 16'h016c;
  localparam [15:0] VCAP_PROBE_CONTROL_LO = 16'h016e;
  localparam [15:0] VCAP_PROBE_SAMPLER_DATA_BASE = 16'h0170;
  localparam [15:0] VCAP_PROBE_SAMPLER_TARGET = 16'h01b0;
  localparam [15:0] VCAP_PROBE_SAMPLER_TARGET_LO = 16'h01b2;
  localparam [15:0] VCAP_PROBE_SAMPLER_CONTEXT = 16'h01b4;
  localparam [15:0] VCAP_PROBE_SAMPLER_CONTEXT_LO = 16'h01b6;
  localparam [15:0] VCAP_PROBE_SAMPLER_CONFIG = 16'h01b8;
  localparam [15:0] VCAP_PROBE_SAMPLER_CONFIG_LO = 16'h01ba;
  localparam [15:0] VCAP_PROBE_OWNER_BASE = 16'h01c0;
  // Atomic field diagnostic bundle. Host-visible offsets are 0x1200..0x123f.
  localparam [15:0] VCAP_DIAG_CAPABILITY = 16'h0200;
  localparam [15:0] VCAP_DIAG_CAPABILITY_LO = 16'h0202;
  localparam [15:0] VCAP_DIAG_BUILD_ID = 16'h0204;
  localparam [15:0] VCAP_DIAG_BUILD_ID_LO = 16'h0206;
  localparam [15:0] VCAP_DIAG_VARIANT_ID = 16'h0208;
  localparam [15:0] VCAP_DIAG_VARIANT_ID_LO = 16'h020a;
  localparam [15:0] VCAP_DIAG_STATUS = 16'h020c;
  localparam [15:0] VCAP_DIAG_STATUS_LO = 16'h020e;
  localparam [15:0] VCAP_DIAG_DATA_BASE = 16'h0210;
`ifdef ZORRO3
  localparam VCAP_DIAG_VARIANT_Z3 = 1'b1;
`else
  localparam VCAP_DIAG_VARIANT_Z3 = 1'b0;
`endif
`ifdef VARIANT_Z3_FASTRAM
  localparam VCAP_DIAG_VARIANT_FASTRAM = 1'b1;
`else
  localparam VCAP_DIAG_VARIANT_FASTRAM = 1'b0;
`endif
`ifdef ZORRO3
`ifdef VARIANT_Z3_FASTRAM
  // The ARM mirrors this bit through REG7 so firmware fails closed when its
  // 0x2fe00000 map meets an older bitstream.
  localparam VCAP_DIAG_VARIANT_FASTRAM_2FE_BASE = 1'b1;
`else
  localparam VCAP_DIAG_VARIANT_FASTRAM_2FE_BASE = 1'b0;
`endif
`else
  localparam VCAP_DIAG_VARIANT_FASTRAM_2FE_BASE = 1'b0;
`endif
`ifdef VARIANT_2MB
  localparam VCAP_DIAG_VARIANT_2MB = 1'b1;
`else
  localparam VCAP_DIAG_VARIANT_2MB = 1'b0;
`endif
`ifdef VARIANT_AUTOBOOT
  localparam VCAP_DIAG_VARIANT_AUTOBOOT = 1'b1;
`else
  localparam VCAP_DIAG_VARIANT_AUTOBOOT = 1'b0;
`endif
  localparam [1:0] VCAP_DIAG_VARIANT_RGB_MODE = `VCAP_RGB_MODE;
  localparam [31:0] VCAP_DIAG_VARIANT_VALUE = {
      16'h0001, 7'h00, VCAP_DIAG_VARIANT_FASTRAM_2FE_BASE,
      VCAP_DIAG_VARIANT_AUTOBOOT,
      VCAP_DIAG_VARIANT_RGB_MODE, (`VCAP_CSYNC_VSYNC != 0),
      (`VCAP_FULLRATE_INT != 0), VCAP_DIAG_VARIANT_2MB,
      VCAP_DIAG_VARIANT_FASTRAM, VCAP_DIAG_VARIANT_Z3
  };
  // REG7's lower bits are the existing Z2 aperture byte count. Bit 31 is
  // zero on every older Z3 image, allowing new firmware to withhold Fast
  // RAM. Bit 30 marks the video formatter's output gamma LUT (OP_GAMMA);
  // older bitstreams read zero there and firmware must keep gamma off.
  // Bit 29 marks the formatter's scan-out format override (OP_COLORMODE
  // value 4, big-endian RGB 4-4-4-4); firmware must not send it without.
  // Bit 28: slv_reg6[1] selects the Zorro III memory write path (see
  // z3_write_fast). A bitstream without it has one path and ignores the bit.
  // Bit 27: slv_reg6[2] and slv_reg6[3] select the early write path and the
  // read-ahead line (see z3_write_early).
  // Bit 26: on Zorro II slv_reg6[2:1] selects safe (00), fast (01)
  // or fastest (11) writes. Reads keep the same timing.
`ifdef ZORRO3
  localparam [31:0] MNTZORRO_CAP_Z3_WRITE_PATHS = 32'h10000000;
  localparam [31:0] MNTZORRO_CAP_Z3_EARLY       = 32'h08000000;
  localparam [31:0] MNTZORRO_CAP_Z2_WRITE_PATHS = 32'h00000000;
`else
  localparam [31:0] MNTZORRO_CAP_Z3_WRITE_PATHS = 32'h00000000;
  localparam [31:0] MNTZORRO_CAP_Z3_EARLY       = 32'h00000000;
  localparam [31:0] MNTZORRO_CAP_Z2_WRITE_PATHS = 32'h04000000;
`endif
  localparam [31:0] MNTZORRO_CAPABILITY_VALUE =
      (VCAP_DIAG_VARIANT_FASTRAM_2FE_BASE ? 32'h80000000 : 32'h00000000) |
      32'h40000000 | 32'h20000000 | MNTZORRO_CAP_Z3_WRITE_PATHS |
      MNTZORRO_CAP_Z3_EARLY | MNTZORRO_CAP_Z2_WRITE_PATHS;
  // Raw sampler words immediately before the configured horizontal crop.
  // Host-visible direct-register offsets are 0x12e0 and 0x1300..0x13ff.
  localparam [15:0] VCAP_PRE_CROP_PROBE_META = 16'h02e0;
  localparam [15:0] VCAP_PRE_CROP_PROBE_META_LO = 16'h02e2;
  localparam [15:0] VCAP_PRE_CROP_PROBE_TARGET = 16'h02e4;
  localparam [15:0] VCAP_PRE_CROP_PROBE_TARGET_LO = 16'h02e6;
  localparam [15:0] VCAP_PRE_CROP_PROBE_CONTEXT = 16'h02e8;
  localparam [15:0] VCAP_PRE_CROP_PROBE_CONTEXT_LO = 16'h02ea;
  localparam [15:0] VCAP_PRE_CROP_PROBE_CONFIG = 16'h02ec;
  localparam [15:0] VCAP_PRE_CROP_PROBE_CONFIG_LO = 16'h02ee;
  localparam [15:0] VCAP_PRE_CROP_PROBE_DATA_BASE = 16'h0300;
  // Host-visible offsets are 0x1400..0x1414 after the direct-register
  // aperture's 0x1000-byte base is added.
  localparam [15:0] VCAP_LIVE_CAPABILITY = 16'h0400;
  localparam [15:0] VCAP_LIVE_CAPABILITY_LO = 16'h0402;
  localparam [15:0] VCAP_LIVE_STATUS = 16'h0404;
  localparam [15:0] VCAP_LIVE_STATUS_LO = 16'h0406;
  localparam [15:0] VCAP_LIVE_APPLIED_RAW = 16'h0408;
  localparam [15:0] VCAP_LIVE_APPLIED_RAW_LO = 16'h040a;
  localparam [15:0] VCAP_LIVE_EFFECTIVE_CROP = 16'h040c;
  localparam [15:0] VCAP_LIVE_EFFECTIVE_CROP_LO = 16'h040e;
  localparam [15:0] VCAP_LIVE_STAGED_RAW_HI = 16'h0410;
  localparam [15:0] VCAP_LIVE_STAGED_RAW_LO = 16'h0412;
  localparam [15:0] VCAP_LIVE_COMMIT = 16'h0414;
  localparam [31:0] VCAP_LIVE_CAPABILITY_VALUE = 32'h564c010f;
  localparam [15:0] VCAP_LIVE_COMMIT_TOKEN = 16'hca1b;
  // Runtime capture-phase control over the E7M MMCM fine phase shift.
  // Host-visible direct-register offsets are 0x1240..0x124e. One step moves
  // every fine-phase CLKOUT by 1/56 of the VCO period (~78 ps at 32xE7M);
  // a full capture-clock turn is 448 steps. Targets are signed steps
  // relative to the routed build phase, range -255..255.
  localparam [15:0] VCAP_PHASE_CAPABILITY = 16'h0240;
  localparam [15:0] VCAP_PHASE_CAPABILITY_LO = 16'h0242;
  localparam [15:0] VCAP_PHASE_TARGET_HI = 16'h0244;
  localparam [15:0] VCAP_PHASE_TARGET_LO = 16'h0246;
  localparam [15:0] VCAP_PHASE_COMMIT = 16'h0248;
  localparam [15:0] VCAP_PHASE_COMMIT_LO = 16'h024a;
  localparam [15:0] VCAP_PHASE_STATUS = 16'h024c;
  localparam [15:0] VCAP_PHASE_STATUS_LO = 16'h024e;
`ifdef VCAP_C28
  localparam [31:0] VCAP_PHASE_CAPABILITY_VALUE = 32'h56510206;
`else
  localparam [31:0] VCAP_PHASE_CAPABILITY_VALUE = 32'h56510106;
`endif
  localparam [15:0] VCAP_CLOCK_STATUS = 16'h0250;
  localparam [15:0] VCAP_CLOCK_COUNTS = 16'h0254;
  localparam [15:0] VCAP_CAL_STATUS = 16'h0260;
  localparam [15:0] VCAP_CAL_ARM = 16'h0264;
  localparam [15:0] VCAP_CAL_ADDRESS = 16'h026a;
  localparam [15:0] VCAP_CAL_DATA = 16'h026c;
  localparam [15:0] VCAP_CAL_GEOMETRY = 16'h0270;
  // Frozen per-row timing paired with the 4x256 raw calibration pixels.
  // Host-visible offsets are 0x1274, 0x1278 and 0x127c.
  localparam [15:0] VCAP_CAL_META_CAPABILITY = 16'h0274;
  localparam [15:0] VCAP_CAL_META_ADDRESS = 16'h0278;
  localparam [15:0] VCAP_CAL_META_DATA = 16'h027c;
  // "VM", ABI version 1, twelve 32-bit words (three per captured row).
  localparam [31:0] VCAP_CAL_META_CAPABILITY_VALUE = 32'h564d010c;
  localparam [15:0] VCAP_PHASE_COMMIT_TOKEN = 16'hf05a;
  localparam [15:0] SDK_REG_OFFSET_MASK = 16'h0fff;
  localparam [31:0] SDK_CTRL_DOORBELL_CLEAR = 32'h20000000;
  localparam [31:0] SDK_CTRL_IRQ_ACK_CLEAR = 32'h10000000;

  // main FSM
  localparam RESET = 0;
  localparam Z2_CONFIGURING = 1;
  localparam Z2_IDLE = 2;
  localparam WAIT_WRITE = 3;
  localparam WAIT_WRITE2 = 4;
  localparam Z2_WRITE_FINALIZE = 5;
  localparam WAIT_READ = 6;
  localparam WAIT_READ2 = 7;
  localparam WAIT_READ3 = 8;

  localparam CONFIGURED = 9;
  localparam CONFIGURED_CLEAR = 10;
  localparam DECIDE_Z2_Z3 = 11;

  localparam Z3_IDLE = 12;
  localparam Z3_WRITE_UPPER = 13;
  localparam Z3_WRITE_LOWER = 14;
  localparam Z3_READ_UPPER = 15;
  localparam Z3_READ_LOWER = 16;
  localparam Z3_READ_DELAY = 17;
  localparam Z3_READ_DELAY1 = 18;
  localparam Z3_READ_DELAY2 = 19;
  localparam Z3_WRITE_PRE = 20;
  localparam Z3_WRITE_FINALIZE = 21;
  localparam Z3_ENDCYCLE = 22;
  localparam Z3_DTACK = 23;
  localparam Z3_CONFIGURING = 24;

  localparam Z2_REGWRITE = 25;
  localparam REGWRITE = 26;
  localparam REGREAD = 27;
  localparam Z2_REGREAD_POST = 28;
  localparam Z3_REGREAD_POST = 29;
  localparam Z3_REGWRITE = 30;
  localparam Z2_REGREAD = 31;
  localparam Z3_REGREAD = 32;

  localparam Z2_PRE_CONFIGURED = 34;
  localparam Z2_ENDCYCLE = 35;

  localparam WAIT_WRITE_DMA_Z2 = 36;
  localparam WAIT_WRITE_DMA_Z2_FINALIZE = 37;

  localparam RESET_DVID = 39;
  localparam COLD = 40;

  localparam WAIT_READ2B = 41; // delay states
  localparam WAIT_READ2C = 42;

  localparam WAIT_WRITE_DMA_Z3 = 43;

  localparam Z3_AUTOCONF_READ = 45;
  localparam Z3_AUTOCONF_WRITE = 46;
  localparam Z3_AUTOCONF_READ_DLY = 47;
  localparam Z3_AUTOCONF_READ_DLY2 = 48;

  localparam Z3_REGWRITE_PRE = 49;
  localparam Z3_REGREAD_PRE = 50;
  localparam Z3_WRITE_PRE2 = 51;
  localparam WAIT_WRITE_DMA_Z3_FINALIZE = 52;
  localparam WAIT_READ_DMA_Z3 = 54;
  localparam WAIT_READ_DMA_Z3B = 55;
  localparam WAIT_READ_DMA_Z3C = 56;
  
  localparam WAIT_READ2D = 57;
  localparam WAIT_READ3B = 58;
  localparam WAIT_READ3C = 59;
  localparam Z3_WRITE_FINALIZE2 = 60;
  localparam Z2_REGREAD_DTACK = 62;
  localparam Z3_RXPF_SERVE = 64;  // receive-window read-ahead: answer from the line
  localparam Z3_RD_DTACK = 66;    // Z3 read data is on the pins: assert DTACK
  localparam Z3_WRITE_EARLY = 68;   // early write: DTACK is out, wait for the strobes
  localparam Z3_WRITE_EARLY2 = 69;  // ... the strobes settle
  localparam Z3_WRITE_EARLY3 = 71;  // ... and have settled
  localparam Z3_WRITE_EARLY_POST = 74; // ... post the write
  localparam Z3_WRITE_EARLY_B = 72; // early write: DTACK is out, the address has arrived
  localparam Z3_MPF_SERVE = 73;     // read-ahead: the miss waits for the first beat of its line
`ifdef ZORRO_BUS_PROBE
  localparam Z3_WRITE_DELAY = 70;   // bus probe: DTACK later than the post
`endif
  localparam Z2_WRITE_FINALIZE2 = 61;

  reg [7:0] zorro_state = COLD;
  reg [7:0] dtack_counter;
`ifdef ZORRO2
  // experimentally found *2* for TF536
  // FIXME low values slow down z2 on a3000
  reg [5:0] dtack_timeout = 2; // number of cycles before we turn off our dtack signal
`else
  reg [5:0] dtack_timeout = 6; // number of cycles before we turn off our dtack signal
`endif

  reg [31:0] debug_counter = 0;

  reg [23:0] last_addr;
  reg [23:0] last_read_addr;
  reg [15:0] last_data;
  reg [15:0] last_read_data;

  reg [15:0] zaddr_regpart;
  reg [15:0] z3addr_regpart;
  reg [11:0] regread_addr; // every use masks with SDK_REG_OFFSET_MASK (12 bits)
  reg [15:0] regwrite_addr;

  reg [31:0] axi_reg0;
  reg [31:0] axi_reg1;
  reg [31:0] axi_reg2;
  reg [31:0] axi_reg3;
  reg [31:0] axi_reg4;
  reg [3:0] axi_reg5; // Amiga IRQ control: only bits 3:0 are consumed
  reg [20:0] eth_rx_frame_select;

  /* Receive-window read-ahead.  A 68k copying a frame out of the window
   * reads it front to back, one longword per Zorro cycle, and each of
   * those was a single-beat AXI read: about 280 ns of a 574 ns cycle on
   * an A3000/060 was the DDR round trip.  A miss in the window now asks
   * for a 16-beat INCR burst; the cycle is answered as soon as its own
   * beat lands and the rest fill rxpf_buf, so the following reads are
   * answered without touching AXI.
   *
   * A line is only ever used going forward: an address at or below the
   * last one it answered misses and goes back to DDR.  Polling the slot
   * header, which reads the same address until the ARM publishes a frame,
   * therefore always sees DDR.  Any Zorro write, and a change of the
   * presented slot, retires the line. */
  reg [31:0] rxpf_base = 0;    // DDR address of beat 0
  wire [31:0] rxpf_rx_addr = ((`RX_BACKLOG_ADDRESS - 32'h2000) + z3_mapped_addr +
                              {eth_rx_frame_select, 11'h0}) & 32'hfffffffc;
  // 16 beats, fewer near a 4 KB boundary (AXI bursts must not cross one)
  wire [4:0]  rxpf_beats = (rxpf_rx_addr[11:0] > 12'hfc0) ?
                             (5'd16 - rxpf_rx_addr[5:2]) : 5'd16;
  wire [31:0] rxpf_off = rxpf_rx_addr - rxpf_base;
  wire [3:0]  rxpf_hit_idx = rxpf_off[5:2];
  reg [31:0] rxpf_buf [0:15];
  reg [4:0]  rxpf_total = 0;   // beats asked for
  reg [4:0]  rxpf_got = 0;     // beats landed
  reg        rxpf_valid = 0;   // the line may answer reads
  reg [20:0] rxpf_select = 0;  // eth_rx_frame_select the line was filled for
  reg [31:0] rxpf_last = 0;    // last window offset the line answered
  reg [3:0]  rxpf_idx = 0;     // beat the current cycle wants

  /* Read-ahead for card memory (z3_read_ahead). A read of card memory was a
   * single-beat AXI read, and its DDR round trip is 180 ns of the 636 ns a
   * longword read takes on an A4000/060. A miss now asks DDR for a line of
   * up to 16 longwords and answers its own cycle with the first; reads
   * further up the line are answered from it. The longword after the last
   * one answered is kept ready: when /FCS falls on its address, the data
   * goes on the pins on that edge and DTACK follows on the next.
   *
   * A line holds what DDR held when it was read, and the ARM writes card
   * memory too. What a line may answer:
   *   - only addresses above the last one it answered. Reading an address
   *     again, as a poll does, always goes to DDR, and the answers of a line
   *     never come from an older moment than an answer before them;
   *   - nothing after any write cycle to the card (card memory, window or
   *     register), after any read of the card below board offset 0x10000
   *     (registers and windows, whether the ARM or DDR answers it), or after
   *     a change of the card's interrupt line: those are the ways the Amiga
   *     tells the ARM to change memory or learns that it has;
   *   - nothing MPF_MAX_AGE clocks after the line was asked for;
   *   - nothing after a Zorro or fabric reset. */
  localparam [11:0] MPF_MAX_AGE = 12'd1600;   // 16 us
  reg [31:0] mpf_zbase = 0;    // bus address of beat 0
  reg [31:0] mpf_zlast = 0;    // last bus address the line answered
  reg [31:0] mpf_buf [0:15];
  reg [4:0]  mpf_got = 0;      // beats landed
  reg        mpf_valid = 0;    // the line may answer reads
  reg [11:0] mpf_age = 0;      // clocks since the line was asked for
  reg        mpf_hit = 0;      // the address latched at /FCS is in the line
  reg [3:0]  mpf_hit_idx = 0;
  reg [31:0] mpf_next_addr = 0; // the bus address after the last one answered,
  reg [4:0]  mpf_next_idx = 0;  // its beat,
  reg [31:0] mpf_next_data = 0; // its data,
  reg        mpf_next_ok = 0;   // and whether the line may answer it
  reg        mpf_served = 0;   // this cycle was answered from the line
  wire [31:0] mpf_off = z3addr - mpf_zbase;
  wire [4:0]  mpf_beats = (z3_mapped_addr[11:0] > 12'hfc0) ?
                            (5'd16 - z3_mapped_addr[5:2]) : 5'd16;
  wire       mpf_fresh = mpf_valid && z3_read_ahead && (mpf_age < MPF_MAX_AGE);
  // /FCS falls on this edge for a read of the longword that is kept ready
  wire       mpf_next_now = z3pre_mem_now && zREAD_sync[0] && mpf_next_ok && mpf_valid &&
                            (z3addr2 == mpf_next_addr);
  // What retires the line on this very edge without a state of its own: a
  // hit on the same edge must not use what the registers still hold.
  wire       mpf_retire_now = (axi_reg5[1] && zorro_interrupt_pulse != axi_reg5[0]) ||
                              !z3_read_ahead;
  reg        rd_fill_mem = 0;      // the read-ahead fill in flight is a memory line
  reg        rd_req_fill_mem = 0;

  /* The m00 read port carries at most one transaction at a time, and its
   * state lives here rather than in zorro_state, so that leaving a Zorro
   * cycle (reset) cannot orphan it:
   *   requested  m00_axi_arvalid is up; it drops only on the edge where
   *              ARVALID && ARREADY, wherever zorro_state is by then;
   *   accepted   rd_out: the slave owes beats up to RLAST.
   * A new request goes out only when neither is true.  A Zorro reset does
   * not cancel a transaction -- AXI cannot -- it marks it rd_discard; the
   * beats are drained up to RLAST and dropped.  Only the fabric reset
   * (m00_axi_aresetn) clears the port outright. */
  reg        rd_out = 0;       // an accepted read still owes beats
  reg        rd_fill = 0;      // ... and it is a read-ahead fill
  reg        rd_discard = 0;   // ... and nobody wants its beats
  reg        rd_req_fill = 0;  // what the pending request will be once accepted
  // Zorro writes are posted: the bus may finish before the ACP responds.
  // Do not publish a subsequent request to ARM or issue m00 AR until all
  // previous writes have completed. AW/W can still be pending across reset.
  reg [3:0]  m00_write_outstanding = 0;
  // On either bus a fast write gets DTACK at or before the post.
  // If the fabric reset takes the posted write before its handshake,
  // it is posted again when the reset ends; the Zorro cycle may be long over
  // by then. On the safe path the cycle is still waiting for the handshake
  // and posts the write again itself.
  reg m00_write_lost = 0;
  wire m00_write_slot_idle = m00_axi_aresetn && !m00_write_lost &&
                             !m00_axi_awvalid_z3 && !m00_axi_wvalid_z3;
  wire m00_writes_drained = m00_write_slot_idle && !m00_write_outstanding;
  // Reserve count capacity before posting so the counter cannot wrap.
  wire m00_write_can_post = m00_write_slot_idle && !(&m00_write_outstanding);
  wire m00_write_transfer_done = (!m00_axi_awvalid_z3 || m00_axi_awready) &&
                                 (!m00_axi_wvalid_z3 || m00_axi_wready);
  // ARVALID powers up low (synthesis takes this as the flop's INIT value).
  initial m00_axi_arvalid = 1'b0;
  wire rd_idle = m00_writes_drained && !m00_axi_arvalid && !rd_out;

`ifdef ZORRO_BUS_PROBE
  /* Zorro III bus probe, for diagnostic builds (docs/zorro-bus-probe.md).
   * It times the cycles the card answers in S_AXI_ACLK clocks, as this
   * logic sees the signals:
   *   /FCS, the strobes, DOE   two clocks after the pin (synchronisers);
   *   DTACK                    one clock after the dtack register that
   *                            drives the pin, and only while DOE is up.
   * A figure from /FCS to DTACK therefore reads about 1.5 clocks shorter
   * than at the pins, and one from DTACK to the end of the cycle about 1.5
   * clocks longer. Figures from one /FCS edge to another are exact to a
   * clock.
   *
   * A cycle is counted when /FCS rises and takes the gap up to the next
   * /FCS with it, so the last cycle of a run is counted by whatever cycle
   * follows. BUS_PROBE_CONTROL also selects experimental changes to the
   * memory write path; an Amiga reset clears them. On the gate and early
   * paths DTACK at the pin follows a bus input, and its figures are exact
   * to a clock as well. */
  localparam [15:0] BUS_PROBE_CAPABILITY = 16'h0500;
  localparam [15:0] BUS_PROBE_CONTROL    = 16'h0504;
  localparam [15:0] BUS_PROBE_CYCLES     = 16'h0508;
  localparam [15:0] BUS_PROBE_GAPS       = 16'h050c;
  localparam [15:0] BUS_PROBE_SUM_STROBE = 16'h0510;
  localparam [15:0] BUS_PROBE_SUM_DTACK  = 16'h0514;
  localparam [15:0] BUS_PROBE_SUM_LOW    = 16'h0518;
  localparam [15:0] BUS_PROBE_SUM_GAP    = 16'h051c;
  localparam [15:0] BUS_PROBE_MIN        = 16'h0520;
  localparam [15:0] BUS_PROBE_MAX        = 16'h0524;
  localparam [15:0] BUS_PROBE_HIST_BASE  = 16'h0800;  // 256 longwords
  localparam [31:0] BUS_PROBE_CAPABILITY_VALUE = 32'h5a425001;  // "ZBP", version 1

  reg [15:0] bp_control = 0;
  reg        bp_clear = 0;
  reg [3:0]  bp_delay_count = 0;
  wire       bp_run         = bp_control[0];
  wire [1:0] bp_class       = bp_control[3:2];
  wire       bp_gate        = bp_control[4];
  wire       bp_early_ack   = bp_control[6];
  wire [3:0] bp_delay       = bp_control[11:8];

  (* ASYNC_REG = "TRUE" *) reg [1:0] bp_doe_sync = 0;
  wire bp_strobe = !(znDS0_sync[1] && znDS1_sync[1] && znLDS_sync[1] && znUDS_sync[1]);
  wire bp_dtack  = (dtack || (bp_gate_armed && bp_strobe)) && bp_doe_sync[1];
  wire bp_memory = |z3_mapped_addr[31:16];
  wire bp_class_hit =
      (bp_class == 2'd0) ? (bp_memory && (zorro_state == Z3_WRITE_PRE ||
                                          zorro_state == Z3_WRITE_EARLY)) :
      (bp_class == 2'd1) ? ((bp_memory && zorro_state == WAIT_READ_DMA_Z3) ||
                            (zorro_state == Z3_ENDCYCLE && mpf_served)) :
                           slaven;

  reg        bp_fcs_d = 1;
  reg [7:0]  bp_t = 0;          // clocks since /FCS fell
  reg [7:0]  bp_gap = 8'hff;    // clocks since /FCS rose; 255: too long ago
  reg [7:0]  bp_t_strobe = 0;
  reg [7:0]  bp_t_dtack = 0;
  reg        bp_seen_strobe = 0;
  reg        bp_seen_dtack = 0;
  reg        bp_seen_class = 0;
  reg        bp_void = 0;       // the cycle that cleared the probe is not counted
  reg        bp_pend = 0;       // a finished cycle waits for its gap
  reg [7:0]  bp_p_strobe = 0;
  reg [7:0]  bp_p_dtack = 0;
  reg [7:0]  bp_p_low = 0;
  reg        bp_commit = 0;
  reg        bp_c_gap_valid = 0;
  reg [7:0]  bp_c_strobe = 0;
  reg [7:0]  bp_c_dtack = 0;
  reg [7:0]  bp_c_low = 0;
  reg [7:0]  bp_c_gap = 0;
  reg [24:0] bp_cycles = 0;     // stops at 2^24, so the sums cannot wrap
  reg [24:0] bp_gaps = 0;
  reg [31:0] bp_sum_strobe = 0;
  reg [31:0] bp_sum_dtack = 0;
  reg [31:0] bp_sum_low = 0;
  reg [31:0] bp_sum_gap = 0;
  reg [7:0]  bp_min_strobe = 8'hff;
  reg [7:0]  bp_min_dtack = 8'hff;
  reg [7:0]  bp_min_low = 8'hff;
  reg [7:0]  bp_min_gap = 8'hff;
  reg [7:0]  bp_max_strobe = 0;
  reg [7:0]  bp_max_dtack = 0;
  reg [7:0]  bp_max_low = 0;
  reg [7:0]  bp_max_gap = 0;

  /* Four histograms of 64 one-clock bins, the last bin taking everything
   * longer: /FCS low, /FCS to DTACK, DTACK to the end of the cycle, and
   * the gap. One memory, read and written at one address: a counted cycle
   * walks its four bins (read, then write back plus one), a clear wipes
   * it, and otherwise the address is the register read's. */
  (* ram_style = "block" *) reg [31:0] bp_hist [0:255];
  reg [31:0] bp_hist_q = 0;
  reg [8:0]  bp_wipe = 0;       // bit 8: wiping, [7:0] the address
  reg [3:0]  bp_h_step = 0;     // 1,3,5,7 read a bin; 2,4,6,8 write it
  reg [5:0]  bp_h_low = 0;
  reg [5:0]  bp_h_dtack = 0;
  reg [5:0]  bp_h_react = 0;
  reg [5:0]  bp_h_gap = 0;
  reg        bp_h_gap_valid = 0;
  wire       bp_wiping = bp_wipe[8];
  wire [3:0] bp_h_step_m1 = bp_h_step - 4'd1;
  wire [1:0] bp_h_sel = bp_h_step_m1[2:1];
  wire [5:0] bp_h_bin = (bp_h_sel == 2'd0) ? bp_h_low :
                        (bp_h_sel == 2'd1) ? bp_h_dtack :
                        (bp_h_sel == 2'd2) ? bp_h_react : bp_h_gap;
  wire [7:0] bp_hist_addr = bp_wiping ? bp_wipe[7:0] :
                            (bp_h_step != 0) ? {bp_h_sel, bp_h_bin} :
                            z3addr_regpart[9:2];
  wire       bp_hist_we = bp_wiping ||
                          (bp_h_step != 0 && !bp_h_step[0] &&
                           (bp_h_sel != 2'd3 || bp_h_gap_valid));
  wire [31:0] bp_hist_wdata = bp_wiping ? 32'd0 : bp_hist_q + 1'b1;

  function [5:0] bp_bin(input [7:0] clocks);
    bp_bin = (clocks > 8'd63) ? 6'd63 : clocks[5:0];
  endfunction

  integer bp_i;
  initial for (bp_i = 0; bp_i < 256; bp_i = bp_i + 1) bp_hist[bp_i] = 0;

  always @(posedge S_AXI_ACLK) begin
    if (bp_hist_we)
      bp_hist[bp_hist_addr] <= bp_hist_wdata;
    bp_hist_q <= bp_hist[bp_hist_addr];
  end

  always @(posedge S_AXI_ACLK) begin
    bp_doe_sync <= {bp_doe_sync[0], ZORRO_DOE};
    bp_fcs_d <= z3_fcs_state;
    bp_commit <= 0;

    if (bp_fcs_d && !z3_fcs_state) begin
      // /FCS fell: the cycle before it has its gap now
      if (bp_pend && bp_run && !bp_wiping) begin
        bp_commit <= 1;
        bp_c_strobe <= bp_p_strobe;
        bp_c_dtack <= bp_p_dtack;
        bp_c_low <= bp_p_low;
        bp_c_gap <= bp_gap;
        bp_c_gap_valid <= (bp_gap != 8'hff);
      end
      bp_pend <= 0;
      bp_t <= 8'd1;
      bp_seen_strobe <= bp_strobe;
      bp_t_strobe <= 0;
      bp_seen_dtack <= 0;
      bp_t_dtack <= 0;
      bp_seen_class <= 0;
      bp_void <= 0;
    end else if (!z3_fcs_state) begin
      if (bp_t != 8'hff)
        bp_t <= bp_t + 1'b1;
      if (!bp_seen_strobe && bp_strobe) begin
        bp_seen_strobe <= 1;
        bp_t_strobe <= bp_t;
      end
      if (!bp_seen_dtack && bp_dtack) begin
        bp_seen_dtack <= 1;
        bp_t_dtack <= bp_t;
      end
      if (bp_class_hit)
        bp_seen_class <= 1;
    end

    if (!bp_fcs_d && z3_fcs_state) begin
      // /FCS rose
      bp_gap <= 8'd1;
      if (bp_seen_class && bp_seen_strobe && bp_seen_dtack && !bp_void) begin
        bp_pend <= 1;
        bp_p_strobe <= bp_t_strobe;
        bp_p_dtack <= bp_t_dtack;
        bp_p_low <= bp_t;
      end
    end else if (z3_fcs_state && bp_gap != 8'hff)
      bp_gap <= bp_gap + 1'b1;

    if (bp_commit && !bp_cycles[24]) begin
      bp_cycles <= bp_cycles + 1'b1;
      bp_sum_strobe <= bp_sum_strobe + bp_c_strobe;
      bp_sum_dtack <= bp_sum_dtack + bp_c_dtack;
      bp_sum_low <= bp_sum_low + bp_c_low;
      if (bp_c_strobe < bp_min_strobe) bp_min_strobe <= bp_c_strobe;
      if (bp_c_strobe > bp_max_strobe) bp_max_strobe <= bp_c_strobe;
      if (bp_c_dtack < bp_min_dtack) bp_min_dtack <= bp_c_dtack;
      if (bp_c_dtack > bp_max_dtack) bp_max_dtack <= bp_c_dtack;
      if (bp_c_low < bp_min_low) bp_min_low <= bp_c_low;
      if (bp_c_low > bp_max_low) bp_max_low <= bp_c_low;
      if (bp_c_gap_valid) begin
        bp_gaps <= bp_gaps + 1'b1;
        bp_sum_gap <= bp_sum_gap + bp_c_gap;
        if (bp_c_gap < bp_min_gap) bp_min_gap <= bp_c_gap;
        if (bp_c_gap > bp_max_gap) bp_max_gap <= bp_c_gap;
      end
      bp_h_low <= bp_bin(bp_c_low);
      bp_h_dtack <= bp_bin(bp_c_dtack);
      bp_h_react <= bp_bin(bp_c_low - bp_c_dtack);
      bp_h_gap <= bp_bin(bp_c_gap);
      bp_h_gap_valid <= bp_c_gap_valid;
      bp_h_step <= 4'd1;
    end else if (bp_h_step != 0)
      bp_h_step <= (bp_h_step == 4'd8) ? 4'd0 : bp_h_step + 1'b1;

    if (bp_wiping)
      bp_wipe <= (bp_wipe[7:0] == 8'hff) ? 9'd0 : bp_wipe + 1'b1;

    if (bp_clear) begin
      bp_void <= 1;
      bp_wipe <= 9'h100;
      bp_h_step <= 0;
      bp_pend <= 0;
      bp_commit <= 0;
      bp_cycles <= 0;
      bp_gaps <= 0;
      bp_sum_strobe <= 0;
      bp_sum_dtack <= 0;
      bp_sum_low <= 0;
      bp_sum_gap <= 0;
      bp_min_strobe <= 8'hff;
      bp_min_dtack <= 8'hff;
      bp_min_low <= 8'hff;
      bp_min_gap <= 8'hff;
      bp_max_strobe <= 0;
      bp_max_dtack <= 0;
      bp_max_low <= 0;
      bp_max_gap <= 0;
    end
  end
`endif
  reg sdk_doorbell_pending;
  reg sdk_irq_ack_pending;
  reg sdk_aperture_layout_ack;
  reg [15:0] sdk_last_regwrite_addr;
  reg [15:0] sdk_last_regwrite_data;
  reg [3:0] sdk_last_regwrite_strobes;
  reg [31:0] sdk_last_z3addr;
  reg [15:0] sdk_doorbell_early_count;
  reg [15:0] sdk_irq_ack_early_count;

  reg [31:0] video_control_data_zorro;
  reg [7:0] video_control_op_zorro;
  reg [31:0] video_control_data_axi;
  reg [7:0] video_control_op_axi;
  reg video_control_axi;

  reg [31:0] video_control_data; // to output
  reg [7:0]  video_control_op;   // to output
  /* These sample the formatter's dvi_clk-domain vblank/hblank pulses;
   * ASYNC_REG keeps the capture flop placed for metastability settle. */
  (* ASYNC_REG = "TRUE" *) reg video_control_vblank; // from input
  (* ASYNC_REG = "TRUE" *) reg video_control_hblank; // from input
  reg        video_control_interlace;
  reg [7:0] scanline_intensity  = 8'h00;
  reg [1:0] scanline_width      = 2'b00;
  reg        scanline_parity    = 1'b0;
  reg [7:0] scanline_intensity2 = 8'h00;

  reg zorro_ram_read_flag;
  reg zorro_ram_write_flag ;

  reg videocap_mode;
  reg videocap_mode_in;
  // The default remains observable for diagnostic compatibility, but reset
  // keeps writeback disarmed until firmware provides an allocated base through
  // MNTVF_OP_VIDEOCAP_ADDRESS.
  reg [31:0] videocap_address = `VIDEOCAP_ADDR;
  reg videocap_address_valid = 0;
  localparam [11:0] VCAP_CROP_H_COMPAT = 12'd188;
  localparam [11:0] VCAP_CROP_V_COMPAT = 12'd26;
  reg [31:0] videocap_control_staged_raw =
      {2'b00, 1'b0, 1'b0, VCAP_CROP_V_COMPAT, VCAP_CROP_H_COMPAT,
       1'b0, 1'b0, 2'd0};
  reg videocap_control_live_event = 0;
  reg videocap_control_live_token_valid = 0;
  reg videocap_control_zorro_event = 0;
  reg [31:0] videocap_control_zorro_raw = 0;
  reg video_control_axi_strobe_d = 0;
  wire video_control_axi_op16_event =
      axi_reg2[31] && !video_control_axi_strobe_d && axi_reg2[7:0] == 8'd16;
  // ARM-only, 64-byte-aligned capture backing selection. This must not reuse
  // the Zorro h10/h12 registers, which are REG_ZZ_X1/Y1.
  wire video_control_axi_op33_event =
      axi_reg2[31] && !video_control_axi_strobe_d && axi_reg2[7:0] == 8'd33;
  wire videocap_control_request_event = videocap_control_live_event ||
      video_control_axi_op16_event || videocap_control_zorro_event;
  wire [31:0] videocap_control_request_raw = videocap_control_live_event ?
      videocap_control_staged_raw :
      (video_control_axi_op16_event ? axi_reg3 : videocap_control_zorro_raw);
  wire videocap_control_request_token_valid =
      !videocap_control_live_event || videocap_control_live_token_valid;
  wire [28:0] videocap_control_payload;
  wire videocap_control_send;
  wire videocap_control_received;
  wire videocap_control_busy;
  wire [7:0] videocap_control_request_sequence;
  wire [7:0] videocap_control_applied_sequence;
  wire videocap_control_last_commit_rejected;
  wire videocap_control_applied_valid;
  wire [31:0] videocap_control_applied_raw;
  wire [31:0] vcap_live_effective_crop;
  wire [9:0] vcap_live_line_count;
  /* Coherent completed line width, rounded down to the writeback burst
   * (16 words) so per-line HSYNC jitter cannot move it frame to frame. */
  wire [11:0] vcap_live_line_words;
  wire [11:0] vcap_captured_words = vcap_live_line_words & ~12'd15;
  /* Writeback publishes a row only after raw_y passes crop_v, and the
   * first of those is the sentinel (cap_y advances before the token is
   * valid). Completed destination rows are therefore field_lines -
   * crop_v - 2. Row class keeps the raw field count. */
  wire [11:0] vcap_written_field_rows_crop =
      ({2'b0, vcap_live_line_count} >
       vcap_live_effective_crop[27:16] + 12'd2) ?
      ({2'b0, vcap_live_line_count} -
       vcap_live_effective_crop[27:16] - 12'd2) : 12'd0;
  /* Declared before the Denise letterbox bound below, which is the first
   * consumer: keeps strict Verilog ordering valid for simulation too. */
  wire [4:0] vcap_live_frame_class;
`ifdef VCAP_DENISE_ADAPTER
  /* The Denise y-sync letterbox consumes tokens past its bound without
   * writing them (progressive lines - 36, interlaced woven - 80, i.e.
   * 40 per field), so the published count takes the same cutoff. The
   * subtraction wraps below the bound exactly as videocap_ymax_sync
   * does; the min then keeps the crop-limited count, matching what the
   * token filter actually accepts. */
  wire [11:0] vcap_denise_field_bound =
      vcap_live_frame_class[4] ? 12'd40 : 12'd36;
  wire [11:0] vcap_written_field_rows =
      (vcap_written_field_rows_crop <
       {2'b0, vcap_live_line_count} - vcap_denise_field_bound) ?
      vcap_written_field_rows_crop :
      ({2'b0, vcap_live_line_count} - vcap_denise_field_bound);
`else
  wire [11:0] vcap_written_field_rows = vcap_written_field_rows_crop;
`endif
  wire videocap_control_applied_full_width =
      videocap_control_applied_raw[2];
  reg [9:0] videocap_y_sync;
  reg [9:0] videocap_ymax_sync;
  reg [11:0] videocap_save_x;
  reg vc_saving_bank = 0;

  // Diagnostic target selected from the paused PAL test pattern.  This
  // aligned burst contains frequent colour transitions, allowing ZZDiag to
  // distinguish an exact match from a one-word line-buffer read shift.
  localparam [9:0] VCAP_PROBE_LINE = 10'd120;
  localparam [11:0] VCAP_PROBE_SOURCE_X = 12'd928;
  localparam [11:0] VCAP_PROBE_DEST_X = 12'd928;

  wire [10:0] vcap_x;
  wire [10:0] vcap_y;
  wire [10:0] vcap_ymax;
  wire vcap_interlace;
  wire vcap_ntsc;
  wire [1:0] vcap_detected_standard;
  wire vcap_x_done;
  wire vcap_shres;
  wire vcap_line_toggle;
  wire vcap_doubled;      /* a doubled-scan (31 kHz) source: one pixel a clock */
  wire vcap_short;        /* ... or a 24 kHz one: a line under 1400 clocks */
  wire vcap_tall;         /* the woven frame is more than 512 rows */
  /* Row-count class for the scanout factor (status [9:8]): buckets the
   * woven frame line count so the ARM picks a canvas-filling power-of-two
   * without needing the exact count. 0 = 15 kHz (not short); 1 = the
   * DblPAL/DblNTSC no-lace shapes (<= 329 total lines: 256/200 visible);
   * 2 = the 400..589 shapes (Dbl laced, Euro72, Multiscan progressive);
   * 3 = 590+ (Super72/Multiscan laced - shown x1, clipped to 512). */
  /* The live-publish snapshot is the only capture -> AXI crossing of the
   * frame class; derive the row-count class from it, never from the
   * capture-domain regs. */
  wire [10:0] vcap_woven_rows = vcap_live_frame_class[4] ?
      {1'b0, vcap_live_line_count} << 1 : {1'b0, vcap_live_line_count};
  wire [1:0] vcap_rows_class = !vcap_live_frame_class[2] ? 2'd0 :
      (vcap_woven_rows >= 11'd590) ? 2'd3 :
      (vcap_woven_rows >= 11'd330) ? 2'd2 : 2'd1;
  wire vcap_write_bank;
  wire [9:0] vcap_token_y;
  wire vcap_token_bank;
  wire [31:0] vcap_rdata;
  wire vcap_sampler_probe_arm_seen;
  wire vcap_sampler_probe_valid;
  wire [511:0] vcap_sampler_probe_data;
  wire [9:0] vcap_sampler_probe_line;
  wire [11:0] vcap_sampler_probe_source_x;
  wire [31:0] vcap_sampler_probe_context;
  wire [31:0] vcap_sampler_probe_config;
  wire vcap_sampler_diag_valid;
  wire [383:0] vcap_sampler_diag_data;
  wire vcap_sampler_probe_precrop_valid;
  wire [31:0] vcap_sampler_probe_precrop_context;
  wire [5:0] vcap_sampler_probe_precrop_raddr =
      ((regread_addr & SDK_REG_OFFSET_MASK) -
       VCAP_PRE_CROP_PROBE_DATA_BASE) >> 2;
  wire [31:0] vcap_sampler_probe_precrop_rdata;
  wire vcap_sampler_probe_arm_seen_axi;
  wire vcap_sampler_probe_valid_axi;
  wire vcap_sampler_probe_precrop_valid_axi;
  wire vcap_sampler_diag_valid_axi;
  reg vcap_probe_arm_toggle = 0;
  wire [11:0] vcap_raddr = videocap_save_x;
  wire clkfbout_zz9000_ps_clk_wiz_1_0;
  wire e7m_shifted;
  wire e7m_shifted180;

  /* AXI writeback can overlap capture of the following line. Transfer the
   * completion toggle, bank, and path-specific line number together; the
   * full-width path normalizes that row before the sampler latches this
   * payload and changes the toggle one capture clock later. */
  wire [11:0] vcap_line_payload_cap = {
      vcap_line_toggle, vcap_token_bank, vcap_token_y
  };
  wire [11:0] vcap_line_payload_axi;

  xpm_cdc_array_single #(
      .DEST_SYNC_FF(3),
      .INIT_SYNC_FF(1),
      .SIM_ASSERT_CHK(0),
      .SRC_INPUT_REG(0),
      .WIDTH(12)
  ) videocap_line_cdc (
      .src_clk(e7m_shifted),
      .src_in(vcap_line_payload_cap),
      .dest_clk(S_AXI_ACLK),
      .dest_out(vcap_line_payload_axi)
  );

  // Capture clock control begins (also extracted by the UNISIM regression).
`ifdef VCAP_C28
  localparam integer VCAP_C28_ENABLE = 1;
`else
  localparam integer VCAP_C28_ENABLE = 0;
`endif
  wire E7M_PSEN, E7M_PSINCDEC, E7M_RESET;
  wire E7M_PSDONE, E7M_LOCKED;
  wire E7M_PWRDWN = 1'b0;
  reg [31:0] vcap_phase_staged = 0;
  reg vcap_phase_commit_toggle = 0;
  reg vcap_phase_commit_seen = 0;
  wire [11:0] vcap_phase_applied;
  wire vcap_phase_busy, vcap_phase_done, vcap_phase_error;
  wire vcap_clock_ready, vcap_clock_frequency_valid, vcap_clock_locked;
  wire vcap_clock_phase_fault;
  wire [15:0] vcap_c28_count, vcap_e7m_count;
  wire vcap_phase_arm_request = axi_reg2[31] &&
      !video_control_axi_strobe_d &&
      axi_reg2[7:0] == (VCAP_C28_ENABLE ? 8'd32 : 8'd31);
  wire vcap_phase_host_request = vcap_phase_commit_seen != vcap_phase_commit_toggle;
  always @(posedge S_AXI_ACLK) begin
      vcap_phase_commit_seen <= vcap_phase_commit_toggle;
  end
  videocap_clock_control #(.C28_MODE(VCAP_C28_ENABLE)) capture_clock_control (
      .clk(S_AXI_ACLK), .resetn(S_AXI_ARESETN),
      .c28(ZORRO_C28D), .e7m(ZORRO_E7M),
      .locked(E7M_LOCKED), .psdone(E7M_PSDONE),
      .request(vcap_phase_arm_request || vcap_phase_host_request),
      .target(vcap_phase_arm_request ? axi_reg3[15:0] : vcap_phase_staged[15:0]),
      .psen(E7M_PSEN), .inc(E7M_PSINCDEC), .mmcm_reset(E7M_RESET),
      .ready(vcap_clock_ready), .applied(vcap_phase_applied),
      .busy(vcap_phase_busy), .done(vcap_phase_done), .error(vcap_phase_error),
      .phase_fault(vcap_clock_phase_fault), .c28_count(vcap_c28_count),
      .e7m_count(vcap_e7m_count), .frequency_valid(vcap_clock_frequency_valid),
      .lock_seen(vcap_clock_locked)
  );

  // video capture clock adjustment
  MMCME2_ADV #(
               .BANDWIDTH("OPTIMIZED"),
               .CLKFBOUT_MULT_F(32.000000),
               .CLKFBOUT_PHASE(0.000000),
               // Shift outputs only: shifting feedback too cancels their
               // movement relative to E7M (UG472, dynamic fine phase shift).
               .CLKFBOUT_USE_FINE_PS("FALSE"),
               .CLKIN1_PERIOD(35.000000),
               .CLKIN2_PERIOD(0.000000),
`ifdef VCAP_C28
               .CLKOUT0_DIVIDE_F(32.000000),
`elsif ZORRO3
               .CLKOUT0_DIVIDE_F(8.000000),
`elsif VCAP_DENISE_ADAPTER
               .CLKOUT0_DIVIDE_F(16.000000),
`else
               .CLKOUT0_DIVIDE_F(8.000000),
`endif
               .CLKOUT0_DUTY_CYCLE(0.500000),

`ifdef ZORRO3
               .CLKOUT0_PHASE(45.000000),
`elsif VCAP_DENISE_ADAPTER
               .CLKOUT0_PHASE(90.000000),
`else
               .CLKOUT0_PHASE(270.000000),
`endif

               .CLKOUT0_USE_FINE_PS("TRUE"),
`ifdef VCAP_C28
               .CLKOUT1_DIVIDE(128),
`else
               .CLKOUT1_DIVIDE(32),
`endif
               .CLKOUT1_DUTY_CYCLE(0.500000),

`ifdef ZORRO3
               .CLKOUT1_PHASE(0.000000),
`elsif VCAP_DENISE_ADAPTER
               .CLKOUT1_PHASE(270.000000),
`else
               .CLKOUT1_PHASE(135.000000),
`endif

               .CLKOUT1_USE_FINE_PS("TRUE"),
               .COMPENSATION("ZHOLD"),
               .DIVCLK_DIVIDE(1),
               .IS_CLKINSEL_INVERTED(1'b0),
               .IS_PSEN_INVERTED(1'b0),
               .IS_PSINCDEC_INVERTED(1'b0),
               .IS_PWRDWN_INVERTED(1'b0),
               .IS_RST_INVERTED(1'b0),
               .REF_JITTER1(0.001000),
               .REF_JITTER2(0.001000),
               .SS_EN("FALSE"),
               .SS_MODE("CENTER_HIGH"),
               .SS_MOD_PERIOD(10000),
               .STARTUP_WAIT("FALSE"))
  mmcm_adv_inst
    (.CLKFBIN(clkfbout_zz9000_ps_clk_wiz_1_0),
     .CLKFBOUT(clkfbout_zz9000_ps_clk_wiz_1_0),
     //.CLKFBOUTB(NLW_mmcm_adv_inst_CLKFBOUTB_UNCONNECTED),
     //.CLKFBSTOPPED(NLW_mmcm_adv_inst_CLKFBSTOPPED_UNCONNECTED),
`ifdef VCAP_C28
     .CLKIN1(ZORRO_C28D),
`else
     .CLKIN1(ZORRO_E7M),
`endif
     .CLKIN2(1'b0),
     .CLKINSEL(1'b1),
     //.CLKINSTOPPED(NLW_mmcm_adv_inst_CLKINSTOPPED_UNCONNECTED),
     .CLKOUT0(e7m_shifted),
     //.CLKOUT0B(NLW_mmcm_adv_inst_CLKOUT0B_UNCONNECTED),
     .CLKOUT1(e7m_shifted180),
     //.CLKOUT1B(NLW_mmcm_adv_inst_CLKOUT1B_UNCONNECTED),

     .DADDR({1'b0,1'b0,1'b0,1'b0,1'b0,1'b0,1'b0}),
     .DCLK(1'b0),
     .DEN(1'b0),
     .DI({1'b0,1'b0,1'b0,1'b0,1'b0,1'b0,1'b0,1'b0,1'b0,1'b0,1'b0,1'b0,1'b0,1'b0,1'b0,1'b0}),
     //.DO(NLW_mmcm_adv_inst_DO_UNCONNECTED[15:0]),
     //.DRDY(NLW_mmcm_adv_inst_DRDY_UNCONNECTED),
     .DWE(1'b0),
     .LOCKED(E7M_LOCKED),
     .PSCLK(S_AXI_ACLK),
     .PSDONE(E7M_PSDONE),
     .PSEN(E7M_PSEN),
     .PSINCDEC(E7M_PSINCDEC),
     .PWRDWN(E7M_PWRDWN),
     .RST(E7M_RESET));
  // Capture clock control ends.

  videocap_control_source #(
      .FULLRATE(`VCAP_FULLRATE_INT)
  ) videocap_control_source_inst (
      .source_clk(S_AXI_ACLK),
      .request_event(videocap_control_request_event),
      .request_raw(videocap_control_request_raw),
      .request_token_valid(videocap_control_request_token_valid),
      .control_received(videocap_control_received),
      .control_send(videocap_control_send),
      .control_payload(videocap_control_payload),
      .busy(videocap_control_busy),
      .request_sequence(videocap_control_request_sequence),
      .applied_sequence(videocap_control_applied_sequence),
      .last_commit_rejected(videocap_control_last_commit_rejected),
      .applied_valid(videocap_control_applied_valid),
      .applied_raw(videocap_control_applied_raw)
  );

  reg vcap_cal_arm = 0;
  reg [9:0] vcap_cal_address = 0;
  reg [3:0] vcap_cal_metadata_address = 0;
  wire [31:0] vcap_cal_status, vcap_cal_data, vcap_cal_geometry;
  wire [31:0] vcap_cal_metadata_data;
  /* Capture reset bridge.  The readiness qualifier is registered in its
   * source (AXI) clock domain first, so no combinational LUT drives the
   * asynchronous preset of the capture-domain stages (LUTAR-1).  Reset
   * assertion reaches the preset one ACLK cycle later; release remains
   * synchronized by the three capture-clock stages below. */
  reg vcap_clock_lost = 1'b1;
  always @(posedge S_AXI_ACLK)
      vcap_clock_lost <= !vcap_clock_ready;
  (* ASYNC_REG = "TRUE" *) reg [2:0] vcap_reset_sync = 3'b111;
  always @(posedge e7m_shifted or posedge vcap_clock_lost)
      if (vcap_clock_lost) vcap_reset_sync <= 3'b111;
      else vcap_reset_sync <= {vcap_reset_sync[1:0], 1'b0};
  wire vcap_sampler_ready;
  /* Stage 0 intentionally samples a combinational readiness term (the
   * sampler's !cap_reset && recovery_fields==0): readiness must drop on
   * capture-clock loss without any capture-clock edge, and a register
   * would hold stale readiness while the clock is stopped. The entry is
   * bounded by the capture-MMCM->ACLK max_delay -datapath_only rule
   * (verify_vcap_cdc_timing.tcl pins this). */
  (* ASYNC_REG = "TRUE" *) reg [2:0] vcap_ready_sync = 0;
  always @(posedge S_AXI_ACLK)
      vcap_ready_sync <= {vcap_ready_sync[1:0], vcap_sampler_ready};
  wire vcap_capture_ready_axi = vcap_clock_ready && vcap_ready_sync[2];

  videocap_sampler #(
      .BUF_DEPTH(2048),
      .RGB_MODE(`VCAP_RGB_MODE),
      .CSYNC_VSYNC(`VCAP_CSYNC_VSYNC),
      .FULLRATE(`VCAP_FULLRATE_INT),
      .PROBE_LINE(VCAP_PROBE_LINE),
      .PROBE_SOURCE_X(VCAP_PROBE_SOURCE_X)
  ) videocap_sampler_inst (
      .cap_clk(e7m_shifted),
      .cap_reset(vcap_reset_sync[2]), .capture_ready(vcap_sampler_ready),
      .cal_arm(vcap_cal_arm), .cal_address(vcap_cal_address),
      .cal_status(vcap_cal_status), .cal_data(vcap_cal_data),
      .cal_geometry(vcap_cal_geometry),
      .cal_metadata_address(vcap_cal_metadata_address),
      .cal_metadata_data(vcap_cal_metadata_data),
      .axi_resetn(S_AXI_ARESETN),
      .grid_ref(e7m_shifted180),
      .vcap_vsync(VCAP_VSYNC),
      .vcap_hsync(VCAP_HSYNC),
      .vcap_r({VCAP_R7, VCAP_R6, VCAP_R5, VCAP_R4,
               VCAP_R3, VCAP_R2, VCAP_R1, VCAP_R0}),
      .vcap_g({VCAP_G7, VCAP_G6, VCAP_G5, VCAP_G4,
               VCAP_G3, VCAP_G2, VCAP_G1, VCAP_G0}),
      .vcap_b({VCAP_B7, VCAP_B6, VCAP_B5, VCAP_B4,
               VCAP_B3, VCAP_B2, VCAP_B1, VCAP_B0}),
      .ctl_send(videocap_control_send),
      .ctl_payload(videocap_control_payload),
      .ctl_received(videocap_control_received),
      .ctl_read_full_width(videocap_control_applied_full_width),
      .detected_standard(vcap_detected_standard),
      .live_effective_crop(vcap_live_effective_crop),
      .live_line_count(vcap_live_line_count),
      .live_line_words(vcap_live_line_words),
      .live_frame_class(vcap_live_frame_class),
      .cap_x(vcap_x),
      .cap_y(vcap_y),
      .cap_line_toggle(vcap_line_toggle),
      .cap_frame_anchor_toggle(video_capture_anchor_toggle),
      .cap_write_bank(vcap_write_bank),
      .cap_token_y(vcap_token_y),
      .cap_token_bank(vcap_token_bank),
      .cap_ymax(vcap_ymax),
      .cap_interlace(vcap_interlace),
      .cap_ntsc(vcap_ntsc),
      .cap_doubled(vcap_doubled),
      .cap_short(vcap_short),
      .cap_tall(vcap_tall),
      .cap_x_done(vcap_x_done),
      .cap_shres(vcap_shres),
      .probe_arm_toggle(vcap_probe_arm_toggle),
      .probe_arm_seen(vcap_sampler_probe_arm_seen),
      .probe_valid(vcap_sampler_probe_valid),
      .probe_data(vcap_sampler_probe_data),
      .probe_line(vcap_sampler_probe_line),
      .probe_source_x(vcap_sampler_probe_source_x),
      .probe_context(vcap_sampler_probe_context),
      .probe_config(vcap_sampler_probe_config),
      .diag_valid(vcap_sampler_diag_valid),
      .diag_data(vcap_sampler_diag_data),
      .probe_precrop_valid(vcap_sampler_probe_precrop_valid),
      .probe_precrop_context(vcap_sampler_probe_precrop_context),
      .probe_precrop_raddr(vcap_sampler_probe_precrop_raddr),
      .probe_precrop_rdata(vcap_sampler_probe_precrop_rdata),
      .axi_clk(S_AXI_ACLK),
      .buf_rbank(vc_row_bank),
      .buf_raddr(vcap_raddr),
      .buf_rdata(vcap_rdata)
  );

  xpm_cdc_single #(
      .DEST_SYNC_FF(3),
      .INIT_SYNC_FF(1),
      .SIM_ASSERT_CHK(0),
      .SRC_INPUT_REG(0)
  ) videocap_probe_seen_cdc (
      .src_clk(e7m_shifted),
      .src_in(vcap_sampler_probe_arm_seen),
      .dest_clk(S_AXI_ACLK),
      .dest_out(vcap_sampler_probe_arm_seen_axi)
  );

  xpm_cdc_single #(
      .DEST_SYNC_FF(3),
      .INIT_SYNC_FF(1),
      .SIM_ASSERT_CHK(0),
      .SRC_INPUT_REG(0)
  ) videocap_probe_valid_cdc (
      .src_clk(e7m_shifted),
      .src_in(vcap_sampler_probe_valid),
      .dest_clk(S_AXI_ACLK),
      .dest_out(vcap_sampler_probe_valid_axi)
  );

  xpm_cdc_single #(
      .DEST_SYNC_FF(3),
      .INIT_SYNC_FF(1),
      .SIM_ASSERT_CHK(0),
      .SRC_INPUT_REG(0)
  ) videocap_diag_valid_cdc (
      .src_clk(e7m_shifted),
      .src_in(vcap_sampler_diag_valid),
      .dest_clk(S_AXI_ACLK),
      .dest_out(vcap_sampler_diag_valid_axi)
  );

  xpm_cdc_single #(
      .DEST_SYNC_FF(3),
      .INIT_SYNC_FF(1),
      .SIM_ASSERT_CHK(0),
      .SRC_INPUT_REG(0)
  ) videocap_probe_precrop_valid_cdc (
      .src_clk(e7m_shifted),
      .src_in(vcap_sampler_probe_precrop_valid),
      .dest_clk(S_AXI_ACLK),
      .dest_out(vcap_sampler_probe_precrop_valid_axi)
  );
  reg [11:0] videocap_pitch;
  reg videocap_pitch_viewport_pending = 0;
  reg [11:0] videocap_pitch_sync;
  reg [9:0]  videocap_save_line_done;
  reg [31:0] videocap_save_addr;
  reg [3:0]  videocap_save_state = 0;
  reg [4:0]  vc_beat = 0;

  wire videocap_writeback_full_width =
      (`VCAP_FULLRATE_INT != 0) && videocap_control_applied_full_width;
  wire [11:0] videocap_write_x;

  videocap_writeback_layout #(
      .LINE_WIDTH(1280),
      .ROTATE_PIXELS(0)
  ) videocap_writeback_layout_inst (
      .full_width(videocap_writeback_full_width),
      .source_x(videocap_save_x),
      .dest_x(videocap_write_x)
  );

  reg videocap_mode_sync;

  reg [31:0] m01_axi_awaddr_out;
  reg m01_axi_awvalid_out = 0;
  reg m01_axi_wvalid_out = 0;
  reg m01_axi_wdata_hold = 0;
  reg [31:0] m01_axi_wdata_held;

  reg [31:0] vcap_probe_data [0:15];
  reg [31:0] vcap_probe_owner [0:15];
  reg [31:0] vcap_probe_awaddr = 0;
  reg [9:0] vcap_probe_line = 0;
  reg [11:0] vcap_probe_dest_x = 0;
  reg vcap_probe_arm_seen = 0;
  reg vcap_probe_burst_active = 0;
  reg vcap_probe_valid = 0;
  wire [10:0] vcap_wdata_source_x =
      videocap_save_x[10:0];

  function [31:0] vcap_sampler_probe_word;
    input [3:0] index;
    begin
      case (index)
        4'd0: vcap_sampler_probe_word = vcap_sampler_probe_data[31:0];
        4'd1: vcap_sampler_probe_word = vcap_sampler_probe_data[63:32];
        4'd2: vcap_sampler_probe_word = vcap_sampler_probe_data[95:64];
        4'd3: vcap_sampler_probe_word = vcap_sampler_probe_data[127:96];
        4'd4: vcap_sampler_probe_word = vcap_sampler_probe_data[159:128];
        4'd5: vcap_sampler_probe_word = vcap_sampler_probe_data[191:160];
        4'd6: vcap_sampler_probe_word = vcap_sampler_probe_data[223:192];
        4'd7: vcap_sampler_probe_word = vcap_sampler_probe_data[255:224];
        4'd8: vcap_sampler_probe_word = vcap_sampler_probe_data[287:256];
        4'd9: vcap_sampler_probe_word = vcap_sampler_probe_data[319:288];
        4'd10: vcap_sampler_probe_word = vcap_sampler_probe_data[351:320];
        4'd11: vcap_sampler_probe_word = vcap_sampler_probe_data[383:352];
        4'd12: vcap_sampler_probe_word = vcap_sampler_probe_data[415:384];
        4'd13: vcap_sampler_probe_word = vcap_sampler_probe_data[447:416];
        4'd14: vcap_sampler_probe_word = vcap_sampler_probe_data[479:448];
        default: vcap_sampler_probe_word = vcap_sampler_probe_data[511:480];
      endcase
    end
  endfunction

  function [31:0] vcap_diag_word;
    input [3:0] index;
    begin
      vcap_diag_word = vcap_sampler_diag_data[index * 32 +: 32];
    end
  endfunction

  reg [31:0] m00_axi_awaddr_z3;
  reg [31:0] m00_axi_wdata_z3;
  reg m00_axi_awvalid_z3 = 0;
  reg m00_axi_wvalid_z3 = 0;
  reg [3:0] m00_axi_wstrb_z3;

  assign m00_axi_awaddr  = m00_axi_awaddr_z3;
  assign m00_axi_awvalid = m00_axi_awvalid_z3;
  assign m00_axi_wdata   = m00_axi_wdata_z3;
  assign m00_axi_wstrb   = m00_axi_wstrb_z3;
  assign m00_axi_wvalid  = m00_axi_wvalid_z3;

  assign m01_axi_awaddr  = m01_axi_awaddr_out;
  assign m01_axi_awvalid = m01_axi_awvalid_out;
  assign m01_axi_wdata   = m01_axi_wdata_hold ? m01_axi_wdata_held : vcap_rdata;
  assign m01_axi_wstrb   = 4'b1111;
  assign m01_axi_wvalid  = m01_axi_wvalid_out;
  // AQOS is unused by the interconnect; a constant tie-off keeps the port
  // driven instead of leaving undriven output registers.
  assign m01_axi_awqos   = 4'b0000;

  // AXI DMA defaults
  always @(posedge S_AXI_ACLK) begin
    m00_axi_awlen <= 'h0; // 1 burst (1 write)
    m00_axi_awsize <= 'h2; // 2^2 == 4 bytes
    m00_axi_awburst <= 'h0; // FIXED (non incrementing)
    m00_axi_awcache <= 'h3;
    m00_axi_awlock <= 'h0;
    m00_axi_awprot <= 'h0;
    //m00_axi_awqos <= 'h0;
    m00_axi_wlast <= 'h1;
    m00_axi_bready <= 'h1;

    // arlen/arburst are set per request in the Zorro state machine
    m00_axi_arsize <= 'h2;
    m00_axi_arcache <= 'hf; //was 3
    m00_axi_arlock <= 'h0;
    m00_axi_arprot <= 'h0;
    //m00_axi_arqos <= 'h0;
    m00_axi_rready <= 1;

    m01_axi_awlen <= 'hf; // 16 beats
    m01_axi_awsize <= 'h2; // 2^2 == 4 bytes
    m01_axi_awburst <= 'h1; // INCR
    m01_axi_awcache <= 'h0;
    m01_axi_awlock <= 'h0;
    m01_axi_awprot <= 'h0;
    m01_axi_bready <= 'h1;
  end

  // A later AW can coincide with a prior B. Always drain the response,
  // counting one per accepted AW (m00 writes are single-beat).
  always @(posedge S_AXI_ACLK) begin
    if (!m00_axi_aresetn)
      m00_write_outstanding <= 0;
    else case ({m00_axi_awvalid_z3 && m00_axi_awready,
                m00_axi_bvalid && m00_axi_bready})
      2'b10: m00_write_outstanding <= m00_write_outstanding + 1'b1;
      2'b01: m00_write_outstanding <= m00_write_outstanding - 1'b1;
      default: m00_write_outstanding <= m00_write_outstanding;
    endcase
  end

  reg [9:0] videocap_x_sync;
  reg [9:0] vc_saving_line;
  reg vcap_line_toggle_seen = 0;
  reg videocap_bank_sync = 0;
  reg vcap_loss_pending = 0;

  // pipeline stages for videocap save addr calculation
  reg [23:0] vc_saveaddr1;
  reg [9:0] vc_saveaddr_line;
  reg [31:0] vc_saveaddr2;
  reg [31:0] vc_saveaddr3;

  /* Row base frozen at the first burst of each writeback row.  While a
   * row's 16-beat bursts are in flight, vc_saving_line can already have
   * advanced (AXI stalls from RTG/VDMA traffic routinely push a row's
   * writeback across the next capture line boundary, and the Denise
   * y-sync path updates videocap_y_sync continuously while vcap_x_done
   * is high).  Without the freeze, every remaining burst of the row is
   * re-based onto the new row's address with the old row's x offset:
   * 16-pixel blocks of wrong-row data at wrong DDR addresses, visible
   * as a periodic white/black box when the 60 Hz scanout catches them
   * (issue #76 follow-up).  The frozen vc_row_line also keeps the
   * line-completion bookkeeping truthful for the row actually written. */
  reg [23:0] vc_row_base = 0;
  reg vc_row_bank = 0;
  reg [9:0] vc_row_line = 0;
  wire [23:0] vc_burst_base = (videocap_save_x == 0) ?
      vc_saveaddr1 : vc_row_base;

  /* Every capture path is banked with completed-line token handoff
   * (800x600 filtered fix): a one-line writeback lag is legitimate in
   * all modes, so the old filtered-only stale-skip gate is retired. */

  always @(posedge S_AXI_ACLK) begin
    // VIDEOCAP

    // pass interlace mode to video control block
    video_control_interlace <= vcap_live_frame_class[4];

    videocap_pitch_sync <= videocap_pitch;

    //videocap_x_sync <= vcap_x;
    videocap_mode_sync <= videocap_mode;

`ifdef VCAP_DENISE_ADAPTER
    if (vcap_live_frame_class[4])
      /* 10-bit destination truncates; Vivado 2018.3 rejects a
       * part-select on the subtraction itself. */
      videocap_ymax_sync <= vcap_woven_rows - 11'd80;
    else
      videocap_ymax_sync <= vcap_live_line_count - 10'd36;

    /* Completed-line tokens own the row handoff: each token's bank holds
     * one full completed capture line, so the writeback has a whole line
     * of slack and can never read a line that is being recaptured.  This
     * replaces the live vcap_y sampling, whose writeback could compound
     * lateness within a line and displace rows (the vertical shear from
     * the issue #76 follow-up video).  Tokens past the letterbox bound
     * are consumed without updating the row, preserving the top/bottom
     * boxing of noisy lines. */
    if (vcap_capture_ready_axi && vcap_line_payload_axi[11] != vcap_line_toggle_seen) begin
      vcap_line_toggle_seen <= vcap_line_payload_axi[11];
      videocap_bank_sync <= vcap_line_payload_axi[10];
      if (vcap_line_payload_axi[9:0] < videocap_ymax_sync)
        videocap_y_sync <= vcap_line_payload_axi[9:0];
    end
`else
    if (vcap_live_frame_class[4])
      videocap_ymax_sync <= vcap_woven_rows[9:0];
    else
      videocap_ymax_sync <= vcap_live_line_count;

    if (vcap_capture_ready_axi && vcap_line_payload_axi[11] != vcap_line_toggle_seen) begin
      vcap_line_toggle_seen <= vcap_line_payload_axi[11];
      videocap_bank_sync <= vcap_line_payload_axi[10];
      /* Full-width tokens are pre-normalized; filtered tokens follow the
       * Denise letterbox rule (rows past ymax consumed without a y
       * update).  Token handoff for every mode (800x600 filtered fix,
       * issue #76 family): the filtered path previously sampled live
       * vcap_y on cap_x_done, racing the writeback against the next
       * line's single-banked capture and displacing rows. */
      if (videocap_writeback_full_width ||
          vcap_line_payload_axi[9:0] < videocap_ymax_sync)
        videocap_y_sync <= vcap_line_payload_axi[9:0];
    end
`endif

    /* Track which row produced the pipelined base.  vc_saving_line changes
     * through a nonblocking assignment, so the product still belongs to the
     * preceding row for one AXI clock after a completed-line handoff. */
    vc_saveaddr1 <= vc_saving_line*videocap_pitch_sync;
    vc_saveaddr_line <= vc_saving_line;
    //vc_saveaddr2 <= (vc_saveaddr1+videocap_save_x)<<2;
    //vc_saveaddr3 <= videocap_address+vc_saveaddr2;

    // A new capture row appears; the in-flight row keeps its frozen
    // vc_row_base/vc_row_line until it completes, so this handoff is
    // safe even while the previous row's bursts are still draining.
    if (vcap_capture_ready_axi && videocap_save_line_done!=videocap_y_sync) begin
      vc_saving_line <= videocap_y_sync;
      vc_saving_bank <= videocap_bank_sync;
    end

    if (m01_axi_aresetn == 0) begin
      videocap_save_state <= 4;
      videocap_save_x <= 0;
      vcap_line_toggle_seen <= vcap_line_payload_axi[11];
      videocap_bank_sync <= vcap_line_payload_axi[10];
      vc_saving_bank <= 0;
      vc_beat <= 0;
      m01_axi_wvalid_out  <= 0;
      m01_axi_awvalid_out <= 0;
      m01_axi_wlast <= 0;
      m01_axi_wdata_hold <= 0;
      vcap_loss_pending <= 0;
    end else begin
      // Keep loss until idle even when readiness returns during a stalled
      // burst. Its already-presented AW and sixteen W beats must drain.
      if (!vcap_capture_ready_axi)
        vcap_loss_pending <= 1;

      // The BRAM output refreshes even at a fixed address. Capture the word
      // on its first stalled VALID edge, before a simultaneous RAM read can
      // replace it, and hold through acceptance if capture reuses the bank.
      // Latching in state 5 instead would sample the previous address's word.
      if (!m01_axi_wvalid_out || m01_axi_wready)
        m01_axi_wdata_hold <= 0;
      else if (videocap_save_state == 1 && !m01_axi_wdata_hold) begin
        m01_axi_wdata_held <= vcap_rdata;
        m01_axi_wdata_hold <= 1;
      end

      // one-hot encoded
      case (videocap_save_state)
        4'h0: begin
          // initial state
          videocap_save_state <= 2;
          vc_beat <= 0;
          m01_axi_wvalid_out  <= 0;
          m01_axi_awvalid_out <= 0;
          m01_axi_wlast <= 0;
        end
        4'h1: begin
          if (m01_axi_wready) begin
            m01_axi_wvalid_out <= 0;
            videocap_save_x <= videocap_save_x + 1'b1;
            if (vc_beat == 5'd15) begin
              m01_axi_wlast <= 0;
              if (videocap_mode_sync)
                videocap_save_state <= 2;
              else
                videocap_save_state <= 4;
            end else begin
              vc_beat <= vc_beat + 1'b1;
              m01_axi_wlast <= (vc_beat == 5'd14);
              // Hold each BRAM address until its W beat is accepted.
              // One idle cycle lets the synchronous read output advance
              // before WVALID exposes the next word to AXI.
              videocap_save_state <= 5;
            end
          end
        end
        4'h2: begin
          // we shift left by 2 bits to scale from 1 pixel to 4 bytes.
          // The burst base is the row-frozen vc_burst_base so a
          // mid-writeback advance of vc_saving_line cannot re-base the
          // remaining bursts of the row in flight.
          m01_axi_awaddr_out  <= videocap_address + ((vc_burst_base + videocap_write_x)<<2);
          vc_beat <= 0;
          m01_axi_wlast <= 0;

          if (!vcap_capture_ready_axi || vcap_loss_pending ||
              !videocap_address_valid) begin
            vcap_loss_pending <= !vcap_capture_ready_axi;
            videocap_save_x <= 0;
            videocap_save_line_done <= 10'h3ff;
            vc_saving_line <= 10'h3ff;
            videocap_y_sync <= 10'h3ff;
            vcap_line_toggle_seen <= vcap_line_payload_axi[11];
          end else if (videocap_save_x >= videocap_pitch_sync) begin
            // Completed the row that was actually written, not whatever
            // vc_saving_line points at now.
            videocap_save_line_done <= vc_row_line;
            videocap_save_x <= 0;
          end else if (videocap_save_line_done != vc_saving_line &&
              vc_saveaddr_line == vc_saving_line) begin
            m01_axi_awvalid_out <= 1;
            videocap_save_state <= 3;
            if (videocap_save_x == 0) begin
              // First burst of a row: freeze base, row number, and the
              // line-buffer read bank together, so a mid-writeback row
              // advance cannot mix banks between address and data.
              vc_row_base <= vc_saveaddr1;
              vc_row_line <= vc_saving_line;
              vc_row_bank <= vc_saving_bank;
            end
          end
        end
        4'h3: begin
          if (m01_axi_awready) begin
            m01_axi_awvalid_out <= 0;
            m01_axi_wvalid_out  <= 0;
            videocap_save_state <= 5;
          end
        end
        4'h4: begin
          // Capture cannot restart until firmware has armed an allocated,
          // aligned backing range after reset.
          if (videocap_mode_sync && vcap_capture_ready_axi &&
              videocap_address_valid) begin
            videocap_save_state <= 0;
            // Restart at the next row origin so the freeze regs relatch
            // from the current mode instead of resuming a stale x into
            // the previous session's frozen row base.
            videocap_save_x <= 0;
          end

          m01_axi_wvalid_out  <= 0;
          m01_axi_awvalid_out <= 0;
          m01_axi_wlast <= 0;
        end
        4'h5: begin
          // The BRAM address has remained stable for a complete AXI clock.
          // Its next word appears with WVALID; the skid hold preserves it
          // if WREADY stalls and the capture bank is subsequently reused.
          // Without interconnect stalls, the resulting one-cycle bubble per
          // beat writes a 1280-word line in about 27 us at 100 MHz, leaving
          // ample margin inside a PAL/NTSC line.
          m01_axi_wvalid_out <= 1;
          videocap_save_state <= 1;
        end
      endcase
    end
  end

  // Snapshot the exact WDATA values accepted for a burst in the middle of
  // the observed 16x65 seam. This is downstream of the sampler line buffer
  // and upstream of DDR, so comparing it with DDR row 120 cleanly separates
  // capture/handoff corruption from AXI/DDR writeback corruption.
  always @(posedge S_AXI_ACLK) begin
    if (!m01_axi_aresetn) begin
      vcap_probe_arm_seen <= vcap_probe_arm_toggle;
      vcap_probe_burst_active <= 0;
      vcap_probe_valid <= 0;
    end else if (vcap_probe_arm_seen != vcap_probe_arm_toggle) begin
      vcap_probe_arm_seen <= vcap_probe_arm_toggle;
      vcap_probe_burst_active <= 0;
      vcap_probe_valid <= 0;
    end else begin
      if (videocap_save_state == 4'h3 && m01_axi_awready) begin
        vcap_probe_burst_active <= !vcap_probe_valid &&
            vcap_sampler_probe_valid_axi &&
            vcap_sampler_probe_arm_seen_axi == vcap_probe_arm_toggle &&
            videocap_writeback_full_width &&
            vc_saving_line == VCAP_PROBE_LINE &&
            videocap_write_x == VCAP_PROBE_DEST_X;
        if (!vcap_probe_valid && vcap_sampler_probe_valid_axi &&
            vcap_sampler_probe_arm_seen_axi == vcap_probe_arm_toggle &&
            videocap_writeback_full_width &&
            vc_saving_line == VCAP_PROBE_LINE &&
            videocap_write_x == VCAP_PROBE_DEST_X) begin
          vcap_probe_line <= vc_saving_line;
          vcap_probe_dest_x <= videocap_write_x;
          vcap_probe_awaddr <= m01_axi_awaddr_out;
        end
      end

      if (m01_axi_wvalid_out && m01_axi_wready && vcap_probe_burst_active) begin
        vcap_probe_data[vc_beat[3:0]] <= m01_axi_wdata;
        vcap_probe_owner[vc_beat[3:0]] <= {
            vc_saving_line, videocap_y_sync[8:0], vc_saving_bank,
            videocap_bank_sync, vcap_wdata_source_x};
        if (vc_beat == 5'd15) begin
          vcap_probe_burst_active <= 0;
          vcap_probe_valid <= 1;
        end
      end
    end
  end

  always @(posedge S_AXI_ACLK) begin
    // An invalid request deliberately preserves the last working backing
    // range. Reset revokes it so a reclaimed heap allocation is never written
    // until firmware explicitly rearms capture.
    if (!S_AXI_ARESETN || z_reset) begin
      videocap_address <= `VIDEOCAP_ADDR;
      videocap_address_valid <= 1'b0;
    end else if (video_control_axi_op33_event &&
        axi_reg3 != 32'h00000000 && axi_reg3[5:0] == 6'b000000) begin
      videocap_address <= axi_reg3;
      videocap_address_valid <= 1'b1;
    end

    videocap_mode <= videocap_mode_in;
    videocap_control_live_event <= 1'b0;
    videocap_control_zorro_event <= 1'b0;
    video_control_axi_strobe_d <= axi_reg2[31];
`ifdef ZORRO3
    // A master can abandon a cycle: /FCS rises before DTACK. The bus may
    // carry the next cycle, possibly another card's, before the FSM is back
    // in idle, so the drivers go off here and DTACK is held off after the
    // case. A state that has not issued its access yet drops it, because
    // address, data and strobes now belong to the next cycle. An access
    // already handed to m00 or the ARM runs to its end first.
    // z3_fcs_state is one clock behind the data registers, so a write issued
    // in the very clock before it changes can carry data from after /FCS
    // rose, at the abandoned address. Delaying the data as well would cost
    // every write a clock of data setup, so that clock stays open.
    // Z3_IDLE and Z3_CONFIGURING clear z3_cycle_lost.
    if (z3_fcs_state == 1)
      z3_cycle_lost <= 1;
    if (z3_cycle_over)
      dataout_z3 <= 0;
`endif
    if (z_reset) begin
      zorro_state <= RESET;
    end

    if (!m00_axi_aresetn) begin
      m00_axi_arvalid <= 0;
      rd_out     <= 0;
      rd_fill    <= 0;
      rd_discard <= 0;
      rxpf_valid <= 0;
    end else begin
      if (m00_axi_arvalid && m00_axi_arready) begin
        m00_axi_arvalid <= 0;           // accepted on this edge: exactly one request
        rd_out  <= 1;
        rd_fill <= rd_req_fill;
        rd_fill_mem <= rd_req_fill_mem;
      end
      if (rd_out && m00_axi_rvalid) begin
        if (rd_fill && !rd_discard) begin
          if (rd_fill_mem) begin
            mpf_buf[mpf_got[3:0]] <= m00_axi_rdata;
            mpf_got <= mpf_got + 1'b1;
          end else begin
            rxpf_buf[rxpf_got[3:0]] <= m00_axi_rdata;
            rxpf_got <= rxpf_got + 1'b1;
          end
        end
        if (m00_axi_rlast) begin
          if (rd_fill && rd_discard) begin
            // its beats were dropped: the line is empty
            if (rd_fill_mem)
              mpf_valid <= 0;
            else
              rxpf_valid <= 0;
          end
          rd_out     <= 0;
          rd_fill    <= 0;
          rd_discard <= 0;
          rd_fill_mem <= 0;
        end
      end
    end
    if (!m00_axi_aresetn) begin
      rd_fill_mem <= 0;
      mpf_valid <= 0;
    end
`ifdef ZORRO3
    // -- the read-ahead line for card memory (see mpf_buf) --
    if (mpf_age != 12'hfff)
      mpf_age <= mpf_age + 1'b1;
    // The decode of an address anywhere up the line runs every clock: z3addr
    // is zero outside a cycle. Z3_IDLE reads it two edges after /FCS fell.
    mpf_hit <= mpf_fresh && (mpf_off[31:6] == 0) &&
               ({1'b0, mpf_off[5:2]} < mpf_got) && (z3addr > mpf_zlast);
    mpf_hit_idx <= mpf_off[5:2];
    // The longword after the last one answered, kept ready between cycles.
    // A state that answers a read moves mpf_next_idx and clears mpf_next_ok
    // below; both settle long before the next /FCS.
    mpf_next_data <= mpf_buf[mpf_next_idx[3:0]];
    mpf_next_ok <= mpf_fresh && !mpf_next_idx[4] && (mpf_next_idx < mpf_got);
    // What retires the line: a write cycle to the card, a register read, a
    // change of the interrupt line (the test that updates it further down),
    // and the read-ahead being turned off. Z3_IDLE retires it as well, where
    // it recognises a register write or a read below card memory.
    if (zorro_state == Z3_WRITE_PRE || zorro_state == Z3_WRITE_EARLY ||
        zorro_state == Z3_WRITE_EARLY_B ||
        zorro_state == Z3_REGWRITE_PRE || zorro_state == Z3_REGREAD_PRE ||
        mpf_retire_now) begin
      mpf_valid <= 0;
      mpf_next_ok <= 0;
    end
`endif
    // Once posted, AW and W each stay valid until their own handshake,
    // independent of the Zorro bus state (including an Amiga reset).
    if (m00_axi_awvalid_z3 && m00_axi_awready)
      m00_axi_awvalid_z3 <= 0;
    if (m00_axi_wvalid_z3 && m00_axi_wready)
      m00_axi_wvalid_z3 <= 0;

    // any Zorro write retires the receive line, an early one included
    if (zorro_state == Z3_WRITE_PRE || zorro_state == Z3_WRITE_EARLY_B ||
        zorro_state == Z3_REGWRITE_PRE ||
        rxpf_select != eth_rx_frame_select)
      rxpf_valid <= 0;

    if ((axi_reg0 & SDK_CTRL_DOORBELL_CLEAR) != 0)
      sdk_doorbell_pending <= 0;
    if ((axi_reg0 & SDK_CTRL_IRQ_ACK_CLEAR) != 0)
      sdk_irq_ack_pending <= 0;
    
`ifdef ZORRO_BUS_PROBE
      bp_clear <= 0;
`endif
      case (zorro_state)

        COLD: begin
          zorro_state <= RESET;
        end

        RESET: begin
          dataout_enable <= 0;
          dataout_z3 <= 0;
          slaven <= 0;
          dtack <= 0;
          dtack_counter <= 0;
          z_ovr <= 0;
          z_confout <= 0;
          z3_curpic <= 0;
          z3_confdone <= 0;
          zorro_ram_read_request <= 0;
          zorro_ram_write_request <= 0;
          rxpf_valid <= 0;
          mpf_valid <= 0;
          mpf_next_ok <= 0;
          z3_mem_low <= 0;
          // a read requested or in flight is not ours any more: drain and drop it
          if (m00_axi_arvalid || (rd_out && !(m00_axi_rvalid && m00_axi_rlast)))
            rd_discard <= 1;
          zorro_ram_read_flag <= 0;
          zorro_ram_write_flag <= 0;
          sdk_doorbell_pending <= 0;
          sdk_irq_ack_pending <= 0;
          sdk_aperture_layout_ack <= 0;
          sdk_last_regwrite_addr <= 0;
          sdk_last_regwrite_data <= 0;
          sdk_last_regwrite_strobes <= 0;
          sdk_last_z3addr <= 0;
          sdk_doorbell_early_count <= 0;
          sdk_irq_ack_early_count <= 0;
          vcap_probe_arm_toggle <= 0;
          z3_ram_low <= 0;
          z3_ram_high <= 0;
          z3_fast_low <= 0;
          z3_fast_high <= 0;
          z3_fast_ddr_delta <= 0;
          z3_reg_low <= 0;
          z3_reg_high <= 0;
          reg_low <= 0;
          reg_high <= 0;
          ram_low <= 0;
          ram_high <= 0;

          if (!z_reset)
            zorro_state <= DECIDE_Z2_Z3;

          videocap_mode_in <= 1;
        end

        DECIDE_Z2_Z3: begin
`ifdef ZORRO2
          if (z2addr_autoconfig) begin
            zorro_state <= Z2_CONFIGURING;
          end
`endif

`ifdef ZORRO3
          zorro_state <= Z3_CONFIGURING;
`endif
        end

`ifdef ZORRO3
        Z3_AUTOCONF_READ_DLY: begin
          // the data is on the pins; DTACK follows two states later
          zorro_state <= Z3_AUTOCONF_READ_DLY2;
        end

        Z3_AUTOCONF_READ_DLY2: begin
          dtack <= 1;
          zorro_state <= Z3_DTACK;
        end

        Z3_AUTOCONF_READ: begin
          dataout_z3 <= 1;
          zorro_state <= Z3_AUTOCONF_READ_DLY;
          last_z3addr <= z3addr;

          case (z3addr[15:0])
            'h0000: begin
              if (!z3_curpic) begin
`ifdef VARIANT_AUTOBOOT
                data_z3_hi16 <= 'b1001_1111_1111_1111; // zorro 3 (10), no pool link (0), autoboot ROM yes (1)
`else
                data_z3_hi16 <= 'b1000_1111_1111_1111; // zorro 3 (10), no pool link (0), autoboot ROM no (0)
`endif
              end else begin
                data_z3_hi16 <= 'b1010_1111_1111_1111; // zorro 3 (10), pool link (1), autoboot ROM no (0)
              end
            end
            'h0100: begin
              if (!z3_curpic) begin
`ifndef VARIANT_FW20
                data_z3_hi16 <= 'b1011_1111_1111_1111; // next board related (1), 128MB
`else
                data_z3_hi16 <= 'b0010_1111_1111_1111; // FW20: next board unrelated (0), 64MB
`endif
              end else begin
                data_z3_hi16 <= 'b0100_1111_1111_1111; // next board unrelated (0), 256MB
              end
            end

            'h0004: data_z3_hi16 <= 'b1111_1111_1111_1111; // product number
            'h0104: begin
              if (!z3_curpic) begin
                data_z3_hi16 <= 'b1011_1111_1111_1111; // 4 for the ZZ9000 RTG PIC
              end else begin
                data_z3_hi16 <= 'b1010_1111_1111_1111; // 5 for the 256MB Z3 Fast
              end
            end

            'h0008: begin
              if (!z3_curpic) begin
                data_z3_hi16 <= 'b1000_1111_1111_1111; // flags inverted 1111 io,shutup,extension,reserved(1)
              end else begin
                data_z3_hi16 <= 'b1000_1111_1111_1111; // flags inverted 0111 io,shutup,extension,reserved(1)
              end
            end
            'h0108: data_z3_hi16 <= 'b1111_1111_1111_1111; // inverted zero

            'h000c: data_z3_hi16 <= 'b1111_1111_1111_1111; // reserved?
            'h010c: data_z3_hi16 <= 'b1111_1111_1111_1111; //

            'h0010: data_z3_hi16 <= 'b1001_1111_1111_1111; // manufacturer high byte inverted
            'h0110: data_z3_hi16 <= 'b0010_1111_1111_1111; //
            'h0014: data_z3_hi16 <= 'b1001_1111_1111_1111; // manufacturer low byte
            'h0114: data_z3_hi16 <= 'b0001_1111_1111_1111;

            /*'h0018: data_z3_hi16 <= 'b1111_1111_1111_1111; // serial 01 01 01 01
            'h0118: data_z3_hi16 <= 'b1110_1111_1111_1111; //
            'h001c: data_z3_hi16 <= 'b1111_1111_1111_1111; //
            'h011c: data_z3_hi16 <= 'b1110_1111_1111_1111; //
            'h0020: data_z3_hi16 <= 'b1111_1111_1111_1111; //
            'h0120: data_z3_hi16 <= 'b1110_1111_1111_1111; //
            'h0024: data_z3_hi16 <= 'b1111_1111_1111_1111; //
            'h0124: data_z3_hi16 <= 'b1110_1111_1111_1111; // */

`ifdef VARIANT_AUTOBOOT
            'h0028: data_z3_hi16 <= 'b1001_1111_1111_1111; // autoboot rom vector (er_InitDiagVec)
`else
            'h0028: data_z3_hi16 <= 'b1111_1111_1111_1111;
`endif
            'h0128: data_z3_hi16 <= 'b1111_1111_1111_1111; // = ~0x6000
            'h002c: data_z3_hi16 <= 'b1111_1111_1111_1111;
            'h012c: data_z3_hi16 <= 'b1111_1111_1111_1111;

            default: data_z3_hi16 <= 'b1111_1111_1111_1111;
          endcase
        end

        Z3_AUTOCONF_WRITE: begin
          if (z3_cycle_over) begin
            zorro_state <= Z3_CONFIGURING;
          end else if (z3_ds0||z3_ds1||z3_ds2||z3_ds3) begin
            dtack <= 1;
            zorro_state <= Z3_DTACK;
            casex (z3addr[15:0])
              'hXX44: begin
                if (!z3_curpic) begin
                  z3_ram_low[31:16] <= z3_din_high_s2;
                end else begin
                  z3_fast_low[31:16] <= z3_din_high_s2;
                end
                z3_confdone <= 1;
              end
              'hXX48: begin
              end
              'hXX4c: begin
                // shutup
                z3_confdone <= 1;
              end
            endcase
          end
        end

        Z3_CONFIGURING: begin
          z3_cycle_lost <= 0;
          if (z_cfgin && z3addr_autoconfig) begin
            if (zorro_read) begin
              // autoconfig ROM
              zorro_state <= Z3_AUTOCONF_READ;
              slaven <= 1;
            end else begin
              // write to autoconfig register
              zorro_state <= Z3_AUTOCONF_WRITE;
              slaven <= 1;
            end
          end else begin
            dataout_z3 <= 0;
            slaven <= 0;
            dtack <= 0;
            dtack_counter <= 0;
          end
        end

        Z3_DTACK: begin
          // see Z3_ENDCYCLE
          dtack_counter <= dtack_counter + 1'b1;
          if (dtack_counter >= dtack_timeout) begin
            dtack <= 0;
          end

          if (z3_cycle_over) begin
            dtack <= 0;
            dataout_z3 <= 0;
            slaven <= 0;
            if (z3_confdone) begin
              zorro_state <= CONFIGURED;
            end else
              zorro_state <= Z3_CONFIGURING;
          end
        end
`endif

        CONFIGURED: begin
          if (ram_low) begin
            ram_high <= ram_low + `RAM_SIZE;
            reg_low <= ram_low + 'h1000;
            reg_high <= ram_low + 'h2000;
          end

`ifdef ZORRO3
          if (z3_ram_low) begin
            z3_ram_high  <= z3_ram_low + `Z3_SIZE_128MB;
            z3_reg_low   <= z3_ram_low + 'h1000;
            z3_reg_high  <= z3_ram_low + 'h2000;
            z3_mem_low   <= z3_ram_low + 32'h10000;
          end

`ifdef VARIANT_Z3_FASTRAM
          if (z3_fast_low) begin
            z3_fast_high  <= z3_fast_low + `Z3_SIZE_256MB;
            z3_fast_ddr_delta <= z3_fast_low - (`Z3_FASTRAM_ARM_BASE - `ARM_MEMORY_START);
          end

          // issue #25: advertise the second (fast-RAM) PIC only once the
          // firmware has signalled the DDR window is ready (slv_reg6[0]). On a
          // cold boot the Zynq may still be booting from SD when a fast
          // accelerator (e.g. BFG9060) memory-tests Zorro III RAM; exposing the
          // fast-RAM board before its DDR backing is up makes that test mark it
          // "defective". Withholding the PIC until ready avoids the false
          // failure - it appears on the next autoconfig once ready. Warm resets
          // keep fastram_ready set, so they are unaffected.
          if (!z3_curpic && fastram_ready) begin
            z3_curpic <= 1'b1;
            z3_confdone <= 0;
            zorro_state <= Z3_CONFIGURING;
          end else begin
            z3_curpic <= 1'b0;
            zorro_state <= CONFIGURED_CLEAR;
          end
`else
          z3_curpic <= 1'b0;
          zorro_state <= CONFIGURED_CLEAR;
`endif

`else
// ZORRO 2
          zorro_state <= CONFIGURED_CLEAR;
`endif
        end

        CONFIGURED_CLEAR: begin
          z_confout <= 1;
`ifdef ZORRO3
          zorro_state <= Z3_IDLE;
`else
          zorro_state <= Z2_IDLE;
`endif
        end

        // ---------------------------------------------------------------------------------
`ifdef ZORRO2
        Z2_CONFIGURING: begin
          z_ovr <= 0;
          if (z2_addr_valid && z2addr_autoconfig && z_cfgin) begin
            if (z2_read) begin
              // read iospace 'he80000 (Autoconfig ROM)
              dataout_enable <= 1;
              slaven <= 1;

              case (z2_mapped_addr[7:0])
`ifdef VARIANT_AUTOBOOT
                8'h00: data_out <= 'b1101_1111_1111_1111; // zorro 2 (11), no pool (0) rom (1)
`else
                8'h00: data_out <= 'b1100_1111_1111_1111; // zorro 2 (11), no pool (0) no rom (0)
`endif
`ifdef VARIANT_2MB
                8'h02: data_out <= 'b0110_1111_1111_1111; // next board unrelated (0), 2mb (110)
`else
                8'h02: data_out <= 'b0111_1111_1111_1111; // next board unrelated (0), 4mb (111)
`endif
                8'h04: data_out <= 'b1111_1111_1111_1111; // product number
                8'h06: data_out <= 'b1100_1111_1111_1111; // (3)

                8'h08: data_out <= 'b0111_1111_1111_1111; // er_Type=0x80 (ERTF_DIAGVALID), er_Flags=0x00
                8'h0a: data_out <= 'b1111_1111_1111_1111; // er_Flags=0x00 (log=phys)

                8'h10: data_out <= 'b1001_1111_1111_1111; // manufacturer high byte inverted (02)
                8'h12: data_out <= 'b0010_1111_1111_1111; //
                8'h14: data_out <= 'b1001_1111_1111_1111; // manufacturer low byte (9a)
                8'h16: data_out <= 'b0001_1111_1111_1111;

                /*8'h18: data_out <= 'b1111_1111_1111_1111; // serial 01 01 01 01
                8'h1a: data_out <= 'b1110_1111_1111_1111; //
                8'h1c: data_out <= 'b1111_1111_1111_1111; //
                8'h1e: data_out <= 'b1110_1111_1111_1111; //
                8'h20: data_out <= 'b1111_1111_1111_1111; //
                8'h22: data_out <= 'b1110_1111_1111_1111; //
                8'h24: data_out <= 'b1111_1111_1111_1111; //
                8'h26: data_out <= 'b1110_1111_1111_1111; // */

`ifdef VARIANT_AUTOBOOT
                8'h28: data_out <= 'b1001_1111_1111_1111; // autoboot rom vector (er_InitDiagVec)
`else
                8'h28: data_out <= 'b1111_1111_1111_1111;
`endif
                8'h2a: data_out <= 'b1111_1111_1111_1111; // = ~0x6000
                8'h2c: data_out <= 'b1111_1111_1111_1111;
                8'h2e: data_out <= 'b1111_1111_1111_1111;

                8'h40: data_out <= 'b0000_0000_0000_0000; // interrupts (not inverted)
                8'h42: data_out <= 'b0000_0000_0000_0000; //

                default: data_out <= 'b1111_1111_1111_1111;
              endcase
            end else begin
              // write to autoconfig register
              if (z2_datastrobe_synced) begin
                case (z2_mapped_addr[7:0])
                  8'h48: begin
                    ram_low[31:24] <= 8'h0;
                    ram_low[23:20] <= zdata_in_sync[15:12];
                    ram_low[15:0] <= 16'h0;
                    zorro_state <= Z2_PRE_CONFIGURED; // configured
                  end
                  8'h4a: begin
                    ram_low[31:24] <= 8'h0;
                    ram_low[19:16] <= zdata_in_sync[15:12];
                    ram_low[15:0] <= 16'h0;
                  end

                  8'h4c: begin
                    zorro_state <= Z2_PRE_CONFIGURED; // configured, shut up
                  end
                endcase
              end
            end
          end else begin
            // no address match
            dataout_enable <= 0;
            slaven <= 0;
          end
        end
        Z2_PRE_CONFIGURED: begin
          if (!z2_addr_valid) begin
            zorro_state <= CONFIGURED;
          end
        end
        Z2_IDLE: begin
          if (z2_addr_valid) begin

            if (z2_write && z2addr_in_reg) begin
              // write to register
              dataout_enable <= 0;
              slaven <= 1;
              z_ovr <= 1;
              zaddr_regpart <= z2_mapped_addr[15:0];
              zorro_state <= Z2_REGWRITE;

            end else if (z2_read && z2addr_in_reg) begin
              // read from registers
              // data_out keeps the previous value until the read data arrives
              dataout_enable <= 1;
              slaven <= 1;
              z_ovr <= 1;
              zaddr_regpart <= z2_mapped_addr[15:0];
              zorro_state <= Z2_REGREAD;

            end else if (z2_read && z2addr_in_ram) begin
              // read RAM
              // request ram access from arbiter
              last_addr <= z2_mapped_addr-ram_low; // differently done in z3
              dataout_enable <= 1;
              slaven <= 1;
              z_ovr <= 1;
              zorro_state <= WAIT_READ;

            end else if (z2_write && z2addr_in_ram) begin
              // write RAM
              last_addr <= z2_mapped_addr-ram_low;
              dataout_enable <= 0;
              slaven <= 1;
              z_ovr <= 1;
              z2_write_fast <= slv_reg6[1];
              // Only this FSM posts writes. A free slot stays reserved
              // through the late /UDS and /LDS of this cycle. If busy,
              // fall back to DTACK at the post, never at the strobe.
              if (slv_reg6[2:1] == 2'b11 && z2addr_ddr_write &&
                  m00_write_can_post && !z_reset)
                dtack <= 1;
              zorro_state <= WAIT_WRITE;

            end else begin
              dataout_enable <= 0;
              slaven <= 0;
            end

          end else begin
            dataout_enable <= 0;
            slaven <= 0;
          end
        end
        Z2_REGWRITE: begin
          // A direct doorbell publishes DDR data, even without an ARM ack.
          if (z2_datastrobe_synced &&
              ((zaddr_regpart & SDK_REG_OFFSET_MASK) != SDK_REG_DOORBELL &&
               (zaddr_regpart & SDK_REG_OFFSET_MASK) != SDK_REG_DOORBELL_Z3_LO ||
               (m00_writes_drained && !z_reset))) begin
            regdata_in <= zdata_in_sync;
            regwrite_addr <= zaddr_regpart;
            zorro_state <= REGWRITE;
          end
        end
        
        // =================
        
        WAIT_READ: begin
          if (last_addr<'h2000)
            // read via ARM
            zorro_state <= WAIT_READ3;
          else begin
            // read via AXI DMA, once the port is idle (see rd_out)
            if (rd_idle) begin
              m00_axi_arlen <= 'h0;
              m00_axi_arburst <= 'h0;
              if (last_addr>='ha000 && last_addr<'h10000)
                m00_axi_araddr  <= (`USB_BLOCK_STORAGE_ADDRESS - 32'ha000) + {last_addr[23:2],2'b00};
              else
              if (last_addr>='h8000 && last_addr<'hA000)
                m00_axi_araddr  <= (`TX_FRAME_ADDRESS - 32'h8000) + {last_addr[23:2],2'b00};
              else
              if (last_addr>='h2000 && last_addr<'h6000)
                m00_axi_araddr  <= (`RX_BACKLOG_ADDRESS - 32'h2000) + {last_addr[23:2],2'b00} + {eth_rx_frame_select, 11'h0}; // 11'h0 is FRAME_SIZE = 2048
              else
              if (last_addr>='h6000 && last_addr<'h8000)
                m00_axi_araddr  <= (`BOOT_ROM_ADDRESS - 32'h6000) + {last_addr[23:2],2'b00};
              else
                m00_axi_araddr  <= `ARM_MEMORY_START + {last_addr[23:2],2'b00};

              m00_axi_arvalid <= 1;
              rd_req_fill <= 0;
              zorro_state <= WAIT_READ2;
            end
          end
        end

        WAIT_READ2: begin
          if (!rd_out && !m00_axi_arvalid) begin
            zorro_state <= WAIT_READ;           // the fabric reset took the read: ask again
          end else if (rd_out && !rd_fill && !rd_discard && m00_axi_rvalid) begin
            zorro_state <= WAIT_READ2D;
            
            // le endian swap
            if (last_addr[1] == 1)
              data_out <= {m00_axi_rdata[23:16], m00_axi_rdata[31:24]};
            else
              data_out <= {m00_axi_rdata[7:0], m00_axi_rdata[15:8]};
          end
        end
        
        WAIT_READ2D: begin
          // delay state 3
          dtack_counter <= 0;
          dtack <= 1;
          zorro_state <= Z2_ENDCYCLE;
        end
        
        WAIT_READ3: begin
          if (m00_writes_drained && !z_reset) begin
            zorro_ram_read_request <= 1;
            zorro_state <= WAIT_READ3B;
          end
        end
        
        WAIT_READ3B: begin
          if (zorro_ram_read_flag) begin
            zorro_ram_read_request <= 0;

            data_out <= axi_reg1[15:0];
            zorro_state <= WAIT_READ3C;
          end
        end
        
        WAIT_READ3C: begin
          if (!zorro_ram_read_flag) begin
            dtack_counter <= 0;
            zorro_state <= WAIT_READ2D;
          end
        end
        
        // =================
        
        WAIT_WRITE: begin
          // An early DTACK stays asserted until after data capture.
          // Start its normal timeout only in Z2_ENDCYCLE. If /AS went
          // away without data, do not take the next cycle's strobes.
          if (!z2_addr_valid) begin
            dtack <= 0;
            slaven <= 0;
            z_ovr <= 0;
            zorro_state <= Z2_IDLE;
          end else if (z2_datastrobe_synced) begin
            zorro_write_capture_bytes <= {~znUDS_sync[2],~znLDS_sync[2]}; // FIXME was 1
            zorro_write_capture_data <= zdata_in_sync;

            // Registers go to the ARM, and so do writes to the receive
            // window and the boot ROM, which it drops. The transmit and
            // SD/USB windows and the frame buffer are written to DDR here,
            // as on Zorro III.
            if (last_addr<'h8000)
              zorro_state <= WAIT_WRITE2;
            else
              zorro_state <= WAIT_WRITE_DMA_Z2;
          end
        end
        WAIT_WRITE2: begin
          if (m00_writes_drained && !z_reset) begin
            zorro_ram_write_bytes <= {2'b0,zorro_write_capture_bytes};
            zorro_ram_write_data  <= {16'b0,zorro_write_capture_data};
            zorro_ram_write_request <= 1;
            zorro_state <= Z2_WRITE_FINALIZE;
          end
        end
        WAIT_WRITE_DMA_Z2: begin
          // With DTACK already out the slot is ours. Even if the fabric
          // resets between decode and capture, save the payload for replay.
          if (dtack || (m00_write_can_post && !z_reset)) begin
            if (last_addr[1])
              m00_axi_wstrb_z3 <= {zorro_write_capture_bytes[0],zorro_write_capture_bytes[1],2'b0};
            else
              m00_axi_wstrb_z3 <= {2'b0,zorro_write_capture_bytes[0],zorro_write_capture_bytes[1]};

            // same window mapping as the reads in WAIT_READ
            if (last_addr>='ha000 && last_addr<'h10000)
              m00_axi_awaddr_z3 <= (`USB_BLOCK_STORAGE_ADDRESS - 32'ha000) + {last_addr[23:2],2'b00};
            else
            if (last_addr>='h8000 && last_addr<'ha000)
              m00_axi_awaddr_z3 <= (`TX_FRAME_ADDRESS - 32'h8000) + {last_addr[23:2],2'b00};
            else
              m00_axi_awaddr_z3 <= (last_addr+`ARM_MEMORY_START)&'hfffffc;
            m00_axi_wdata_z3   <= {zorro_write_capture_data[7:0],zorro_write_capture_data[15:8],zorro_write_capture_data[7:0],zorro_write_capture_data[15:8]};
            m00_axi_awvalid_z3 <= 1;
            m00_axi_wvalid_z3 <= 1;
            if (z2_write_fast) begin
              if (!m00_axi_aresetn)
                m00_write_lost <= 1;
              dtack <= 1;
              zorro_state <= Z2_ENDCYCLE;
            end else
              zorro_state <= WAIT_WRITE_DMA_Z2_FINALIZE;
          end
        end
        WAIT_WRITE_DMA_Z2_FINALIZE: begin
          if (!m00_axi_aresetn)
            zorro_state <= WAIT_WRITE_DMA_Z2;
          else if (m00_write_transfer_done) begin
            dtack <= 1;
            zorro_state <= Z2_ENDCYCLE;
          end
        end
        Z2_WRITE_FINALIZE: begin
          if (zorro_ram_write_flag) begin
            zorro_state <= Z2_WRITE_FINALIZE2;
            zorro_ram_write_request <= 0;
          end
        end
        
        Z2_WRITE_FINALIZE2: begin
          if (!zorro_ram_write_flag) begin
            zorro_state <= Z2_ENDCYCLE;
            dtack <= 1;
            //slaven <= 0;
          end
        end
        
        Z2_ENDCYCLE: begin
          z_ovr <= 0;

          dtack_counter <= dtack_counter + 1'b1;
          if (dtack_counter >= dtack_timeout) begin
            dtack <= 0;
          end

          if (!z2_addr_valid) begin
            dtack <= 0;
            slaven <= 0;
            dataout_enable <= 0;
            zorro_state <= Z2_IDLE;
            dtack_counter <= 0;
          end
        end
        // 16bit reg read
        Z2_REGREAD_POST: begin
          if (zaddr_regpart[1]==1'b1)
            data_out <= rr_data[15:0];
          else
            data_out <= rr_data[31:16];
          // Keep data_out stable for one clock before DTACK rises, like
          // the Z2 memory-read path (WAIT_READ2 -> WAIT_READ2D).  Register
          // reads used to assert DTACK on the same edge, leaving no data
          // setup margin on marginal buses (back-to-back descriptor reads
          // could sample a halfword as zero).
          zorro_state <= Z2_REGREAD_DTACK;
        end
        Z2_REGREAD_DTACK: begin
          dtack <= 1;
          zorro_state <= Z2_ENDCYCLE;
        end
        // relaxing the data pipeline a bit
        Z2_REGREAD: begin
          regread_addr <= zaddr_regpart[11:0];
          zorro_state <= REGREAD;
        end
`endif

`ifdef ZORRO3
        // =========================================================================
        // ZORRO 3
        // =========================================================================

        Z3_REGWRITE_PRE: begin
          if (z3_cycle_over) begin
            zorro_state <= Z3_IDLE;
          end else if (z3_ds1) begin
            regdata_in <= z3_din_low_s2;
            z3addr_regpart <= (z3addr[15:0])|16'h2;
            zorro_state <= Z3_REGWRITE;
          end else if (z3_ds3) begin
            regdata_in <= z3_din_high_s2;
            z3addr_regpart <= z3addr[15:0];
            zorro_state <= Z3_REGWRITE;
          end
        end

        Z3_REGREAD_PRE: begin
          z3addr_regpart <= z3addr[15:0]; //|16'h2;
          zorro_state <= Z3_REGREAD;
          dataout_z3 <= 1;
        end

        Z3_IDLE: begin
          dtack_counter <= 0;
          z3_cycle_lost <= 0;
          mpf_served <= 0;

          if (z3_fcs_state==0) begin
            // falling edge of /FCS

            // The early write path, on the first edge of the cycle:
            // z3addr_in_ram and z3_mapped_addr are not there yet, z3pre_mem
            // is. DTACK goes out now; DOE holds it back at the pin until data
            // time, and the master samples it only after its strobes.
            // A write that finds the port busy takes the fast path below,
            // with the fast path's strobe timing.
            if (z3_write_early && z3pre_mem && zorro_write && m00_write_can_post && !z_reset
`ifdef ZORRO_BUS_PROBE
                // the probe's own paths replace the firmware's
                && !bp_early_ack && !bp_gate && bp_delay == 0
`endif
               ) begin
              slaven <= 1;
              dtack <= 1;
              zorro_state <= Z3_WRITE_EARLY_B;
            end else
            if (zorro_write && z3addr_in_reg) begin
              // FIXME doesn't support 32 bit access
              // write to register
              sdk_last_z3addr <= z3addr;
              // every register write retires the read-ahead line; the
              // doorbell and the interrupt acknowledge are answered here and
              // never reach Z3_REGWRITE_PRE
              mpf_valid <= 0;
              mpf_next_ok <= 0;
              case (z3addr[15:0] & SDK_REG_OFFSET_MASK)
                SDK_REG_DOORBELL: begin
                  if (m00_writes_drained && !z_reset) begin
                    sdk_doorbell_pending <= 1;
                    sdk_doorbell_early_count <= sdk_doorbell_early_count + 1;
                    dtack <= 1;
                    zorro_state <= Z3_ENDCYCLE;
                  end
                end
                SDK_REG_IRQ_ACK: begin
                  sdk_irq_ack_pending <= 1;
                  sdk_irq_ack_early_count <= sdk_irq_ack_early_count + 1;
                  dtack <= 1;
                  zorro_state <= Z3_ENDCYCLE;
                end
                default: begin
                  zorro_state <= Z3_REGWRITE_PRE;
                end
              endcase
              slaven <= 1;
            end else if (zorro_read && z3addr_in_reg) begin
              // read registers
              data_z3_hi16 <= default_data;
              data_z3_low16 <= default_data;
              zorro_state <= Z3_REGREAD_PRE;
              slaven <= 1;
            end else if (z3addr_in_ram && zorro_write) begin
              // write to memory
              slaven <= 1;
              z3_write_fast <= z3_write_fast_req;

`ifdef ZORRO_BUS_PROBE
              // experiments, when the write can be posted the moment its
              // strobes arrive: DTACK two edges later than the early path
              // has it, or DTACK from the strobe pins
              if ((bp_early_ack || bp_gate) && bp_memory && m00_write_can_post && !z_reset) begin
                z3_early_addr <= `ARM_MEMORY_START + z3_mapped_addr;
                if (bp_early_ack)
                  dtack <= 1;
                else
                  bp_gate_armed <= 1;
                zorro_state <= Z3_WRITE_EARLY;
              end else
`endif
              zorro_state <= Z3_WRITE_PRE;
            end else if (z3addr_in_ram && zorro_read) begin
              // read from memory
              // Turn the drivers on here, ahead of the data: the bus
              // transceivers take longer to change direction than to pass
              // data, and DTACK follows the data by only one clock.
              data_z3_hi16  <= default_data;
              data_z3_low16 <= default_data;
              dataout_z3 <= 1;
              slaven <= 1;
              // every read below card memory retires the read-ahead line,
              // those DDR answers included
              if (!(|z3_mapped_addr[31:16])) begin
                mpf_valid <= 0;
                mpf_next_ok <= 0;
              end

`ifndef VARIANT_FW20
              if (z3_mapped_addr<'h2000)
                zorro_state <= Z3_READ_UPPER;
              else
                zorro_state <= WAIT_READ_DMA_Z3;
`else
              zorro_state <= Z3_READ_UPPER;
`endif
              // the read-ahead line holds this address, further up than the
              // longword it keeps ready
              if (mpf_hit && mpf_valid && !mpf_retire_now && |z3_mapped_addr[31:16]) begin
                data_z3_hi16  <= {mpf_buf[mpf_hit_idx][7:0],   mpf_buf[mpf_hit_idx][15:8]};
                data_z3_low16 <= {mpf_buf[mpf_hit_idx][23:16], mpf_buf[mpf_hit_idx][31:24]};
                mpf_zlast <= z3addr;
                mpf_next_addr <= z3addr + 32'd4;
                mpf_next_idx <= {1'b0, mpf_hit_idx} + 5'd1;
                mpf_next_ok <= 0;
                mpf_served <= 1;
                zorro_state <= Z3_RD_DTACK;
              end
            end else begin
              // address not recognized
              slaven <= 0;
            end

          end else begin
            // not in a cycle
            slaven <= 0;
            // ... unless /FCS falls on this edge for the longword the
            // read-ahead line keeps ready: its data goes on the pins now and
            // Z3_RD_DTACK sets DTACK on the next edge.
            if (mpf_next_now && !mpf_retire_now && !z_reset) begin
              data_z3_hi16  <= {mpf_next_data[7:0],   mpf_next_data[15:8]};
              data_z3_low16 <= {mpf_next_data[23:16], mpf_next_data[31:24]};
              dataout_z3 <= 1;
              slaven <= 1;
              mpf_zlast <= mpf_next_addr;
              mpf_next_addr <= mpf_next_addr + 32'd4;
              mpf_next_idx <= mpf_next_idx + 5'd1;
              mpf_next_ok <= 0;
              mpf_served <= 1;
              zorro_state <= Z3_RD_DTACK;
            end
          end
        end

        Z3_REGWRITE: begin
          regwrite_addr <= z3addr_regpart;
          zorro_state <= REGWRITE;
          dtack <= 1;
        end

        Z3_REGREAD: begin
          regread_addr <= z3addr_regpart[11:0];
          zorro_state <= REGREAD;
        end

        // 32bit reg read
        // Z3 reads load data_z3_* here and let Z3_RD_DTACK assert DTACK on
        // the next edge, once the data is on the pins (see Z3_RD_DTACK).
        Z3_REGREAD_POST: begin
          data_z3_hi16  <= rr_data[31:16];
          data_z3_low16 <= rr_data[15:0];
          zorro_state <= Z3_RD_DTACK;
        end

        Z3_READ_UPPER: begin
          if (z3_cycle_over) begin
            zorro_state <= Z3_IDLE;
          end else if (m00_writes_drained && !z_reset) begin
            zorro_state <= Z3_READ_DELAY1;
            last_z3addr <= z3_mapped_addr;
            zorro_ram_read_request <= 1;
          end
        end

        Z3_READ_DELAY1: begin
          data_z3_hi16 <= axi_reg1[31:16];
          data_z3_low16 <= axi_reg1[15:0];

          if (zorro_ram_read_flag) begin
            zorro_ram_read_request <= 0; // acknowledge read request done
            zorro_state <= Z3_READ_DELAY2; // CHECK DELAY
          end
        end

        Z3_READ_DELAY2: begin
          // data_z3_* was loaded in Z3_READ_DELAY1, at least one edge ago:
          // it is on the pins when DTACK is set
          if (!zorro_ram_read_flag) begin
            zorro_state <= Z3_ENDCYCLE;
            dtack <= 1;
            slaven <= 0;
          end
        end

        Z3_WRITE_PRE: begin
          if (z3_cycle_over) begin
            zorro_state <= Z3_IDLE;
          end else if (z3_ds0||z3_ds1||z3_ds2||z3_ds3) begin
            // Each strobe has its own synchroniser, and two of them can
            // resolve a clock apart. The state that reads all four comes at
            // least one clock after the first is seen: at once on the fast
            // path, after Z3_WRITE_PRE2 on the safe one.
            // FIXME DMA temporarily disabled for FW2.0
`ifndef VARIANT_FW20
            if (z3_mapped_addr >= 'h2000 && z3_write_fast)
              zorro_state <= WAIT_WRITE_DMA_Z3;
            else
`endif
            zorro_state <= Z3_WRITE_PRE2;
          end
        end

        // The early write path. DTACK went out before z3_mapped_addr was
        // there; this is the first edge that can read it.
        Z3_WRITE_EARLY_B: begin
          z3_early_addr <= `ARM_MEMORY_START + z3_mapped_addr;
          if (z3_cycle_over)
            zorro_state <= Z3_IDLE;
          else
            zorro_state <= Z3_WRITE_EARLY;
        end

        // The master has its DTACK before the card has seen the strobes and
        // may end the cycle once it has asserted them, so the data is taken
        // at the first strobe. The strobes are read for two more edges: each
        // has its own synchroniser and the two pairs of a longword can
        // arrive apart. Without a strobe there was no write.
        Z3_WRITE_EARLY: begin
          if (z3_ds0||z3_ds1||z3_ds2||z3_ds3) begin
            z3_early_data <= {z3_din_low_s2[7:0], z3_din_low_s2[15:8], z3_din_high_s2[7:0], z3_din_high_s2[15:8]};
            z3_early_strobes <= {z3_ds0, z3_ds1, z3_ds2, z3_ds3};
            dtack <= 1;         // the probe's strobe-gated DTACK has none yet
            zorro_state <= Z3_WRITE_EARLY2;
          end else if (z3_cycle_over) begin
            zorro_state <= Z3_IDLE;
          end
        end

        Z3_WRITE_EARLY2: begin
          z3_early_strobes <= z3_early_strobes | {z3_ds0, z3_ds1, z3_ds2, z3_ds3};
          zorro_state <= Z3_WRITE_EARLY3;
        end

        Z3_WRITE_EARLY3: begin
          z3_early_strobes <= z3_early_strobes | {z3_ds0, z3_ds1, z3_ds2, z3_ds3};
          zorro_state <= Z3_WRITE_EARLY_POST;
        end

        // The write is in z3_early_*, whatever the bus does now. It was
        // taken up while the port was free; only a fabric reset in between
        // makes this state wait. Z3_ENDCYCLE then finds the cycle over, or
        // holds DTACK as for any other.
        //
        // An Amiga reset that arrives between the DTACK and this post takes
        // the write with it. No cycle can come in between (the state machine
        // answers none before the post), so the card is left as if the reset
        // had come one write sooner.
        Z3_WRITE_EARLY_POST: begin
          if (m00_write_can_post) begin
            m00_axi_wstrb_z3 <= z3_early_strobes;
            m00_axi_awaddr_z3 <= z3_early_addr;
            m00_axi_wdata_z3 <= z3_early_data;
            m00_axi_awvalid_z3 <= 1;
            m00_axi_wvalid_z3 <= 1;
            zorro_state <= Z3_ENDCYCLE;
          end
        end

        Z3_WRITE_PRE2: begin
          // FIXME DMA temporarily disabled for FW2.0
`ifdef VARIANT_FW20
          zorro_state <= Z3_WRITE_UPPER;
`else
          if (z3_mapped_addr<'h2000)
            zorro_state <= Z3_WRITE_UPPER;
          else
            zorro_state <= WAIT_WRITE_DMA_Z3;
`endif
        end

        Z3_WRITE_UPPER: begin
          if (z3_cycle_over) begin
            zorro_state <= Z3_IDLE;
          end else if (m00_writes_drained && !z_reset) begin
            last_z3addr <= z3_mapped_addr;
            zorro_ram_write_bytes <= {z3_ds3,z3_ds2,z3_ds1,z3_ds0};
            zorro_ram_write_data  <= {z3_din_high_s2,z3_din_low_s2};
            zorro_ram_write_request <= 1;
            zorro_state <= Z3_WRITE_FINALIZE;
          end
        end

        Z3_WRITE_FINALIZE: begin
          if (zorro_ram_write_flag) begin
            zorro_ram_write_request <= 0; // acknowledge write request done
            zorro_state <= Z3_WRITE_FINALIZE2;
          end
        end
        
        Z3_WRITE_FINALIZE2: begin
          if (!zorro_ram_write_flag) begin
            zorro_state <= Z3_ENDCYCLE;
            dtack <= 1;
            slaven <= 0;
          end
        end

        WAIT_READ_DMA_Z3: begin
          if (z3_cycle_over) begin
            zorro_state <= Z3_IDLE;
          end else if (z3_mapped_addr>='h2000 && z3_mapped_addr<'h6000) begin
            // receive window: answer from the read-ahead line, or fill it
            if (rxpf_valid && rxpf_select == eth_rx_frame_select &&
                z3_mapped_addr > rxpf_last &&
                rxpf_rx_addr >= rxpf_base &&
                rxpf_rx_addr < rxpf_base + {rxpf_total, 2'b00}) begin
              rxpf_idx <= rxpf_hit_idx;
              zorro_state <= Z3_RXPF_SERVE;
            end else if (rd_idle) begin
              m00_axi_araddr  <= rxpf_rx_addr;
              m00_axi_arlen   <= rxpf_beats - 1'b1;
              m00_axi_arburst <= 'h1; // INCR
              m00_axi_arvalid <= 1;
              rd_req_fill <= 1;
              rd_req_fill_mem <= 0;
              rxpf_base   <= rxpf_rx_addr;
              rxpf_total  <= rxpf_beats;
              rxpf_got    <= 0;
              rxpf_valid  <= 1;
              rxpf_select <= eth_rx_frame_select;
              rxpf_idx    <= 0;
              zorro_state <= Z3_RXPF_SERVE;
            end
          end else if (z3_read_ahead && |z3_mapped_addr[31:16]) begin
            // card memory, a miss of the read-ahead line: ask for a new one
            if (rd_idle) begin
              m00_axi_araddr  <= `ARM_MEMORY_START + z3_mapped_addr;
              m00_axi_arlen   <= mpf_beats - 1'b1;
              m00_axi_arburst <= 'h1; // INCR
              m00_axi_arvalid <= 1;
              rd_req_fill <= 1;
              rd_req_fill_mem <= 1;
              mpf_zbase <= z3addr;
              mpf_zlast <= z3addr;
              mpf_next_addr <= z3addr + 32'd4;
              mpf_next_idx <= 5'd1;
              mpf_next_ok <= 0;
              mpf_got   <= 0;
              mpf_valid <= 1;
              mpf_age   <= 0;
              zorro_state <= Z3_MPF_SERVE;
            end
          end else if (rd_idle) begin
            m00_axi_arlen   <= 'h0;
            m00_axi_arburst <= 'h0;
            rd_req_fill_mem <= 0;
            if (z3_mapped_addr>='ha000 && z3_mapped_addr<'h10000)
              m00_axi_araddr  <= (`USB_BLOCK_STORAGE_ADDRESS - 32'ha000) + z3_mapped_addr;
            else
            if (z3_mapped_addr>='h8000 && z3_mapped_addr<'hA000)
              m00_axi_araddr  <= (`TX_FRAME_ADDRESS - 32'h8000) + z3_mapped_addr;
            else
            if (z3_mapped_addr>='h6000 && z3_mapped_addr<'h8000)
              m00_axi_araddr  <= (`BOOT_ROM_ADDRESS - 32'h6000) + z3_mapped_addr;
            else
              m00_axi_araddr  <= `ARM_MEMORY_START + (z3_mapped_addr/*&32'hfffffffc*/); // max 256MB

            m00_axi_arvalid  <= 1;
            rd_req_fill <= 0;
            zorro_state <= WAIT_READ_DMA_Z3B;
          end
        end

        Z3_RXPF_SERVE: begin
          if (z3_cycle_over) begin
            // the line keeps filling on its own and can answer later reads
            zorro_state <= Z3_IDLE;
          end else if (rxpf_got > {1'b0, rxpf_idx}) begin
            data_z3_hi16  <= {rxpf_buf[rxpf_idx][7:0],   rxpf_buf[rxpf_idx][15:8]};
            data_z3_low16 <= {rxpf_buf[rxpf_idx][23:16], rxpf_buf[rxpf_idx][31:24]};
            rxpf_last <= z3_mapped_addr;
            zorro_state <= Z3_RD_DTACK;
          end else if (!rxpf_valid || (!rd_out && !m00_axi_arvalid)) begin
            // the fill ended (or a reset took it) without this beat: retire
            // the line so the retry misses instead of hitting it again
            rxpf_valid <= 0;
            zorro_state <= WAIT_READ_DMA_Z3;
          end
        end

        // A miss of the read-ahead line is answered by the first beat of its
        // new line, on the edge the beat lands, as a single read would be.
        Z3_MPF_SERVE: begin
          if (z3_cycle_over) begin
            zorro_state <= Z3_IDLE;
          end else if (rd_out && rd_fill && rd_fill_mem && !rd_discard &&
                       m00_axi_rvalid && mpf_got == 0) begin
            data_z3_hi16  <= {m00_axi_rdata[7:0], m00_axi_rdata[15:8]};
            data_z3_low16 <= {m00_axi_rdata[23:16], m00_axi_rdata[31:24]};
            zorro_state <= Z3_RD_DTACK;
          end else if (mpf_got != 0) begin
            data_z3_hi16  <= {mpf_buf[0][7:0],   mpf_buf[0][15:8]};
            data_z3_low16 <= {mpf_buf[0][23:16], mpf_buf[0][31:24]};
            zorro_state <= Z3_RD_DTACK;
          end else if (!mpf_valid || (!rd_out && !m00_axi_arvalid)) begin
            // retired, or a reset took the fill before its first beat
            mpf_valid <= 0;
            zorro_state <= WAIT_READ_DMA_Z3;
          end
        end

        WAIT_READ_DMA_Z3B: begin
          if (!rd_out && !m00_axi_arvalid) begin
            zorro_state <= WAIT_READ_DMA_Z3;   // the fabric reset took the read: ask again
          end else if (rd_out && !rd_fill && !rd_discard && m00_axi_rvalid) begin
            zorro_state <= Z3_RD_DTACK;
            data_z3_hi16 <= {m00_axi_rdata[7:0], m00_axi_rdata[15:8]};
            data_z3_low16 <= {m00_axi_rdata[23:16], m00_axi_rdata[31:24]};
          end
        end

        WAIT_WRITE_DMA_Z3: begin
          if (z3_cycle_over) begin
            zorro_state <= Z3_IDLE;
          end else if (m00_write_can_post && !z_reset) begin
            m00_axi_wstrb_z3 <= {z3_ds0, z3_ds1, z3_ds2, z3_ds3};
            if (z3_mapped_addr >= 'hA000 && z3_mapped_addr < 'h10000)
              m00_axi_awaddr_z3 <= (`USB_BLOCK_STORAGE_ADDRESS - 32'hA000) + z3_mapped_addr;
            else if (z3_mapped_addr >= 'h8000 && z3_mapped_addr < 'hA000)
              m00_axi_awaddr_z3 <= (`TX_FRAME_ADDRESS - 32'h8000) + z3_mapped_addr;
            else if (z3_mapped_addr >= 'h2000 && z3_mapped_addr < 'h8000)
              m00_axi_awaddr_z3 <= (`RX_FRAME_ADDRESS - 32'h2000) + z3_mapped_addr;
            else
              m00_axi_awaddr_z3 <= `ARM_MEMORY_START + z3_mapped_addr;
            m00_axi_wdata_z3 <= {z3_din_low_s2[7:0], z3_din_low_s2[15:8], z3_din_high_s2[7:0], z3_din_high_s2[15:8]};
            m00_axi_awvalid_z3 <= 1;
            m00_axi_wvalid_z3 <= 1;
            // Fast path: DTACK goes out with the post and does not wait for
            // the AXI handshake: the write is in the m00 registers, and
            // m00_write_can_post holds the next one back until AXI has
            // taken it. The bus master samples DTACK every 40 ns (A4000),
            // and waiting for the handshake cost a whole step. The safe
            // path waits for it.
            if (!z3_write_fast)
              zorro_state <= WAIT_WRITE_DMA_Z3_FINALIZE;
            else
`ifdef ZORRO_BUS_PROBE
            // experiment: DTACK later by bp_delay clocks
            if (bp_delay != 0) begin
              bp_delay_count <= 0;
              zorro_state <= Z3_WRITE_DELAY;
            end else
`endif
            begin
              dtack <= 1;
              zorro_state <= Z3_ENDCYCLE;
            end
          end
        end

        WAIT_WRITE_DMA_Z3_FINALIZE: begin
          if (!m00_axi_aresetn)
            zorro_state <= WAIT_WRITE_DMA_Z3;
          else if (m00_write_transfer_done) begin
            dtack <= 1;
            zorro_state <= Z3_ENDCYCLE;
          end
        end

`ifdef ZORRO_BUS_PROBE
        Z3_WRITE_DELAY: begin
          bp_delay_count <= bp_delay_count + 1'b1;
          if (bp_delay_count + 1'b1 == bp_delay) begin
            dtack <= 1;
            zorro_state <= Z3_ENDCYCLE;
          end
        end
`endif

        // Zorro III read answer, shared by the AXI, receive-window and
        // register reads. data_z3_* drives the data pins directly, so the
        // data is on the pins from the edge that loads it. DTACK must not
        // lead the data: the state that loads data_z3_* goes to this state,
        // which sets DTACK on the next edge, one clock after the data, and
        // Z3_ENDCYCLE holds it for dtack_timeout as before. ARM-answered
        // reads set DTACK in Z3_READ_DELAY2, at least one edge after the load.
        // Autoconfig reads wait two states (Z3_AUTOCONF_READ_DLY, _DLY2).
        Z3_RD_DTACK: begin
          dtack <= 1;
          zorro_state <= Z3_ENDCYCLE;
        end

        Z3_ENDCYCLE: begin
          dtack <= 1;

          // we're timing out or own dtack here. because of a zorro
          // bug / subtlety, dtack can be sampled incorrectly to "hang over"
          // into the next amiga zorro cycle.
          // this is because we have a long rise time on our DTACK
          // output/1k pullup.
          //
          // The time counts from the moment DTACK can be at the pin. A read
          // answered from the read-ahead line has its register set before
          // DOE is up; counted from the register, a master with a late DOE
          // would see a short DTACK or none.
          if (zDOE_sync[1])
            dtack_counter <= dtack_counter + 1'b1;
          if (dtack_counter >= dtack_timeout) begin
            dtack <= 0;
          end

          if (z3_cycle_over) begin
            dtack <= 0;
            slaven <= 0;
            dataout_z3 <= 0;
            zorro_state <= Z3_IDLE;
          end
        end
`endif

        // Register reads drive the data one state before DTACK on Z2
        // (Z2_REGREAD_POST -> Z2_REGREAD_DTACK). On Z3 Z3_REGREAD_POST loads
        // data_z3_* and Z3_RD_DTACK sets DTACK on the next edge, the same
        // order as the other Z3 reads.
        REGREAD: begin
          // TODO split up into z3/z2
`ifdef ZORRO3
          zorro_state <= Z3_REGREAD_POST;
`else
          zorro_state <= Z2_REGREAD_POST;
`endif

          case (regread_addr & SDK_REG_OFFSET_MASK)
            SDK_REG_MAGIC: begin
              rr_data[31:16] <= SDK_REG_MAGIC_VALUE;
              rr_data[15:0]  <= SDK_REG_VERSION;
            end
            SDK_REG_VERSION_OFFS: begin
              rr_data[31:16] <= SDK_REG_VERSION;
              rr_data[15:0]  <= SDK_REG_VERSION;
            end
            SDK_REG_DOORBELL,
            SDK_REG_STATUS: begin
              rr_data[31:16] <= 16'h0000;
              rr_data[15:0]  <= {14'h0000, sdk_irq_ack_pending,
                                  sdk_doorbell_pending};
            end
            SDK_REG_DIAG_WRITE,
            SDK_REG_DIAG_WRITE_LO: begin
              rr_data[31:16] <= sdk_last_regwrite_addr;
              rr_data[15:0]  <= {8'h00, sdk_last_regwrite_strobes,
                                  sdk_irq_ack_pending, sdk_doorbell_pending,
                                  2'b00};
            end
            SDK_REG_DIAG_DATA,
            SDK_REG_DIAG_DATA_LO: begin
              rr_data[31:16] <= sdk_last_regwrite_data;
              rr_data[15:0]  <= {sdk_irq_ack_early_count[7:0],
                                  sdk_doorbell_early_count[7:0]};
            end
            SDK_REG_DIAG_Z3ADDR,
            SDK_REG_DIAG_Z3ADDR_LO: begin
              rr_data <= sdk_last_z3addr;
            end
            SDK_REG_APERTURE_INFO,
            SDK_REG_APERTURE_INFO_LO: begin
              rr_data <= SDK_APERTURE_INFO_VALUE;
            end
`ifdef ZORRO_BUS_PROBE
            BUS_PROBE_CAPABILITY: rr_data <= BUS_PROBE_CAPABILITY_VALUE;
            BUS_PROBE_CONTROL:    rr_data <= {15'h0000, bp_wiping, bp_control};
            BUS_PROBE_CYCLES:     rr_data <= {7'h00, bp_cycles};
            BUS_PROBE_GAPS:       rr_data <= {7'h00, bp_gaps};
            BUS_PROBE_SUM_STROBE: rr_data <= bp_sum_strobe;
            BUS_PROBE_SUM_DTACK:  rr_data <= bp_sum_dtack;
            BUS_PROBE_SUM_LOW:    rr_data <= bp_sum_low;
            BUS_PROBE_SUM_GAP:    rr_data <= bp_sum_gap;
            BUS_PROBE_MIN:        rr_data <= {bp_min_strobe, bp_min_dtack, bp_min_low, bp_min_gap};
            BUS_PROBE_MAX:        rr_data <= {bp_max_strobe, bp_max_dtack, bp_max_low, bp_max_gap};
`endif
            VCAP_LIVE_CAPABILITY,
            VCAP_LIVE_CAPABILITY_LO: begin
              rr_data <= VCAP_LIVE_CAPABILITY_VALUE;
            end
            VCAP_LIVE_STATUS,
            VCAP_LIVE_STATUS_LO: begin
              rr_data <= {videocap_control_request_sequence,
                          videocap_control_applied_sequence,
                          vcap_detected_standard != 2'd0,
                          vcap_detected_standard == 2'd2,
                          videocap_control_last_commit_rejected,
                          11'b00000000000,
                          videocap_control_applied_valid,
                          videocap_control_busy};
            end
            VCAP_LIVE_APPLIED_RAW,
            VCAP_LIVE_APPLIED_RAW_LO: begin
              rr_data <= videocap_control_applied_raw;
            end
            VCAP_LIVE_EFFECTIVE_CROP,
            VCAP_LIVE_EFFECTIVE_CROP_LO: begin
              /* Capture-domain resolved pair, not the commit-time
               * 15 kHz default. The handshake word is coherent. */
              rr_data <= vcap_live_effective_crop;
            end
            VCAP_PROBE_META,
            VCAP_PROBE_META_LO: begin
              rr_data[31:16] <= 16'h5650;
              rr_data[15:0] <= {vcap_probe_valid,
                                vcap_probe_burst_active,
                                vcap_sampler_probe_valid_axi,
                                vcap_sampler_probe_arm_seen_axi ==
                                    vcap_probe_arm_toggle,
                                4'h0, 8'h02};
            end
            VCAP_PROBE_TARGET,
            VCAP_PROBE_TARGET_LO: begin
              rr_data <= {6'h00, vcap_probe_line,
                          4'h0, vcap_probe_dest_x};
            end
            VCAP_PROBE_AWADDR,
            VCAP_PROBE_AWADDR_LO: begin
              rr_data <= vcap_probe_awaddr;
            end
            VCAP_PROBE_CONTROL,
            VCAP_PROBE_CONTROL_LO: begin
              rr_data <= {28'h0000000, vcap_sampler_probe_valid_axi,
                          vcap_sampler_probe_arm_seen_axi,
                          vcap_probe_arm_seen, vcap_probe_arm_toggle};
            end
            VCAP_PROBE_SAMPLER_TARGET,
            VCAP_PROBE_SAMPLER_TARGET_LO: begin
              rr_data <= {6'h00, vcap_sampler_probe_line,
                          4'h0, vcap_sampler_probe_source_x};
            end
            VCAP_PROBE_SAMPLER_CONTEXT,
            VCAP_PROBE_SAMPLER_CONTEXT_LO: begin
              rr_data <= vcap_sampler_probe_context;
            end
            VCAP_PROBE_SAMPLER_CONFIG,
            VCAP_PROBE_SAMPLER_CONFIG_LO: begin
              rr_data <= vcap_sampler_probe_config;
            end
            VCAP_PHASE_CAPABILITY,
            VCAP_PHASE_CAPABILITY_LO: begin
              rr_data <= VCAP_PHASE_CAPABILITY_VALUE;
            end
            VCAP_CLOCK_STATUS, (VCAP_CLOCK_STATUS + 2):
              rr_data <= {27'b0, (VCAP_C28_ENABLE != 0), vcap_clock_phase_fault,
                          vcap_clock_ready, vcap_clock_locked, vcap_clock_frequency_valid};
            VCAP_CLOCK_COUNTS, (VCAP_CLOCK_COUNTS + 2):
              rr_data <= {vcap_e7m_count, vcap_c28_count};
            VCAP_CAL_STATUS, (VCAP_CAL_STATUS + 2): rr_data <= vcap_cal_status;
            VCAP_CAL_DATA, (VCAP_CAL_DATA + 2): rr_data <= vcap_cal_data;
            VCAP_CAL_GEOMETRY, (VCAP_CAL_GEOMETRY + 2): rr_data <= vcap_cal_geometry;
            VCAP_CAL_META_CAPABILITY,
            (VCAP_CAL_META_CAPABILITY + 2): begin
              rr_data <= VCAP_CAL_META_CAPABILITY_VALUE;
            end
            VCAP_CAL_META_DATA,
            (VCAP_CAL_META_DATA + 2): rr_data <= vcap_cal_metadata_data;
            VCAP_PHASE_STATUS,
            VCAP_PHASE_STATUS_LO: begin
`ifdef VCAP_C28
              rr_data <= {16'b0, vcap_clock_ready, vcap_phase_error,
                          vcap_phase_done, vcap_phase_busy, vcap_phase_applied};
`else
              rr_data <= {19'b0, vcap_phase_error, vcap_phase_done,
                          vcap_phase_busy, vcap_phase_applied[9:0]};
`endif
            end
            VCAP_DIAG_CAPABILITY,
            VCAP_DIAG_CAPABILITY_LO: begin
              // "VD", ABI version 1, sixteen total 32-bit words.
              rr_data <= 32'h56440110;
            end
            VCAP_DIAG_BUILD_ID,
            VCAP_DIAG_BUILD_ID_LO: begin
              rr_data <= `VCAP_DIAG_BUILD_ID;
            end
            VCAP_DIAG_VARIANT_ID,
            VCAP_DIAG_VARIANT_ID_LO: begin
              rr_data <= VCAP_DIAG_VARIANT_VALUE;
            end
            VCAP_DIAG_STATUS,
            VCAP_DIAG_STATUS_LO: begin
              rr_data <= {
                  vcap_sampler_diag_valid_axi,
                  vcap_sampler_probe_arm_seen_axi == vcap_probe_arm_toggle,
                  vcap_sampler_diag_data[335],
                  vcap_sampler_diag_data[333],
                  vcap_sampler_diag_data[332],
                  vcap_sampler_diag_data[331],
                  vcap_sampler_diag_data[328],
                  vcap_sampler_diag_data[327],
                  8'h00, vcap_sampler_diag_data[351:336]
              };
            end
            VCAP_PRE_CROP_PROBE_META,
            VCAP_PRE_CROP_PROBE_META_LO: begin
              rr_data[31:16] <= 16'h5652;
              rr_data[15:0] <= {vcap_sampler_probe_precrop_valid_axi,
                                vcap_sampler_probe_arm_seen_axi ==
                                    vcap_probe_arm_toggle,
                                6'h00, 8'h01};
            end
            VCAP_PRE_CROP_PROBE_TARGET,
            VCAP_PRE_CROP_PROBE_TARGET_LO: begin
              rr_data <= {6'h00, vcap_sampler_probe_line,
                          5'h00, vcap_sampler_probe_precrop_context[10:0]};
            end
            VCAP_PRE_CROP_PROBE_CONTEXT,
            VCAP_PRE_CROP_PROBE_CONTEXT_LO: begin
              rr_data <= vcap_sampler_probe_precrop_context;
            end
            VCAP_PRE_CROP_PROBE_CONFIG,
            VCAP_PRE_CROP_PROBE_CONFIG_LO: begin
              rr_data <= vcap_sampler_probe_config;
            end
            default: begin
`ifdef ZORRO_BUS_PROBE
              if ((regread_addr & SDK_REG_OFFSET_MASK) >= BUS_PROBE_HIST_BASE &&
                  (regread_addr & SDK_REG_OFFSET_MASK) <
                      BUS_PROBE_HIST_BASE + 16'h0400) begin
                // read two states ago, at z3addr_regpart
                rr_data <= bp_hist_q;
              end else
`endif
              if ((regread_addr & SDK_REG_OFFSET_MASK) >=
                      VCAP_PROBE_DATA_BASE &&
                  (regread_addr & SDK_REG_OFFSET_MASK) <
                      VCAP_PROBE_DATA_BASE + 16'h0040) begin
                rr_data <= vcap_probe_data[
                    ((regread_addr & SDK_REG_OFFSET_MASK) -
                     VCAP_PROBE_DATA_BASE) >> 2];
              end else if ((regread_addr & SDK_REG_OFFSET_MASK) >=
                      VCAP_PROBE_SAMPLER_DATA_BASE &&
                  (regread_addr & SDK_REG_OFFSET_MASK) <
                      VCAP_PROBE_SAMPLER_DATA_BASE + 16'h0040) begin
                rr_data <= vcap_sampler_probe_word(
                    ((regread_addr & SDK_REG_OFFSET_MASK) -
                     VCAP_PROBE_SAMPLER_DATA_BASE) >> 2);
              end else if ((regread_addr & SDK_REG_OFFSET_MASK) >=
                      VCAP_PROBE_OWNER_BASE &&
                  (regread_addr & SDK_REG_OFFSET_MASK) <
                      VCAP_PROBE_OWNER_BASE + 16'h0040) begin
                rr_data <= vcap_probe_owner[
                    ((regread_addr & SDK_REG_OFFSET_MASK) -
                     VCAP_PROBE_OWNER_BASE) >> 2];
              end else if ((regread_addr & SDK_REG_OFFSET_MASK) >=
                      VCAP_DIAG_DATA_BASE &&
                  (regread_addr & SDK_REG_OFFSET_MASK) <
                      VCAP_DIAG_DATA_BASE + 16'h0030) begin
                rr_data <= vcap_diag_word(
                    ((regread_addr & SDK_REG_OFFSET_MASK) -
                     VCAP_DIAG_DATA_BASE) >> 2);
              end else if ((regread_addr & SDK_REG_OFFSET_MASK) >=
                      VCAP_PRE_CROP_PROBE_DATA_BASE &&
                  (regread_addr & SDK_REG_OFFSET_MASK) <
                      VCAP_PRE_CROP_PROBE_DATA_BASE + 16'h0100) begin
                rr_data <= vcap_sampler_probe_precrop_rdata;
              end else if ((regread_addr & SDK_REG_OFFSET_MASK) >=
                      VCAP_LIVE_CAPABILITY &&
                  (regread_addr & SDK_REG_OFFSET_MASK) <=
                      VCAP_LIVE_COMMIT) begin
                // Defined live-control write registers are read-as-zero;
                // never alias their low byte into the legacy register map.
                rr_data <= 32'h00000000;
              end else case (regread_addr&'hff)
                /*'h00: begin
                 rr_data <= video_control_data;
                end
                 'h04: begin
                 rr_data <= video_control_op;
                end*/
                'h00: begin
                  rr_data <= video_control_vblank << 16;
                end
                'h30: begin
                  rr_data <= debug_counter << 16;
                end
                /* Z3 presents the 0x4E halfword inside the 0x4C longword
                 * (z3addr2 forces 2'b00; ds1/low16 is address|2).  The
                 * high half stays the Z2 0x4C read (REVISION); do not
                 * alias VBLANK_STATUS to the line count. */
                'h4c: begin
                  rr_data[31:16] <= REVISION;
                  rr_data[15:0]  <= {6'h0, vcap_live_line_count};
                end
                'h4e: begin
                  rr_data[31:16] <= {6'h0, vcap_live_line_count};
                  rr_data[15:0]  <= {6'h0, vcap_live_line_count};
                end
                default: begin
                  rr_data[31:16] <= REVISION;
                  rr_data[15:0]  <= REVISION;
                end
              endcase
            end
          endcase
        end

        REGWRITE: begin
`ifdef ZORRO3
          zorro_state <= Z3_ENDCYCLE;
`else
          dtack <= 1;
          zorro_state <= Z2_ENDCYCLE;
`endif

          case (regwrite_addr & SDK_REG_OFFSET_MASK)
            SDK_REG_DOORBELL,
            SDK_REG_DOORBELL_Z3_LO: sdk_doorbell_pending <= 1;
            SDK_REG_IRQ_ACK,
            SDK_REG_IRQ_ACK_Z3_LO: sdk_irq_ack_pending <= 1;
            SDK_REG_APERTURE_INFO,
            SDK_REG_APERTURE_INFO_LO:
              if (SDK_APERTURE_INFO_VALUE != 0 &&
                  regdata_in == SDK_APERTURE_ACK_TOKEN)
                sdk_aperture_layout_ack <= 1;
            VCAP_LIVE_STAGED_RAW_HI:
              videocap_control_staged_raw[31:16] <= regdata_in;
            VCAP_LIVE_STAGED_RAW_LO:
              videocap_control_staged_raw[15:0] <= regdata_in;
            VCAP_CAL_ARM:
              if (regdata_in == 16'hca1c) vcap_cal_arm <= ~vcap_cal_arm;
            VCAP_CAL_ADDRESS: vcap_cal_address <= regdata_in[9:0];
            VCAP_CAL_META_ADDRESS:
              vcap_cal_metadata_address <= regdata_in[3:0];
            VCAP_PHASE_TARGET_HI:
              vcap_phase_staged[31:16] <= regdata_in;
            VCAP_PHASE_TARGET_LO:
              vcap_phase_staged[15:0] <= regdata_in;
            VCAP_PHASE_COMMIT,
            VCAP_PHASE_COMMIT_LO:
              if (regdata_in == VCAP_PHASE_COMMIT_TOKEN)
                vcap_phase_commit_toggle <= ~vcap_phase_commit_toggle;
            VCAP_LIVE_COMMIT: begin
              videocap_control_live_event <= 1'b1;
              videocap_control_live_token_valid <=
                  (regdata_in == VCAP_LIVE_COMMIT_TOKEN);
            end
            VCAP_PROBE_CONTROL,
            VCAP_PROBE_CONTROL_LO:
              vcap_probe_arm_toggle <= ~vcap_probe_arm_toggle;
`ifdef ZORRO_BUS_PROBE
            BUS_PROBE_CONTROL: begin
              bp_control <= {regdata_in[15:2], 1'b0, regdata_in[0]};
              if (regdata_in[1])
                bp_clear <= 1;
            end
`endif
            default: begin
              // Wrong-direction or reserved live-control accesses are no-ops
              // and must not fall through to the legacy low-byte aliases.
              if ((regwrite_addr & SDK_REG_OFFSET_MASK) <
                      VCAP_LIVE_CAPABILITY ||
                  (regwrite_addr & SDK_REG_OFFSET_MASK) >
                      VCAP_LIVE_COMMIT) case (regwrite_addr&'hff)
                'h00: video_control_data_zorro[31:16] <= regdata_in[15:0];
                'h02: video_control_data_zorro[15:0]  <= regdata_in[15:0];
                'h04: begin
                  video_control_op_zorro[7:0] <= regdata_in[7:0];
                  if (regdata_in[7:0] == 8'd16) begin
                    videocap_control_zorro_raw <= video_control_data_zorro;
                    videocap_control_zorro_event <= 1'b1;
                  end
                end
                'h06: videocap_mode_in <= regdata_in[0];
                'h08: scanline_intensity  <= regdata_in[7:0];
                'h0A: scanline_intensity2 <= regdata_in[7:0];
                'h0C: scanline_width      <= regdata_in[1:0];
                'h0E: scanline_parity     <= regdata_in[0];
                //'h08: E7M_RESET <= regdata_in[0];
                //'h0a: E7M_PWRDWN <= regdata_in[0];
                // h10/h12 are REG_ZZ_X1/Y1, not videocap-address controls.
                // Capture backing is ARM-only MNTVF_OP_VIDEOCAP_ADDRESS.
                'h14: videocap_pitch <= regdata_in[15:0];
                'h20: if (regdata_in[5:0]>0) dtack_timeout <= regdata_in[5:0];
                //'h24: dataout_time[7:0]     <= regdata_in[7:0];
                //'h30: debug_counter <= debug_counter + 1;
                'h34: debug_counter <= 0;
              endcase
            end
          endcase

          sdk_last_regwrite_addr <= regwrite_addr;
          sdk_last_regwrite_data <= regdata_in;
          sdk_last_regwrite_strobes <= {z3_ds3, z3_ds2, z3_ds1, z3_ds0};
        end
      endcase

`ifdef ZORRO3
    // no DTACK for a cycle that is over, whatever state answers it
    if (z3_cycle_over)
      dtack <= 0;
`ifdef ZORRO_BUS_PROBE
    // the strobe-gated DTACK ends with the registered one
    if (z3_cycle_over ||
        (zorro_state == Z3_ENDCYCLE && dtack_counter >= dtack_timeout))
      bp_gate_armed <= 0;
`endif
`endif

    /* Resets have the last word.  They are applied again here, after the
     * case, so that no state's assignment in the same cycle -- a transition
     * out of RESET, or RESET marking a pending read rd_discard -- can undo
     * them: a Zorro reset holds the machine in RESET for as long as it is
     * asserted, and the fabric reset leaves the read port idle with nothing
     * marked for discard. */
    if (z_reset)
      zorro_state <= RESET;
`ifdef ZORRO_BUS_PROBE
    if (z_reset) begin
      bp_control <= 0;
      bp_gate_armed <= 0;
    end
`endif
    if (!m00_axi_aresetn) begin
      // Safe cycles still wait in FINALIZE and retry the post themselves.
      if ((m00_axi_awvalid_z3 || m00_axi_wvalid_z3) &&
          zorro_state != WAIT_WRITE_DMA_Z3_FINALIZE &&
          zorro_state != WAIT_WRITE_DMA_Z2_FINALIZE)
        m00_write_lost <= 1;
    end else if (m00_write_lost) begin
      m00_axi_awvalid_z3 <= 1;
      m00_axi_wvalid_z3  <= 1;
      m00_write_lost <= 0;
    end
    if (!m00_axi_aresetn) begin
      m00_axi_awvalid_z3 <= 0;
      m00_axi_wvalid_z3  <= 0;
      m00_axi_arvalid <= 0;
      rd_out     <= 0;
      rd_fill    <= 0;
      rd_discard <= 0;
      rxpf_valid <= 0;
    end


    // ARM video control
    if (axi_reg2[31]==1'b1) begin
      video_control_data_axi <= axi_reg3[31:0];
      video_control_op_axi   <= axi_reg2[7:0];
      video_control_axi <= 1;
    end else
      video_control_axi <= 0;

    // IRQ line to amiga
    if (axi_reg5[1] == 1) begin
      zorro_interrupt_pulse <= axi_reg5[0];
      //if (zorro_interrupt_req == 0 && axi_reg5[0] == 1) begin
        // start IRQ pulse only once on rising edge of zorro_interrupt_req (axi_reg5[0])
      //  zorro_interrupt_pulse <= zorro_interrupt_len;
      //end
      //zorro_interrupt_req <= axi_reg5[0];
      
      //if (zorro_interrupt_pulse == 'hff && axi_reg5[0] == 0)
      //  zorro_interrupt_pulse <= 0;
    end
    
    //if (zorro_interrupt_pulse > 0 && zorro_interrupt_pulse < 'hff)
    //  zorro_interrupt_pulse <= zorro_interrupt_pulse - 1'b1;
    
    if (axi_reg5[3] == 1)
      zz9000ax_reset_out <= axi_reg5[2];

    // read / write request acknowledged by ARM
    zorro_ram_read_flag  <= axi_reg0[30];
    zorro_ram_write_flag <= axi_reg0[31];

    axi_reg0 <= slv_reg0;
    axi_reg1 <= slv_reg1;
    axi_reg2 <= slv_reg2; // ARM video control
    axi_reg3 <= slv_reg3; // ARM video control
    eth_rx_frame_select <= slv_reg4;
    axi_reg5 <= slv_reg5[3:0]; // Amiga IRQ (bits 3:0 only are consumed)
    fastram_ready <= slv_reg6[0]; // issue #25: gate Z3 fast-RAM PIC on firmware readiness
    z3_write_fast_req <= slv_reg6[1]; // Zorro III memory write path, 1 = fast
    z3_write_early <= slv_reg6[2];    // ... and the early path for card memory
    z3_read_ahead <= slv_reg6[3];     // read-ahead line for card memory

    if (video_control_axi) begin
      video_control_data <= video_control_data_axi;
      video_control_op   <= video_control_op_axi;
    end else begin
      video_control_data <= video_control_data_zorro;
      video_control_op   <= video_control_op_zorro;
    end

    video_control_data_out <= video_control_data;
    video_control_op_out   <= video_control_op;
    video_control_vblank   <= video_control_vblank_in[0];
    video_control_hblank   <= video_control_vblank_in[1];
    video_control_interlace_out <= video_control_interlace;
    scanline_intensity_out  <= scanline_intensity;
    scanline_intensity2_out <= scanline_intensity2;
    scanline_width_out      <= scanline_width;
    scanline_parity_out     <= scanline_parity;

    // OP_DIMENSIONS establishes the writeback pitch. For a larger output
    // canvas its first atomic viewport commit publishes the content width;
    // later commits resize only the displayed viewport. Those dimensions
    // can be narrower than the framebuffer row (doubled scan is 640 pixels
    // displayed in a 1280-word scanout), so they must not change DDR pitch.
    if (!S_AXI_ARESETN || z_reset) begin
      videocap_pitch_viewport_pending <= 0;
    end else if (video_control_op == 2) begin
      videocap_pitch_viewport_pending <= video_control_data[15];
      if (!video_control_data[15])
        videocap_pitch <= video_control_data[11:0];
    end else if (video_control_op == 29 && videocap_pitch_viewport_pending) begin
      videocap_pitch <= video_control_data[11:0];
      videocap_pitch_viewport_pending <= 0;
    end

    // snoop scanline settings sent over the video-control op path
    // (MNTVF_OP_SCANLINES). the video formatter ignores this op; it
    // exists so the ARM can apply ZZ9000.CFG scanline options at cold
    // boot. the Zorro-side registers at 'h08-'h0E keep working and
    // simply overwrite these values (last write wins).
    if (video_control_op == 20) begin
      // OP_SCANLINES = 20
      scanline_width  <= video_control_data[1:0];
      scanline_parity <= video_control_data[2];
    end

    // Operation 16 is captured only by the ARM-strobe and Zorro-write event
    // paths above.  The persistent output register remains available to the
    // formatter, which intentionally ignores this operation.

    out_reg0 <= ZORRO3 ? last_z3addr : last_addr;
    // REG1 is the ARM-visible Zorro RAM-write payload for every request.
    // Never multiplex telemetry here: MODE, PAN and FWUP selectors share it.
    out_reg1 <= zorro_ram_write_data;
    // REG2 writes remain the formatter strobe; reads expose capture geometry.
    // [31:21] is the 11'h265 marker, [20:10] words, [9:0] published rows.
    out_reg2 <= {11'h265, vcap_captured_words[10:0],
                 vcap_written_field_rows[9:0]};
    // Status: [24] interlace, [23] videocap, [22] NTSC, [21] vblank,
    // [20] hblank, [19] SDK doorbell, [18] SDK IRQ ack, [17] SuperHires,
    // [16] full-rate capture, [15] viewport, [14] native source sync,
    // [13] diagnostic REG4/REG5 snapshot available,
    // [12] doubled-scan source (31 kHz, one pixel a clock),
    // [11] short-line source (24 or 31 kHz), [10] the woven frame is
    // taller than 512 rows; [9:8] woven row-count class for the scanout
    // factor (0 = 15 kHz; 1 = 256/200-visible shapes; 2 = 400..589;
    // 3 = 590+, shown x1 and clipped to 512 rows).
    out_reg3 <= {zorro_ram_write_request, zorro_ram_read_request, zorro_ram_write_bytes, ZORRO3,
                video_control_interlace, videocap_mode, vcap_live_frame_class[0], video_control_vblank, video_control_hblank,
                sdk_doorbell_pending, sdk_irq_ack_pending, vcap_shres,
                (`VCAP_FULLRATE_INT != 0), 1'b1,
                (`VCAP_FULLRATE_INT != 0), 1'b1,
                vcap_live_frame_class[3:1], vcap_rows_class, zorro_state};
  end

  assign slv_reg_rden = axi_arready & S_AXI_ARVALID & ~axi_rvalid;
  always @(*)
    begin
      // Address decoding for reading registers
      case ( axi_araddr[ADDR_LSB+OPT_MEM_ADDR_BITS:ADDR_LSB] )
        3'h0   : reg_data_out <= out_reg0;
        3'h1   : reg_data_out <= out_reg1;
        3'h2   : reg_data_out <= out_reg2;
        3'h3   : reg_data_out <= out_reg3;
        3'h4   : reg_data_out <= source_sync_diagnostic[31:0];
        3'h5   : reg_data_out <= source_sync_read_snapshot[63:32];
        // Slot 6 is PS-written for the Z3 fast-RAM ready gate, but had no
        // readable value. Reuse its read direction for the host layout ack.
        3'h6   : reg_data_out <= sdk_aperture_layout_ack ?
                    32'ha5020001 : 32'h00000000;
        // Preserve the Z2 aperture byte count in the low bits. On matched Z3
        // Fast-RAM images bit 31 advertises the relocated 0x2fe00000 landing
        // zone; older bitstreams read zero and firmware must fail closed.
        3'h7   : reg_data_out <= SDK_APERTURE_SIZE_VALUE |
                    MNTZORRO_CAPABILITY_VALUE;
        default : reg_data_out <= 'h0;
      endcase
    end

endmodule
