// SPDX-License-Identifier: GPL-3.0-or-later
// ZZ9000 RasterIX EF integration: masked stencil clears for the byte wide
// stencil framebuffer (see rtl/rasterix/PATCHES.md).
//
// The render core clears the framebuffers with fragments whose stencil strobe
// carries the write mask (one bit per stencil bit). The EF stencil buffer
// stores one byte per pixel and cannot mask single bits, so this module sits
// between the render core and the StreamFramebuffer:
//
//  - A write of a clear fragment with a partial mask reads the stored byte
//    through the framebuffer read channel, replaces the masked bits and writes
//    the result. The clear scan emits unique addresses, so the read of the
//    next pixel does not depend on the write of the previous one.
//  - Every other write is passed on. The per fragment pipeline has already
//    merged its result with the stored value, so any set strobe bit writes the
//    whole byte; a zero strobe (the flush beat of a stream) writes nothing.
//
// The read channel of the render core is passed through unchanged while no
// partial clear fragment is waiting. The two never overlap: the command parser
// executes a clear only when no triangle is in flight.
module StencilClearMerge #(
    // Width of the pixel index
    parameter INDEX_WIDTH = 20,
    // Width of the stencil value of the render core
    parameter STENCIL_WIDTH = 4,
    // Width of the stored stencil pixel
    parameter PIXEL_WIDTH = 8
) (
    input  wire                             aclk,
    input  wire                             resetn,

    /////////////////////////
    // Render core side
    /////////////////////////
    input  wire                             s_arvalid,
    input  wire                             s_arlast,
    output wire                             s_arready,
    input  wire [INDEX_WIDTH - 1 : 0]       s_araddr,

    output wire                             s_rvalid,
    input  wire                             s_rready,
    output wire [PIXEL_WIDTH - 1 : 0]       s_rdata,
    output wire                             s_rlast,

    input  wire                             s_wvalid,
    input  wire                             s_wlast,
    output wire                             s_wready,
    input  wire [STENCIL_WIDTH - 1 : 0]     s_wdata,
    input  wire [STENCIL_WIDTH - 1 : 0]     s_wstrb,
    input  wire [INDEX_WIDTH - 1 : 0]       s_waddr,
    input  wire                             s_wclear,

    /////////////////////////
    // Framebuffer side
    /////////////////////////
    output wire                             m_arvalid,
    output wire                             m_arlast,
    input  wire                             m_arready,
    output wire [INDEX_WIDTH - 1 : 0]       m_araddr,

    input  wire                             m_rvalid,
    output wire                             m_rready,
    input  wire [PIXEL_WIDTH - 1 : 0]       m_rdata,
    input  wire                             m_rlast,

    output wire                             m_wvalid,
    output wire                             m_wlast,
    input  wire                             m_wready,
    output wire [PIXEL_WIDTH - 1 : 0]       m_wdata,
    output wire                             m_wstrb,
    output wire [INDEX_WIDTH - 1 : 0]       m_waddr
);
    wire                            partial = s_wvalid && s_wclear && (|s_wstrb) && !(&s_wstrb);
    reg                             readIssued;
    wire                            oldDataValid = readIssued && m_rvalid;
    wire [STENCIL_WIDTH - 1 : 0]    merged = (s_wdata & s_wstrb) | (m_rdata[0 +: STENCIL_WIDTH] & ~s_wstrb);

    // The last token of the read invalidates the beat which the framebuffer
    // reader keeps, so the clear does not leave a stale beat behind.
    assign m_arvalid = partial ? !readIssued : s_arvalid;
    assign m_arlast = partial ? s_wlast : s_arlast;
    assign m_araddr = partial ? s_waddr : s_araddr;
    assign s_arready = !partial && m_arready;

    assign s_rvalid = !partial && m_rvalid;
    assign s_rdata = m_rdata;
    assign s_rlast = m_rlast;
    assign m_rready = partial ? (readIssued && m_wready) : s_rready;

    assign m_wvalid = s_wvalid && (!partial || oldDataValid);
    assign s_wready = m_wready && (!partial || oldDataValid);
    assign m_wlast = s_wlast;
    assign m_waddr = s_waddr;
    assign m_wstrb = partial || (|s_wstrb);
    assign m_wdata = partial
        ? { { (PIXEL_WIDTH - STENCIL_WIDTH) { 1'b0 } }, merged }
        : { { (PIXEL_WIDTH - STENCIL_WIDTH) { 1'b0 } }, s_wdata };

    always @(posedge aclk)
    begin
        if (!resetn)
        begin
            readIssued <= 0;
        end
        else
        begin
            if (partial && m_arvalid && m_arready)
                readIssued <= 1;
            if (partial && s_wready)
                readIssued <= 0;
        end
    end
endmodule
