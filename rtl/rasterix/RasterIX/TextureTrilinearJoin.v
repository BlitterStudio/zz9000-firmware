// ZZ9000: joins the two filtered texels of a trilinear sample.
//
// The texture mapping unit samples a trilinear fragment twice, level L and
// level L + 1, as two consecutive tokens.  s_kind tells them apart:
//   2'b00  single: the texel is the fragment's texel
//   2'b01  first:  the texel of level L, kept here, no output
//   2'b10  second: the texel of level L + 1; the output is the first texel
//                  mixed with it, first + (second - first) * s_fraction / 256,
//                  per channel and rounded half up
// A first token and its second token are consecutive.  The module carries no
// user data: the texture mapping unit delays it beside this stage, in a shift
// register, which costs less than a register stage as wide as the fragment.
//
// Pipelined: yes
// Depth: 1 cycle
module TextureTrilinearJoin
#(
    localparam SUB_PIXEL_WIDTH = 8,
    localparam PIXEL_WIDTH = 4 * SUB_PIXEL_WIDTH
)
(
    input  wire                         aclk,
    input  wire                         resetn,

    output wire                         s_ready,
    input  wire                         s_valid,
    input  wire [ 1 : 0]                s_kind,
    input  wire [ 7 : 0]                s_fraction,
    input  wire [PIXEL_WIDTH - 1 : 0]   s_texel,

    input  wire                         m_ready,
    output reg                          m_valid,
    output reg  [PIXEL_WIDTH - 1 : 0]   m_texel
);
    localparam [1 : 0] KIND_FIRST = 2'b01;
    localparam [1 : 0] KIND_SECOND = 2'b10;

    wire ce;
    assign ce = m_ready;
    assign s_ready = m_ready;

    reg [PIXEL_WIDTH - 1 : 0] firstTexel;

    // (a * 256 + (b - a) * f + 128) / 256 equals a + (b - a) * f / 256 rounded
    // half up, the mix of the CPU renderer for a fraction of f / 256.  The sum
    // cannot leave 0 .. 255 * 256 + 128, so there is nothing to saturate.  A
    // weight of 256 gives b whatever a is, which is how a single token takes
    // the same path.
    function [SUB_PIXEL_WIDTH - 1 : 0] mixChannel;
        input [SUB_PIXEL_WIDTH - 1 : 0] a;
        input [SUB_PIXEL_WIDTH - 1 : 0] b;
        input [ 8 : 0]                  f;
        reg signed [17 : 0] sum;
        begin
            sum = ($signed({ 1'b0, b }) - $signed({ 1'b0, a })) * $signed({ 1'b0, f });
            sum = sum + $signed({ 1'b0, a, 8'h00 }) + 18'sd128;
            mixChannel = sum[8 +: SUB_PIXEL_WIDTH];
        end
    endfunction

    wire [ 8 : 0] weight = (s_kind == KIND_SECOND) ? { 1'b0, s_fraction } : 9'd256;

    always @(posedge aclk)
    if (!resetn)
    begin
        m_valid <= 1'b0;
    end
    else if (ce)
    begin
        m_valid <= s_valid && (s_kind != KIND_FIRST);
    end

    // Reset, so a single token never mixes with an undefined texel in
    // simulation; its weight of 256 removes the first texel from the result.
    always @(posedge aclk)
    if (!resetn)
    begin
        firstTexel <= { PIXEL_WIDTH { 1'b0 } };
    end
    else if (ce && s_valid && (s_kind == KIND_FIRST))
    begin
        firstTexel <= s_texel;
    end

    always @(posedge aclk)
    if (ce)
    begin
        m_texel <= {
            mixChannel(firstTexel[3 * SUB_PIXEL_WIDTH +: SUB_PIXEL_WIDTH], s_texel[3 * SUB_PIXEL_WIDTH +: SUB_PIXEL_WIDTH], weight),
            mixChannel(firstTexel[2 * SUB_PIXEL_WIDTH +: SUB_PIXEL_WIDTH], s_texel[2 * SUB_PIXEL_WIDTH +: SUB_PIXEL_WIDTH], weight),
            mixChannel(firstTexel[1 * SUB_PIXEL_WIDTH +: SUB_PIXEL_WIDTH], s_texel[1 * SUB_PIXEL_WIDTH +: SUB_PIXEL_WIDTH], weight),
            mixChannel(firstTexel[0 * SUB_PIXEL_WIDTH +: SUB_PIXEL_WIDTH], s_texel[0 * SUB_PIXEL_WIDTH +: SUB_PIXEL_WIDTH], weight)
        };
    end
endmodule
