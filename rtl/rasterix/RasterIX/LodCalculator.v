// RasterIX
// https://github.com/ToNi3141/RasterIX
// Copyright (c) 2023 ToNi3141

// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, either version 3 of the License, or
// (at your option) any later version.

// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.

// You should have received a copy of the GNU General Public License
// along with this program.  If not, see <https://www.gnu.org/licenses/>.

// Calculates the lod level of a texel. It expects on additional texel
// which is incremented by x and y in screenspace
//
//  -------------------------
// | this pixel |            | Pixel used for the rendeing
//  -------------------------
// |            | this pixel | Pixel only used for mipmap calculation
//  -------------------------
//
// Pipelined: yes
// Depth: 4 cycles
module LodCalculator
#(
    parameter USER_WIDTH = 1
)
(
    input  wire                         aclk,
    input  wire                         resetn,

    input  wire                         confEnable,

    // ZZ9000: level clamps and LOD bias.  The bias b scales the texel step by
    // 2^b = 2^confBiasExponent * confBiasMantissa / 128 before the level is
    // chosen; the level is then clamped to [confMinLevel, confMaxLevel].
    // Without mipmapping (confEnable clear) the level is confMinLevel.
    // Mantissa 128, exponent 0, levels 0 and 15 give the original selection.
    input  wire [ 3 : 0]                confMinLevel,
    input  wire [ 3 : 0]                confMaxLevel,
    input  wire [ 7 : 0]                confBiasMantissa,
    input  wire signed [ 5 : 0]         confBiasExponent,

    // ZZ9000: trilinear mode.  The level is floor(log2(step * 2^b)) with the
    // fraction of that logarithm in m_lodFraction; m_lodTwoLevels is set when
    // the fraction is not zero and a second level (m_lod + 1) must be mixed
    // in with weight m_lodFraction / 256.  Clear, the outputs are the rounded
    // selection described below, with fraction 0 and one level.
    input  wire                         confTrilinear,

    output wire                         s_ready,
    input  wire                         s_valid,
    input  wire [USER_WIDTH - 1 : 0]    s_user,
    input  wire [ 3 : 0]                s_textureSizeWidth, 
    input  wire [ 3 : 0]                s_textureSizeHeight,
    input  wire [31 : 0]                s_texelS, // S16.15
    input  wire [31 : 0]                s_texelT, // S16.15
    input  wire [31 : 0]                s_texelSxy, // S16.15
    input  wire [31 : 0]                s_texelTxy, // S16.15

    input  wire                         m_ready,
    output reg                          m_valid,
    output reg  [USER_WIDTH - 1 : 0]    m_user,
    output reg  [ 3 : 0]                m_lod,
    output reg  [ 7 : 0]                m_lodFraction,
    output reg                          m_lodTwoLevels,
    // ZZ9000: while m_ready is low, a pulse here steps m_lod to the next level
    // and leaves every other output as it is.  The texture mapping unit uses
    // it to present a two-level fragment's second level from the same
    // register, so no adder sits between this module and the sampler.
    input  wire                         s_lodAdvance
);
    wire ce;
    assign ce = m_ready;
    assign s_ready = m_ready;

    wire [31 : 0] diffS = s_texelS - s_texelSxy;
    wire [31 : 0] diffT = s_texelT - s_texelTxy;
    wire [14 : 0] diffUnsignedS = diffS[31] ? ~diffS[0 +: 15] + 1 : diffS[0 +: 15];
    wire [14 : 0] diffUnsignedT = diffT[31] ? ~diffT[0 +: 15] + 1 : diffT[0 +: 15];
    // ZZ9000: the level is log2 of the texel step rounded at 1.5 * 2^k, near
    // OpenGL's sqrt(2) * 2^k.  Upstream took whole texels and picked level 1
    // for any step of one texel, so a texture drawn 1:1 (2D text, HUD) was
    // sampled from its half-size level.  The step keeps every bit of the
    // coordinate difference (units of 2^-15 texel): the unbiased level only
    // looks at half texels, but a positive bias scales steps far below a
    // texel up to whole levels.  Four register stages (step; biased step;
    // leading one; level) keep the multiply, the priority encoder and the level
    // arithmetic off the 100 MHz critical path; every output travels with its
    // user data.
    wire [22 : 0] diffU = { 8'h0, diffUnsignedS } << s_textureSizeWidth;
    wire [22 : 0] diffV = { 8'h0, diffUnsignedT } << s_textureSizeHeight;

    // The valid bits reset: the texture mapping unit holds this module while a
    // two-level fragment is presented a second time, and a valid bit left
    // undefined at start would hold it for good in simulation.
    reg                         step0_valid;
    reg                         step1_valid;
    reg                         step2_valid;

    always @(posedge aclk)
    if (!resetn)
    begin
        step0_valid <= 1'b0;
        step1_valid <= 1'b0;
        step2_valid <= 1'b0;
        m_valid <= 1'b0;
    end
    else if (ce)
    begin
        step0_valid <= s_valid;
        step1_valid <= step0_valid;
        step2_valid <= step1_valid;
        m_valid <= step2_valid;
    end

    reg [22 : 0]                step0_diffU;
    reg [22 : 0]                step0_diffV;
    reg                         step0_enable;
    reg [USER_WIDTH - 1 : 0]    step0_user;

    always @(posedge aclk)
    if (ce) begin
        step0_diffU <= diffU;
        step0_diffV <= diffV;
        step0_enable <= confEnable;
        step0_user <= s_user;
    end

    // Step in units of 2^-22 texel when the mantissa is 128 (no fractional
    // bias).
    wire [22 : 0] diffMax = (step0_diffU > step0_diffV) ? step0_diffU : step0_diffV;
    reg  [30 : 0]               step1_scaled;
    reg                         step1_enable;
    reg [USER_WIDTH - 1 : 0]    step1_user;

    always @(posedge aclk)
    if (ce) begin
        step1_scaled <= diffMax * confBiasMantissa;
        step1_enable <= step0_enable;
        step1_user <= step0_user;
    end

    // Leading one p of X and the seven bits below it.  Both selections need
    // only these: the rounded selection takes floor(log2(X / 3)) = p - 2 +
    // X[p - 1] (X >= 3 * 2^(p - 1) exactly when bit p - 1 is set), the
    // trilinear one the fraction of log2(X) from the seven bits.
    reg [ 4 : 0]                step2_lead;
    reg [ 6 : 0]                step2_mantissa;
    reg                         step2_zero;
    reg                         step2_enable;
    reg [USER_WIDTH - 1 : 0]    step2_user;

    always @(posedge aclk)
    if (ce) begin : Leading
        integer i;
        reg [37 : 0] shifted;
        step2_lead <= 5'd0;
        step2_mantissa <= 7'd0;
        for (i = 0; i < 31; i = i + 1)
        begin
            if (step1_scaled[i])
            begin
                shifted = { step1_scaled, 7'h0 } >> i;
                step2_lead <= i;
                step2_mantissa <= shifted[6 : 0];
            end
        end
        step2_zero <= step1_scaled == 0;
        step2_enable <= step1_enable;
        step2_user <= step1_user;
    end

    // 256 * log2(1 + (j + 0.5) / 128) rounded, for the mantissa j: the
    // fraction of log2 X in 1/256, taken at the centre of the mantissa bin.
    // The first bin is 0 and the last is 0 with a carry into the level, so a
    // step within 1/128 of a power of two is that power of two: a texture
    // drawn at a whole mip ratio takes one level, not two.
    function [7 : 0] lodFractionRom;
        input [6 : 0] mantissa;
        begin
            case (mantissa)
                7'd0: lodFractionRom = 8'd0;
                7'd1: lodFractionRom = 8'd4;
                7'd2: lodFractionRom = 8'd7;
                7'd3: lodFractionRom = 8'd10;
                7'd4: lodFractionRom = 8'd13;
                7'd5: lodFractionRom = 8'd16;
                7'd6: lodFractionRom = 8'd18;
                7'd7: lodFractionRom = 8'd21;
                7'd8: lodFractionRom = 8'd24;
                7'd9: lodFractionRom = 8'd26;
                7'd10: lodFractionRom = 8'd29;
                7'd11: lodFractionRom = 8'd32;
                7'd12: lodFractionRom = 8'd34;
                7'd13: lodFractionRom = 8'd37;
                7'd14: lodFractionRom = 8'd40;
                7'd15: lodFractionRom = 8'd42;
                7'd16: lodFractionRom = 8'd45;
                7'd17: lodFractionRom = 8'd47;
                7'd18: lodFractionRom = 8'd50;
                7'd19: lodFractionRom = 8'd52;
                7'd20: lodFractionRom = 8'd55;
                7'd21: lodFractionRom = 8'd57;
                7'd22: lodFractionRom = 8'd60;
                7'd23: lodFractionRom = 8'd62;
                7'd24: lodFractionRom = 8'd65;
                7'd25: lodFractionRom = 8'd67;
                7'd26: lodFractionRom = 8'd69;
                7'd27: lodFractionRom = 8'd72;
                7'd28: lodFractionRom = 8'd74;
                7'd29: lodFractionRom = 8'd77;
                7'd30: lodFractionRom = 8'd79;
                7'd31: lodFractionRom = 8'd81;
                7'd32: lodFractionRom = 8'd84;
                7'd33: lodFractionRom = 8'd86;
                7'd34: lodFractionRom = 8'd88;
                7'd35: lodFractionRom = 8'd90;
                7'd36: lodFractionRom = 8'd93;
                7'd37: lodFractionRom = 8'd95;
                7'd38: lodFractionRom = 8'd97;
                7'd39: lodFractionRom = 8'd99;
                7'd40: lodFractionRom = 8'd102;
                7'd41: lodFractionRom = 8'd104;
                7'd42: lodFractionRom = 8'd106;
                7'd43: lodFractionRom = 8'd108;
                7'd44: lodFractionRom = 8'd110;
                7'd45: lodFractionRom = 8'd112;
                7'd46: lodFractionRom = 8'd114;
                7'd47: lodFractionRom = 8'd117;
                7'd48: lodFractionRom = 8'd119;
                7'd49: lodFractionRom = 8'd121;
                7'd50: lodFractionRom = 8'd123;
                7'd51: lodFractionRom = 8'd125;
                7'd52: lodFractionRom = 8'd127;
                7'd53: lodFractionRom = 8'd129;
                7'd54: lodFractionRom = 8'd131;
                7'd55: lodFractionRom = 8'd133;
                7'd56: lodFractionRom = 8'd135;
                7'd57: lodFractionRom = 8'd137;
                7'd58: lodFractionRom = 8'd139;
                7'd59: lodFractionRom = 8'd141;
                7'd60: lodFractionRom = 8'd143;
                7'd61: lodFractionRom = 8'd145;
                7'd62: lodFractionRom = 8'd147;
                7'd63: lodFractionRom = 8'd149;
                7'd64: lodFractionRom = 8'd151;
                7'd65: lodFractionRom = 8'd153;
                7'd66: lodFractionRom = 8'd155;
                7'd67: lodFractionRom = 8'd156;
                7'd68: lodFractionRom = 8'd158;
                7'd69: lodFractionRom = 8'd160;
                7'd70: lodFractionRom = 8'd162;
                7'd71: lodFractionRom = 8'd164;
                7'd72: lodFractionRom = 8'd166;
                7'd73: lodFractionRom = 8'd168;
                7'd74: lodFractionRom = 8'd169;
                7'd75: lodFractionRom = 8'd171;
                7'd76: lodFractionRom = 8'd173;
                7'd77: lodFractionRom = 8'd175;
                7'd78: lodFractionRom = 8'd177;
                7'd79: lodFractionRom = 8'd178;
                7'd80: lodFractionRom = 8'd180;
                7'd81: lodFractionRom = 8'd182;
                7'd82: lodFractionRom = 8'd184;
                7'd83: lodFractionRom = 8'd185;
                7'd84: lodFractionRom = 8'd187;
                7'd85: lodFractionRom = 8'd189;
                7'd86: lodFractionRom = 8'd191;
                7'd87: lodFractionRom = 8'd192;
                7'd88: lodFractionRom = 8'd194;
                7'd89: lodFractionRom = 8'd196;
                7'd90: lodFractionRom = 8'd198;
                7'd91: lodFractionRom = 8'd199;
                7'd92: lodFractionRom = 8'd201;
                7'd93: lodFractionRom = 8'd203;
                7'd94: lodFractionRom = 8'd204;
                7'd95: lodFractionRom = 8'd206;
                7'd96: lodFractionRom = 8'd208;
                7'd97: lodFractionRom = 8'd209;
                7'd98: lodFractionRom = 8'd211;
                7'd99: lodFractionRom = 8'd212;
                7'd100: lodFractionRom = 8'd214;
                7'd101: lodFractionRom = 8'd216;
                7'd102: lodFractionRom = 8'd217;
                7'd103: lodFractionRom = 8'd219;
                7'd104: lodFractionRom = 8'd220;
                7'd105: lodFractionRom = 8'd222;
                7'd106: lodFractionRom = 8'd224;
                7'd107: lodFractionRom = 8'd225;
                7'd108: lodFractionRom = 8'd227;
                7'd109: lodFractionRom = 8'd228;
                7'd110: lodFractionRom = 8'd230;
                7'd111: lodFractionRom = 8'd231;
                7'd112: lodFractionRom = 8'd233;
                7'd113: lodFractionRom = 8'd234;
                7'd114: lodFractionRom = 8'd236;
                7'd115: lodFractionRom = 8'd238;
                7'd116: lodFractionRom = 8'd239;
                7'd117: lodFractionRom = 8'd241;
                7'd118: lodFractionRom = 8'd242;
                7'd119: lodFractionRom = 8'd244;
                7'd120: lodFractionRom = 8'd245;
                7'd121: lodFractionRom = 8'd247;
                7'd122: lodFractionRom = 8'd248;
                7'd123: lodFractionRom = 8'd249;
                7'd124: lodFractionRom = 8'd251;
                7'd125: lodFractionRom = 8'd252;
                7'd126: lodFractionRom = 8'd254;
                7'd127: lodFractionRom = 8'd0;
            endcase
        end
    endfunction

    // Level = floor(log2 X) + carry + e - 22 for the trilinear selection, with X
    // in 2^-22 texel at mantissa 128 and the carry of the last mantissa bin.
    // The rounded selection is p - 2 + X[p - 1] + e - 20, the same sum with
    // X[p - 1] where the carry is.
    always @(posedge aclk)
    if (ce) begin : Level
        reg signed [ 7 : 0] level;
        reg [ 7 : 0]        fraction;
        reg                 carry;
        carry = confTrilinear ? (step2_mantissa == 7'h7f) : step2_mantissa[6];
        level = $signed({ 3'b000, step2_lead }) + $signed({ 7'b0000000, carry }) + confBiasExponent - 8'sd22;
        fraction = lodFractionRom(step2_mantissa);
        m_lodFraction <= 8'd0;
        m_lodTwoLevels <= 1'b0;
        if (!step2_enable || step2_zero || (level < $signed({ 4'h0, confMinLevel })))
        begin
            m_lod <= confMinLevel;
        end
        else if (level >= $signed({ 4'h0, confMaxLevel }))
        begin
            m_lod <= confMaxLevel;
        end
        else
        begin
            m_lod <= level[3 : 0];
            if (confTrilinear)
            begin
                m_lodFraction <= fraction;
                m_lodTwoLevels <= fraction != 8'd0;
            end
        end
        m_user <= step2_user;
    end
    else if (s_lodAdvance)
    begin
        m_lod <= m_lod + 4'd1;
    end
endmodule