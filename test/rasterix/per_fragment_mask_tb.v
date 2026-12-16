`timescale 1ns/1ps

// PerFragmentPipeline's colour mask: a component the mask disables keeps the
// destination's value, one the mask enables takes the blended (or logic op)
// value, for all sixteen masks under blending off, ONE/ZERO and ONE/ONE
// adds, MIN, MAX and the XOR logic op. Fragments stream with random
// clock-enable gaps; the configuration changes only after the pipeline has
// drained, as the command parser guarantees. Every fragment passes the tests
// (depth, alpha and stencil tests off), so every one is written.
module per_fragment_mask_tb;
`include "RegisterAndDescriptorDefines.vh"
    localparam DEPTH = 4;
    localparam FRAGMENTS = 64;

    reg clock = 0;
    reg ready = 0;
    reg valid = 0;
    reg [31:0] conf = 0;
    reg [31:0] feature = 0;
    reg [31:0] source = 0;
    reg [31:0] destination = 0;
    wire [31:0] color;
    wire color_strobe;
    wire out_valid;

    reg [31:0] expected [0:DEPTH];
    reg        live [0:DEPTH];
    integer checks = 0;
    integer failures = 0;
    integer seed = 2207;
    integer m, mode, i;

    always #5 clock = ~clock;

    PerFragmentPipeline #(
        .FRAMEBUFFER_INDEX_WIDTH(16),
        .SCREEN_POS_WIDTH(11),
        .DEPTH_WIDTH(16),
        .STENCIL_WIDTH(4),
        .SUB_PIXEL_WIDTH(8)
    ) dut (
        .aclk(clock),
        .resetn(1'b1),
        .conf(conf),
        .confFeatureEnable(feature),
        .confStencilBufferConfig(32'h0),
        .s_frag_tready(),
        .s_frag_tlast(1'b0),
        .s_frag_tkeep(1'b1),
        .s_frag_tvalid(valid),
        .s_frag_tcolor(source),
        .s_frag_tdepth(32'h0),
        .s_frag_tindex(16'h0),
        .s_frag_tscreenPosX(11'h0),
        .s_frag_tscreenPosY(11'h0),
        .s_frag_tdestinationColor(destination),
        .s_frag_tdestinationDepth(16'h0),
        .s_frag_tdestinationStencil(4'h0),
        .m_frag_tready(ready),
        .m_frag_taddr(),
        .m_frag_tvalid(out_valid),
        .m_frag_tlast(),
        .m_frag_tscreenPosX(),
        .m_frag_tscreenPosY(),
        .m_frag_color_tdata(color),
        .m_frag_color_tstrb(color_strobe),
        .m_frag_depth_tdata(),
        .m_frag_depth_tstrb(),
        .m_frag_stencil_tdata(),
        .m_frag_stencil_tstrb()
    );

    // Byte k of a colour: 3 red, 2 green, 1 blue, 0 alpha.
    function integer channel;
        input [31:0] value;
        input integer k;
        channel = (value >> (8 * k)) & 255;
    endfunction

    // Modes: 0 blending off, 1 ONE/ZERO add, 2 ONE/ONE add, 3 MIN, 4 MAX,
    // 5 XOR logic op with blending off.
    function [31:0] model;
        input integer md;
        input [3:0] mask;
        input [31:0] src, dst;
        integer k, sv, dv, r;
        begin
            model = 0;
            for (k = 0; k < 4; k = k + 1) begin
                sv = channel(src, k);
                dv = channel(dst, k);
                case (md)
                    1: r = (255 * sv + 255 >= 65536) ? 255 : (255 * sv + 255) >> 8;
                    2: r = (255 * sv + 255 * dv + 255 >= 65536) ? 255 : (255 * sv + 255 * dv + 255) >> 8;
                    3: r = (sv < dv) ? sv : dv;
                    4: r = (sv > dv) ? sv : dv;
                    5: r = sv ^ dv;
                    default: r = sv;
                endcase
                if (!mask[k])
                    r = dv;
                model = model | (r << (8 * k));
            end
        end
    endfunction

    task configure;
        input integer md;
        input [3:0] mask;
        begin
            conf = 0;
            conf[RENDER_CONFIG_FRAGMENT_COLOR_MASK_R_POS] = mask[3];
            conf[RENDER_CONFIG_FRAGMENT_COLOR_MASK_G_POS] = mask[2];
            conf[RENDER_CONFIG_FRAGMENT_COLOR_MASK_B_POS] = mask[1];
            conf[RENDER_CONFIG_FRAGMENT_COLOR_MASK_A_POS] = mask[0];
            conf[RENDER_CONFIG_FRAGMENT_BLEND_FUNC_SFACTOR_POS +: 4] = 1;          // ONE
            conf[RENDER_CONFIG_FRAGMENT_BLEND_FUNC_DFACTOR_POS +: 4] = (md == 2) ? 1 : 0;
            conf[RENDER_CONFIG_FRAGMENT_LOGIC_OP_POS +: RENDER_CONFIG_FRAGMENT_LOGIC_OP_SIZE] = 10; // XOR
            feature = 0;
            feature[RENDER_CONFIG_FEATURE_ENABLE_BLENDING_POS] = (md >= 1 && md <= 4);
            feature[RENDER_CONFIG_FEATURE_ENABLE_LOGIC_OP_POS] = (md == 5);
            feature[RENDER_CONFIG_FEATURE_ENABLE_BLEND_EQUATION_POS +: 3] =
                (md == 3) ? BLEND_EQUATION_MIN : (md == 4) ? BLEND_EQUATION_MAX : 0;
        end
    endtask

    // One clock edge: the pipeline advances when ready is set.
    task step;
        input on;
        input frag;
        input [31:0] src, dst, want;
        integer j;
        begin
            ready = on;
            valid = frag;
            source = src;
            destination = dst;
            @(posedge clock);
            #1;
            if (on) begin
                for (j = DEPTH; j > 0; j = j - 1) begin
                    expected[j] = expected[j - 1];
                    live[j] = live[j - 1];
                end
                expected[0] = want;
                live[0] = frag;
                if (out_valid !== live[DEPTH - 1]) begin
                    failures = failures + 1;
                    if (failures <= 20)
                        $display("MISMATCH valid=%0d expected=%0d", out_valid, live[DEPTH - 1]);
                end else if (live[DEPTH - 1]) begin
                    checks = checks + 1;
                    if (color !== expected[DEPTH - 1] || color_strobe !== 1'b1) begin
                        failures = failures + 1;
                        if (failures <= 20)
                            $display("MISMATCH conf=%08x feature=%08x got=%08x strobe=%0d expected=%08x",
                                     conf, feature, color, color_strobe, expected[DEPTH - 1]);
                    end
                end
            end
        end
    endtask

    task run_config;
        input integer md;
        input [3:0] mask;
        integer f;
        reg [31:0] src, dst;
        begin
            configure(md, mask);
            for (f = 0; f < FRAGMENTS; f = f + 1) begin
                src = $random(seed);
                dst = $random(seed);
                if (($random(seed) & 7) == 0)
                    step(0, 1, 32'hdeadbeef, 32'hdeadbeef, 0);
                if (($random(seed) & 7) == 1)
                    step(1, 0, 0, 0, 0);
                step(1, 1, src, dst, model(md, mask, src, dst));
            end
            for (f = 0; f <= DEPTH; f = f + 1)
                step(1, 0, 0, 0, 0);
        end
    endtask

    initial begin
        for (i = 0; i <= DEPTH; i = i + 1)
            live[i] = 0;
        repeat (DEPTH + 1) step(1, 0, 0, 0, 0);
        for (mode = 0; mode < 6; mode = mode + 1)
            for (m = 0; m < 16; m = m + 1)
                run_config(mode, m[3:0]);
        if (failures == 0)
            $display("RESULT PASS checks=%0d", checks);
        else
            $display("RESULT FAIL failures=%0d checks=%0d", failures, checks);
        $finish;
    end
endmodule
