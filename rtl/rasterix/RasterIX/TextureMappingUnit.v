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

// This module calculates the fragment color.
// It samples a texel from the texture memory, filters it and 
// executes the texture environment.
// Pipelined: yes
// Depth: 18 cycles, 20 for a fragment sampled from two mip levels
module TextureMappingUnit
#(
    parameter USER_WIDTH  = 1,
    parameter SUB_PIXEL_WIDTH = 8,
    parameter SUB_PIXEL_CALC_PRECISION = SUB_PIXEL_WIDTH,

    parameter ENABLE_LOD_CALC = 1,
    parameter ENABLE_TEXTURE_FILTERING = 1,

    localparam PIXEL_WIDTH = 4 * SUB_PIXEL_WIDTH,
    parameter TEXEL_WIDTH = 16,

    localparam ADDR_WIDTH = 17, // Based on the maximum texture size, of 256x256 (8 bit x 8 bit) + mipmap levels in PIXEL_WIDTH word addresses
    localparam FIFO_DEPTH_LG = 5, // Maximum number of on the fly texels
    // ZZ9000: what a trilinear sample carries with each texel request: the kind
    // of token in bits 1:0 (0 single, 1 first level, 2 second level) and the
    // weight of the second level in 1/256 in bits 9:2
    localparam TOKEN_WIDTH = 10
)
(
    input  wire                         aclk,
    input  wire                         resetn,

    // TMU configurations
    input  wire [31 : 0]                confFunc, // See TexEnv for more documentation
    input  wire [PIXEL_WIDTH - 1 : 0]   confTextureEnvColor, // CONSTANT
    input  wire [31 : 0]                confTextureConfig,
    // ZZ9000: level clamps and LOD bias, see OP_RENDER_CONFIG_TMU0_TEXTURE_LOD
    input  wire [31 : 0]                confTextureLod,
    // ZZ9000: combine3 functions and ZERO sources, see OP_RENDER_CONFIG_TMU0_TEX_ENV_EXT
    input  wire [31 : 0]                confFuncExt,
    input  wire                         confEnable,

    // Texture memory read address channel
    output wire                         m_tr_valid,
    input wire                          m_tr_ready,
    output wire [ADDR_WIDTH - 1 : 0]    m_tr_addr_00,
    output wire [ADDR_WIDTH - 1 : 0]    m_tr_addr_01,
    output wire [ADDR_WIDTH - 1 : 0]    m_tr_addr_10,
    output wire [ADDR_WIDTH - 1 : 0]    m_tr_addr_11,

    // Texture memory read texel channel
    input wire                          s_tr_valid,
    output wire                         s_tr_ready,
    input wire [TEXEL_WIDTH - 1 : 0]    s_tr_texel_00,
    input wire [TEXEL_WIDTH - 1 : 0]    s_tr_texel_01,
    input wire [TEXEL_WIDTH - 1 : 0]    s_tr_texel_10,
    input wire [TEXEL_WIDTH - 1 : 0]    s_tr_texel_11,

    // Fragment input
    output wire                         s_ready,
    input  wire                         s_valid,
    input  wire [USER_WIDTH - 1 : 0]    s_user,
    input  wire [PIXEL_WIDTH - 1 : 0]   s_primaryColor, // PRIMARY_COLOR
    input  wire [31 : 0]                s_textureS,
    input  wire [31 : 0]                s_textureT,
    input  wire [31 : 0]                s_mipmapS,
    input  wire [31 : 0]                s_mipmapT,
    input  wire [PIXEL_WIDTH - 1 : 0]   s_previousColor, // PREVIOUS
    
    // Fragment output
    input  wire                         m_ready,
    output wire                         m_valid,
    output wire [USER_WIDTH - 1 : 0]    m_user,
    output wire [PIXEL_WIDTH - 1 : 0]   m_fragmentColor
);
`include "RegisterAndDescriptorDefines.vh"

    ////////////////////////////////////////////////////////////////////////////
    // STEP 0
    // LOD calculation
    // Clocks: 1
    ////////////////////////////////////////////////////////////////////////////
    wire [PIXEL_WIDTH - 1 : 0]  step0_primaryColor;
    wire [PIXEL_WIDTH - 1 : 0]  step0_previousColor;
    wire [PIXEL_WIDTH - 1 : 0]  step0_textureS;
    wire [PIXEL_WIDTH - 1 : 0]  step0_textureT;
    wire [ 3 : 0]               step0_lod;
    wire                        step0_ready;
    wire                        step0_valid;
    wire [USER_WIDTH - 1 : 0]   step0_user;
    wire [ 3 : 0]               step0_lodCalc;
    wire [ 7 : 0]               step0_fraction;
    wire                        step0_twoLevels;
    wire                        step0_lodReady;
    wire                        step0_lodAdvance;

    // ZZ9000: with the LOD register disabled the calculator selects levels as
    // before: no bias (2^0 * 128 / 128) and levels 0 to 15.
    wire       lodEnable = confTextureLod[RENDER_CONFIG_TMU_TEXTURE_LOD_ENABLE_POS];
    wire [3:0] lodMinLevel = lodEnable ? confTextureLod[RENDER_CONFIG_TMU_TEXTURE_LOD_MIN_LEVEL_POS +: RENDER_CONFIG_TMU_TEXTURE_LOD_MIN_LEVEL_SIZE] : 4'd0;
    wire [3:0] lodMaxLevel = lodEnable ? confTextureLod[RENDER_CONFIG_TMU_TEXTURE_LOD_MAX_LEVEL_POS +: RENDER_CONFIG_TMU_TEXTURE_LOD_MAX_LEVEL_SIZE] : 4'd15;
    wire [7:0] lodBiasMantissa = lodEnable ? confTextureLod[RENDER_CONFIG_TMU_TEXTURE_LOD_BIAS_MANTISSA_POS +: RENDER_CONFIG_TMU_TEXTURE_LOD_BIAS_MANTISSA_SIZE] : 8'd128;
    wire [5:0] lodBiasExponent = lodEnable ? confTextureLod[RENDER_CONFIG_TMU_TEXTURE_LOD_BIAS_EXPONENT_POS +: RENDER_CONFIG_TMU_TEXTURE_LOD_BIAS_EXPONENT_SIZE] : 6'd0;
    // ZZ9000: bit 30 of the LOD register selects trilinear sampling, which
    // needs the register enabled.
    wire       lodTrilinear = lodEnable & confTextureLod[RENDER_CONFIG_TMU_TEXTURE_LOD_TRILINEAR_POS];

    generate 
        if (ENABLE_LOD_CALC)
        begin
            LodCalculator #(
                .USER_WIDTH((PIXEL_WIDTH * 4) + USER_WIDTH)
            ) lodCalculator (
                .aclk(aclk),
                .resetn(resetn),

                .confEnable(confTextureConfig[RENDER_CONFIG_TMU_TEXTURE_MIN_FILTER_POS +: RENDER_CONFIG_TMU_TEXTURE_MIN_FILTER_SIZE]),
                .confMinLevel(lodMinLevel),
                .confMaxLevel(lodMaxLevel),
                .confBiasMantissa(lodBiasMantissa),
                .confBiasExponent(lodBiasExponent),
                .confTrilinear(lodTrilinear),

                .s_valid(s_valid),
                .s_ready(s_ready),
                .s_user({
                    s_primaryColor,
                    s_previousColor,
                    s_textureS,
                    s_textureT,
                    s_user
                }),
                .s_textureSizeWidth(confTextureConfig[RENDER_CONFIG_TMU_TEXTURE_WIDTH_POS +: RENDER_CONFIG_TMU_TEXTURE_WIDTH_SIZE]),
                .s_textureSizeHeight(confTextureConfig[RENDER_CONFIG_TMU_TEXTURE_HEIGHT_POS +: RENDER_CONFIG_TMU_TEXTURE_HEIGHT_SIZE]),
                .s_texelS(s_textureS),
                .s_texelT(s_textureT),
                .s_texelSxy(s_mipmapS),
                .s_texelTxy(s_mipmapT),

                .m_valid(step0_valid),
                .m_ready(step0_lodReady),
                .m_user({
                    step0_primaryColor,
                    step0_previousColor,
                    step0_textureS,
                    step0_textureT,
                    step0_user
                }),
                .m_lod(step0_lodCalc),
                .m_lodFraction(step0_fraction),
                .m_lodTwoLevels(step0_twoLevels),
                .s_lodAdvance(step0_lodAdvance)
            );
        end
        else
        begin
            assign step0_lodCalc = 0;
            assign step0_fraction = 0;
            assign step0_twoLevels = 0;
            assign step0_primaryColor = s_primaryColor;
            assign step0_previousColor = s_previousColor;
            assign step0_textureS = s_textureS;
            assign step0_textureT = s_textureT;
            assign step0_user = s_user; 
            assign step0_valid = s_valid;
            assign s_ready = step0_ready;
        end
    endgenerate

    ////////////////////////////////////////////////////////////////////////////
    // STEP 0b
    // ZZ9000: trilinear fork.  A fragment the calculator marks as two-level
    // goes into the sampler twice: first with level L, then with level L + 1.
    // It is the same calculator output both times, so the fork holds the
    // calculator (its m_ready) low during the first presentation and needs no
    // data register; one flip-flop tells the presentations apart.  Each token
    // carries its kind and the weight of the second level to the join behind
    // the texture filter.
    // Clocks: 0
    ////////////////////////////////////////////////////////////////////////////
    reg                         step0_second;
    wire                        step0_first = step0_valid & step0_twoLevels & !step0_second;
    wire [ 1 : 0]               step0_kind = !step0_twoLevels ? 2'b00 : (step0_second ? 2'b10 : 2'b01);
    wire [TOKEN_WIDTH - 1 : 0]  step0_token = { step0_fraction, step0_kind };

    assign step0_lodReady = step0_ready & !step0_first;
    // The calculator steps its own level register to L + 1 when the sampler
    // takes the first presentation, so the sampler sees a register output.
    assign step0_lodAdvance = step0_first & step0_ready;
    assign step0_lod = step0_lodCalc;

    always @(posedge aclk)
    if (!resetn)
    begin
        step0_second <= 1'b0;
    end
    else if (step0_valid & step0_twoLevels & step0_ready)
    begin
        step0_second <= !step0_second;
    end

    ////////////////////////////////////////////////////////////////////////////
    // STEP 1
    // Calculate texture addresses
    // Clocks: 2
    ////////////////////////////////////////////////////////////////////////////
    wire [PIXEL_WIDTH - 1 : 0]  step1_primaryColor;
    wire [PIXEL_WIDTH - 1 : 0]  step1_previousColor;
    wire [USER_WIDTH - 1 : 0]   step1_user;
    wire [15 : 0]               step1_subCoordS;
    wire [15 : 0]               step1_subCoordT;
    wire                        step1_valid;
    wire                        step1_ready;
    wire [ADDR_WIDTH - 1 : 0]   step1_addr00;
    wire [ADDR_WIDTH - 1 : 0]   step1_addr01;
    wire [ADDR_WIDTH - 1 : 0]   step1_addr10;
    wire [ADDR_WIDTH - 1 : 0]   step1_addr11;
    wire [ 3 : 0]               step1_border;
    wire [TOKEN_WIDTH - 1 : 0]  step1_token;

    TextureSampler #(
        .USER_WIDTH((2 * PIXEL_WIDTH) + USER_WIDTH + TOKEN_WIDTH)
    ) textureSampler (
        .aclk(aclk),
        .resetn(resetn),

        .textureSizeWidth(confTextureConfig[RENDER_CONFIG_TMU_TEXTURE_WIDTH_POS +: RENDER_CONFIG_TMU_TEXTURE_WIDTH_SIZE]),
        .textureSizeHeight(confTextureConfig[RENDER_CONFIG_TMU_TEXTURE_HEIGHT_POS +: RENDER_CONFIG_TMU_TEXTURE_HEIGHT_SIZE]),
        .enableHalfPixelOffset(ENABLE_TEXTURE_FILTERING & confTextureConfig[RENDER_CONFIG_TMU_TEXTURE_MAG_FILTER_POS +: RENDER_CONFIG_TMU_TEXTURE_MAG_FILTER_SIZE]), 

        .texelAddr00(step1_addr00),
        .texelAddr01(step1_addr01),
        .texelAddr10(step1_addr10),
        .texelAddr11(step1_addr11),
        .texelBorder(step1_border),

        .s_valid(step0_valid),
        .s_ready(step0_ready),
        .s_user({
            step0_primaryColor,
            step0_previousColor,
            step0_user,
            step0_token
        }),
        .s_texelS(step0_textureS),
        .s_texelT(step0_textureT),
        .s_clampS(confTextureConfig[RENDER_CONFIG_TMU_TEXTURE_CLAMP_S_POS +: RENDER_CONFIG_TMU_TEXTURE_CLAMP_S_SIZE]),
        .s_clampT(confTextureConfig[RENDER_CONFIG_TMU_TEXTURE_CLAMP_T_POS +: RENDER_CONFIG_TMU_TEXTURE_CLAMP_T_SIZE]),
        .s_mirrorS(confTextureConfig[RENDER_CONFIG_TMU_TEXTURE_MIRROR_S_POS +: RENDER_CONFIG_TMU_TEXTURE_MIRROR_S_SIZE]),
        .s_mirrorT(confTextureConfig[RENDER_CONFIG_TMU_TEXTURE_MIRROR_T_POS +: RENDER_CONFIG_TMU_TEXTURE_MIRROR_T_SIZE]),
        .s_borderS(confTextureConfig[RENDER_CONFIG_TMU_TEXTURE_BORDER_S_POS +: RENDER_CONFIG_TMU_TEXTURE_BORDER_S_SIZE]),
        .s_borderT(confTextureConfig[RENDER_CONFIG_TMU_TEXTURE_BORDER_T_POS +: RENDER_CONFIG_TMU_TEXTURE_BORDER_T_SIZE]),
        .s_textureLod(step0_lod),
        
        .m_valid(step1_valid),
        .m_ready(step1_ready),
        .m_user({
            step1_primaryColor,
            step1_previousColor,
            step1_user,
            step1_token
        }),
        .m_texelSubCoordS(step1_subCoordS),
        .m_texelSubCoordT(step1_subCoordT)
    );

    ////////////////////////////////////////////////////////////////////////////
    // STEP 2
    // Broadcast texture addresses and join texture read response with context
    // Clocks: 2
    ////////////////////////////////////////////////////////////////////////////
    localparam ADDRESS_STREAM_WIDTH = 4 * ADDR_WIDTH;
    localparam CONTEXT_STREAM_WIDTH = (2 * PIXEL_WIDTH) + USER_WIDTH + 16 + 16 + 4 + TOKEN_WIDTH;
    localparam TEXEL_STREAM_WIDTH = 4 * TEXEL_WIDTH;

    wire                                    step2_ready;
    wire                                    step2_valid;
    wire [PIXEL_WIDTH - 1 : 0]              step2_primaryColor;
    wire [PIXEL_WIDTH - 1 : 0]              step2_previousColor;
    wire [USER_WIDTH - 1 : 0]               step2_user;
    wire [15 : 0]                           step2_subCoordS;
    wire [15 : 0]                           step2_subCoordT;
    wire [TEXEL_WIDTH - 1 : 0]              step2_texel00;
    wire [TEXEL_WIDTH - 1 : 0]              step2_texel01;
    wire [TEXEL_WIDTH - 1 : 0]              step2_texel10;
    wire [TEXEL_WIDTH - 1 : 0]              step2_texel11;
    wire [TOKEN_WIDTH - 1 : 0]              step2_token;

    wire [ 1 : 0]                           step2_broadcastValid;
    wire [ 1 : 0]                           step2_broadcastReady;
    wire [2 * ADDRESS_STREAM_WIDTH - 1 : 0] step2_broadcastData;
    wire [2 * CONTEXT_STREAM_WIDTH - 1 : 0] step2_broadcastUser;
    wire                                    step2_contextReady;
    wire                                    step2_texelReady;
    axis_broadcast #(
        .M_COUNT(2),
        .DATA_WIDTH(ADDRESS_STREAM_WIDTH),
        .KEEP_ENABLE(0),
        .LAST_ENABLE(0),
        .ID_ENABLE(0),
        .DEST_ENABLE(0),
        .USER_ENABLE(1),
        .USER_WIDTH(CONTEXT_STREAM_WIDTH)
    ) samplerBroadcast (
        .clk(aclk),
        .rst(!resetn),

        .s_axis_tdata({
            step1_addr11,
            step1_addr10,
            step1_addr01,
            step1_addr00
        }),
        .s_axis_tkeep(0),
        .s_axis_tvalid(step1_valid),
        .s_axis_tready(step1_ready),
        .s_axis_tlast(1'b0),
        .s_axis_tid(0),
        .s_axis_tdest(0),
        .s_axis_tuser({
            step1_primaryColor,
            step1_previousColor,
            step1_user,
            step1_subCoordS,
            step1_subCoordT,
            step1_border,
            step1_token
        }),

        .m_axis_tdata(step2_broadcastData),
        .m_axis_tkeep(),
        .m_axis_tvalid(step2_broadcastValid),
        .m_axis_tready(step2_broadcastReady),
        .m_axis_tlast(),
        .m_axis_tid(),
        .m_axis_tdest(),
        .m_axis_tuser(step2_broadcastUser)
    );

    // Texture Buffer Access
    assign m_tr_valid = step2_broadcastValid[0];
    assign step2_broadcastReady[0] = m_tr_ready;
    assign m_tr_addr_00 = step2_broadcastData[0 +: ADDR_WIDTH];
    assign m_tr_addr_01 = step2_broadcastData[ADDR_WIDTH +: ADDR_WIDTH];
    assign m_tr_addr_10 = step2_broadcastData[(2 * ADDR_WIDTH) +: ADDR_WIDTH];
    assign m_tr_addr_11 = step2_broadcastData[(3 * ADDR_WIDTH) +: ADDR_WIDTH];
    assign s_tr_ready = step2_texelReady;

    assign step2_broadcastReady[1] = step2_contextReady;

    wire [ 3 : 0]                           step2_border;

    StreamConcatFifo #(
        .STREAM0_WIDTH(TEXEL_STREAM_WIDTH),
        .STREAM1_WIDTH(CONTEXT_STREAM_WIDTH),
        .STREAM2_WIDTH(1), // TODO: Make this channel optional
        .STREAM3_WIDTH(1), // TODO: Make this channel optional
        .FIFO_DEPTH0_POW2(FIFO_DEPTH_LG),
        .FIFO_DEPTH1_POW2(FIFO_DEPTH_LG),
        .FIFO_DEPTH2_POW2(0),
        .FIFO_DEPTH3_POW2(0)
    ) textureReadConcat (
        .aclk(aclk),
        .resetn(resetn),

        .s_stream0_tenable(1'b1),
        .s_stream0_tvalid(s_tr_valid),
        .s_stream0_tdata({
            s_tr_texel_11,
            s_tr_texel_10,
            s_tr_texel_01,
            s_tr_texel_00
        }),
        .s_stream0_tready(step2_texelReady),

        .s_stream1_tenable(1'b1),
        .s_stream1_tvalid(step2_broadcastValid[1]),
        .s_stream1_tdata({
            step2_broadcastUser[CONTEXT_STREAM_WIDTH +: CONTEXT_STREAM_WIDTH]
        }),
        .s_stream1_tready(step2_contextReady),

        .s_stream2_tenable(1'b0),
        .s_stream2_tvalid(1'b0),
        .s_stream2_tdata(1'b0),
        .s_stream2_tready(),

        .s_stream3_tenable(1'b0),
        .s_stream3_tvalid(1'b0),
        .s_stream3_tdata(1'b0),
        .s_stream3_tready(),

        .m_stream_tvalid(step2_valid),
        .m_stream_tdata({
            step2_primaryColor,
            step2_previousColor,
            step2_user,
            step2_subCoordS,
            step2_subCoordT,
            step2_border,
            step2_token,
            step2_texel11,
            step2_texel10,
            step2_texel01,
            step2_texel00
        }),
        .m_stream_tready(step2_ready)
    );

    ////////////////////////////////////////////////////////////////////////////
    // STEP 3
    // ZZ9000: a border tap reads the stored value zero.  The zeroed texels
    // and everything that travels with them are registered here, so the
    // border select does not sit between the FIFO block RAM and the filter
    // multipliers.
    // Clocks: 1
    ////////////////////////////////////////////////////////////////////////////
    wire                                    step3_ready;
    reg                                     step3_valid;
    reg  [PIXEL_WIDTH - 1 : 0]              step3_primaryColor;
    reg  [PIXEL_WIDTH - 1 : 0]              step3_previousColor;
    reg  [USER_WIDTH - 1 : 0]               step3_user;
    reg  [TOKEN_WIDTH - 1 : 0]              step3_token;
    reg  [15 : 0]                           step3_subCoordS;
    reg  [15 : 0]                           step3_subCoordT;
    reg  [TEXEL_WIDTH - 1 : 0]              step3_rawTexel00;
    reg  [TEXEL_WIDTH - 1 : 0]              step3_rawTexel01;
    reg  [TEXEL_WIDTH - 1 : 0]              step3_rawTexel10;
    reg  [TEXEL_WIDTH - 1 : 0]              step3_rawTexel11;

    assign step2_ready = step3_ready;

    always @(posedge aclk)
    if (!resetn)
    begin
        step3_valid <= 1'b0;
    end
    else if (step3_ready)
    begin
        step3_valid <= step2_valid;
    end

    always @(posedge aclk)
    if (step3_ready)
    begin
        step3_primaryColor <= step2_primaryColor;
        step3_previousColor <= step2_previousColor;
        step3_user <= step2_user;
        step3_token <= step2_token;
        step3_subCoordS <= step2_subCoordS;
        step3_subCoordT <= step2_subCoordT;
        step3_rawTexel00 <= step2_border[0] ? { TEXEL_WIDTH { 1'b0 } } : step2_texel00;
        step3_rawTexel01 <= step2_border[1] ? { TEXEL_WIDTH { 1'b0 } } : step2_texel01;
        step3_rawTexel10 <= step2_border[2] ? { TEXEL_WIDTH { 1'b0 } } : step2_texel10;
        step3_rawTexel11 <= step2_border[3] ? { TEXEL_WIDTH { 1'b0 } } : step2_texel11;
    end

    // Unpack texel colors.
    wire [PIXEL_WIDTH - 1 : 0]  step3_texel00;
    wire [PIXEL_WIDTH - 1 : 0]  step3_texel01;
    wire [PIXEL_WIDTH - 1 : 0]  step3_texel10;
    wire [PIXEL_WIDTH - 1 : 0]  step3_texel11;

    TexelColorUnpack #(
        .TEXEL_WIDTH(TEXEL_WIDTH)
    ) texelColorUnpack00 (
        .confPixelFormat(confTextureConfig[RENDER_CONFIG_TMU_TEXTURE_PIXEL_FORMAT_POS +: RENDER_CONFIG_TMU_TEXTURE_PIXEL_FORMAT_SIZE]),
        .texelInput(step3_rawTexel00),
        .texelOutput(step3_texel00)
    );

    TexelColorUnpack #(
        .TEXEL_WIDTH(TEXEL_WIDTH)
    ) texelColorUnpack01 (
        .confPixelFormat(confTextureConfig[RENDER_CONFIG_TMU_TEXTURE_PIXEL_FORMAT_POS +: RENDER_CONFIG_TMU_TEXTURE_PIXEL_FORMAT_SIZE]),
        .texelInput(step3_rawTexel01),
        .texelOutput(step3_texel01)
    );

    TexelColorUnpack #(
        .TEXEL_WIDTH(TEXEL_WIDTH)
    ) texelColorUnpack10 (
        .confPixelFormat(confTextureConfig[RENDER_CONFIG_TMU_TEXTURE_PIXEL_FORMAT_POS +: RENDER_CONFIG_TMU_TEXTURE_PIXEL_FORMAT_SIZE]),
        .texelInput(step3_rawTexel10),
        .texelOutput(step3_texel10)
    );

    TexelColorUnpack #(
        .TEXEL_WIDTH(TEXEL_WIDTH)
    ) texelColorUnpack11 (
        .confPixelFormat(confTextureConfig[RENDER_CONFIG_TMU_TEXTURE_PIXEL_FORMAT_POS +: RENDER_CONFIG_TMU_TEXTURE_PIXEL_FORMAT_SIZE]),
        .texelInput(step3_rawTexel11),
        .texelOutput(step3_texel11)
    );

    ////////////////////////////////////////////////////////////////////////////
    // STEP 4
    // Filter texture, then join the two samples of a trilinear fragment.  The
    // colours and user data wait in a shift register beside the filter and the
    // join (5 clocks), which is cheaper than registers of the fragment's width
    // behind the join.  Both run on the clock enable of the texture
    // environment, as the filter alone did.
    // Clocks: 4 + 1
    ////////////////////////////////////////////////////////////////////////////
    wire [PIXEL_WIDTH - 1 : 0]  stepF_texel;
    wire                        stepF_ready;
    wire                        stepF_valid;
    wire [TOKEN_WIDTH - 1 : 0]  stepF_token;
    wire [PIXEL_WIDTH - 1 : 0]  step4_primaryColor;
    wire [PIXEL_WIDTH - 1 : 0]  step4_previousColor;
    wire [PIXEL_WIDTH - 1 : 0]  step4_texel;
    wire                        step4_ready;
    wire                        step4_valid;
    wire [USER_WIDTH - 1 : 0]   step4_user;

    TextureFilter #(
        .USER_WIDTH(TOKEN_WIDTH),
        .SUB_PIXEL_CALC_PRECISION(SUB_PIXEL_CALC_PRECISION)
    ) texFilter (
        .aclk(aclk),
        .resetn(resetn),

        .enable(ENABLE_TEXTURE_FILTERING & confTextureConfig[RENDER_CONFIG_TMU_TEXTURE_MAG_FILTER_POS +: RENDER_CONFIG_TMU_TEXTURE_MAG_FILTER_SIZE]),

        .s_valid(step3_valid),
        .s_ready(step3_ready),
        .s_user(step3_token),
        .s_texel00(step3_texel00),
        .s_texel01(step3_texel01),
        .s_texel10(step3_texel10),
        .s_texel11(step3_texel11),
        .s_texelSubCoordS(step3_subCoordS),
        .s_texelSubCoordT(step3_subCoordT),

        .m_valid(stepF_valid),
        .m_ready(stepF_ready),
        .m_user(stepF_token),
        .m_texel(stepF_texel)
    );

    TextureTrilinearJoin trilinearJoin (
        .aclk(aclk),
        .resetn(resetn),

        .s_valid(stepF_valid),
        .s_ready(stepF_ready),
        .s_kind(stepF_token[0 +: 2]),
        .s_fraction(stepF_token[2 +: 8]),
        .s_texel(stepF_texel),

        .m_valid(step4_valid),
        .m_ready(step4_ready),
        .m_texel(step4_texel)
    );

    ValueDelay #(
        .VALUE_SIZE((2 * PIXEL_WIDTH) + USER_WIDTH),
        .DELAY(5)
    ) step4UserDelay (
        .clk(aclk),
        .ce(step4_ready),
        .in({
            step3_primaryColor,
            step3_previousColor,
            step3_user
        }),
        .out({
            step4_primaryColor,
            step4_previousColor,
            step4_user
        })
    );

    ////////////////////////////////////////////////////////////////////////////
    // STEP 5
    // Calculate texture environment
    // Clocks: 4
    ////////////////////////////////////////////////////////////////////////////
    wire [PIXEL_WIDTH - 1 : 0]  step5_texel;
    wire [PIXEL_WIDTH - 1 : 0]  step5_previousColor;
    wire                        step5_ready;
    wire                        step5_valid;
    wire [USER_WIDTH - 1 : 0]   step5_user;

    TexEnv #(
        .USER_WIDTH(PIXEL_WIDTH + USER_WIDTH),
        .SUB_PIXEL_WIDTH(SUB_PIXEL_WIDTH),
        .SUB_PIXEL_CALC_PRECISION(SUB_PIXEL_CALC_PRECISION)
    ) texEnv (
        .aclk(aclk),
        .resetn(resetn),

        .conf(confFunc),
        .confExt(confFuncExt),

        .s_valid(step4_valid),
        .s_ready(step4_ready),
        .s_user({
            step4_previousColor,
            step4_user
        }),
        .s_previousColor(step4_previousColor),
        .s_texSrcColor(step4_texel),
        .s_primaryColor(step4_primaryColor),
        .s_envColor(confTextureEnvColor),

        .m_valid(step5_valid),
        .m_ready(step5_ready),
        .m_user({
            step5_previousColor,
            step5_user
        }),
        .m_color(step5_texel)
    );

    ////////////////////////////////////////////////////////////////////////////
    // STEP 6
    // Output final texel color
    // Clocks: 0
    ////////////////////////////////////////////////////////////////////////////
    assign m_fragmentColor = (confEnable) ? step5_texel : step5_previousColor;
    assign m_valid = step5_valid;
    assign m_user = step5_user;
    assign step5_ready = m_ready;

endmodule


 