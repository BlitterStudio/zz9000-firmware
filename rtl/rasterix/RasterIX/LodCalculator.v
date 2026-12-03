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
// Depth: 3 cycles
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
    output reg  [ 3 : 0]                m_lod
);
    wire ce;
    assign ce = m_ready;
    assign s_ready = m_ready;

    wire [31 : 0] diffS = s_texelS - s_texelSxy;
    wire [31 : 0] diffT = s_texelT - s_texelTxy;
    wire [14 : 0] diffUnsignedS = diffS[31] ? ~diffS[0 +: 15] + 1 : diffS[0 +: 15];
    wire [14 : 0] diffUnsignedT = diffT[31] ? ~diffT[0 +: 15] + 1 : diffT[0 +: 15];
    // ZZ9000: the texel step is kept to 1/16 texel, and the level is log2 of
    // it rounded at 1.5 * 2^k, near OpenGL's sqrt(2) * 2^k.  Upstream took
    // whole texels and picked level 1 for any step of one texel, so a texture
    // drawn 1:1 (2D text, HUD) was sampled from its half-size level.  The
    // fraction below a half texel does not move the unbiased level (every
    // threshold is a whole number of half texels); it gives a fractional
    // bias steps to act on.  Three register stages (step; biased step; level)
    // keep the multiply and the priority encoder off the 100 MHz critical
    // path; every output travels with its user data.
    wire [11 : 0] diffU = diffUnsignedS[3 +: 12] >> (8 - s_textureSizeWidth);
    wire [11 : 0] diffV = diffUnsignedT[3 +: 12] >> (8 - s_textureSizeHeight);

    reg [11 : 0]                step0_diffU;
    reg [11 : 0]                step0_diffV;
    reg                         step0_enable;
    reg                         step0_valid;
    reg [USER_WIDTH - 1 : 0]    step0_user;

    always @(posedge aclk)
    if (ce) begin
        step0_diffU <= diffU;
        step0_diffV <= diffV;
        step0_enable <= confEnable;
        step0_valid <= s_valid;
        step0_user <= s_user;
    end

    // Step in units of 1/2048 texel when the mantissa is 128 (no fractional
    // bias).
    wire [11 : 0] diffMax = (step0_diffU > step0_diffV) ? step0_diffU : step0_diffV;
    reg  [19 : 0]               step1_scaled;
    reg                         step1_enable;
    reg                         step1_valid;
    reg [USER_WIDTH - 1 : 0]    step1_user;

    always @(posedge aclk)
    if (ce) begin
        step1_scaled <= diffMax * confBiasMantissa;
        step1_enable <= step0_enable;
        step1_valid <= step0_valid;
        step1_user <= step0_user;
    end

    // floor(log2(X / 3)) for X > 0: with p the leading one of X, X >= 3 * 2^(p - 1)
    // exactly when bit p - 1 is set.  Level k >= 1 needs X * 2^e >= 3 * 2^(k + 9),
    // so the level is floor(log2(X / 3)) + e - 9.
    always @(posedge aclk)
    if (ce) begin : Level
        integer i;
        reg signed [ 7 : 0] logStep;
        reg signed [ 7 : 0] level;
        logStep = -8'sd2;
        for (i = 1; i < 20; i = i + 1)
        begin
            if (step1_scaled[i])
            begin
                logStep = i - 2 + step1_scaled[i - 1];
            end
        end
        level = logStep + confBiasExponent - 8'sd9;
        if (!step1_enable || (step1_scaled == 0) || (level < $signed({ 4'h0, confMinLevel })))
        begin
            m_lod <= confMinLevel;
        end
        else if (level > $signed({ 4'h0, confMaxLevel }))
        begin
            m_lod <= confMaxLevel;
        end
        else
        begin
            m_lod <= level[3 : 0];
        end
        m_valid <= step1_valid;
        m_user <= step1_user;
    end
endmodule