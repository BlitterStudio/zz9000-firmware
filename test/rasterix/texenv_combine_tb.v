`timescale 1ns/1ps

// TexEnv against an integer model of every combine function, the combine3
// functions and ZERO sources of TEX_ENV_EXT, and DOT3.  Fragments stream
// back to back under random back-pressure; the configuration changes only
// while the pipeline is empty, as the command parser guarantees.
module texenv_combine_tb;
    localparam QUEUE = 64;

    reg clock = 0;
    reg resetn = 0;
    reg [31:0] conf = 0;
    reg [31:0] confExt = 0;
    reg s_valid = 0;
    reg [31:0] s_texSrcColor = 0;
    reg [31:0] s_primaryColor = 0;
    reg [31:0] s_previousColor = 0;
    reg [31:0] s_envColor = 0;
    reg m_ready = 1;
    wire s_ready;
    wire m_valid;
    wire [31:0] m_color;

    reg [31:0] expected [0:QUEUE - 1];
    reg [31:0] stimulus [0:QUEUE - 1];
    integer head = 0;
    integer tail = 0;
    integer checks = 0;
    integer seed = 376;

    always #5 clock = ~clock;

    TexEnv tex_env (
        .aclk(clock),
        .resetn(resetn),
        .conf(conf),
        .confExt(confExt),
        .s_ready(s_ready),
        .s_valid(s_valid),
        .s_user(1'b0),
        .s_previousColor(s_previousColor),
        .s_texSrcColor(s_texSrcColor),
        .s_primaryColor(s_primaryColor),
        .s_envColor(s_envColor),
        .m_ready(m_ready),
        .m_valid(m_valid),
        .m_user(),
        .m_color(m_color)
    );

    // Byte k of a colour: 3 red, 2 green, 1 blue, 0 alpha.
    function integer channel;
        input [31:0] color;
        input integer k;
        channel = (color >> (8 * k)) & 255;
    endfunction

    function integer source_value;
        input integer source;
        input integer k;
        input [31:0] tex, env, prim, prev;
        case (source)
            0: source_value = channel(tex, k);
            1: source_value = channel(env, k);
            2: source_value = channel(prim, k);
            default: source_value = channel(prev, k);
        endcase
    endfunction

    // Argument i of channel k (k = 0 alpha) after source, ZERO and operand.
    function integer argument;
        input [31:0] cfg, ext;
        input integer i, k;
        input [31:0] tex, env, prim, prev;
        integer source, operand, zero, color, alpha;
        begin
            if (k == 0) begin
                source = (cfg >> (12 + 2 * i)) & 3;
                operand = (cfg >> (24 + i)) & 1;
                zero = (ext >> (7 + i)) & 1;
                alpha = zero ? 0 : source_value(source, 0, tex, env, prim, prev);
                argument = operand ? 255 - alpha : alpha;
            end else begin
                source = (cfg >> (6 + 2 * i)) & 3;
                operand = (cfg >> (18 + 2 * i)) & 3;
                zero = (ext >> (4 + i)) & 1;
                color = zero ? 0 : source_value(source, k, tex, env, prim, prev);
                alpha = zero ? 0 : source_value(source, 0, tex, env, prim, prev);
                case (operand)
                    0: argument = alpha;
                    1: argument = 255 - alpha;
                    2: argument = color;
                    default: argument = 255 - color;
                endcase
            end
        end
    endfunction

    // The mixer: (A * B + C * D + 255) >> 8, saturated to nine signed bits,
    // then scaled and cast to a byte.
    function integer mix;
        input integer mode, combine3, x0, x1, x2, shift;
        integer sum, value;
        begin
            if (combine3 != 0) begin
                sum = x0 * x2 + (combine3 == 2 ? x1 - 127 : x1) * (combine3 == 3 ? -255 : 255);
            end else begin
                case (mode)
                    0: sum = x0 * 255;
                    1: sum = x0 * x1;
                    2: sum = x0 * 255 + x1 * 255;
                    3: sum = x0 * 255 + (x1 - 127) * 255;
                    4: sum = x0 * x2 + x1 * (255 - x2);
                    5: sum = x0 * 255 - x1 * 255;
                    default: sum = 0;
                endcase
            end
            value = (sum + 255) >>> 8;
            if (value > 255) value = 255;
            if (value < -256) value = -256;
            value = value * (1 << shift);
            if (value > 255) value = 255;
            if (value < 0) value = 0;
            mix = value;
        end
    endfunction

    // GL DOT3: 4 * sum((a - 0.5) * (b - 0.5)) in units of 1/255, scaled,
    // rounded half up and clamped.
    function integer dot3;
        input integer sum, shift;
        integer scaled;
        begin
            scaled = sum * (1 << shift);
            if (scaled <= 0)
                dot3 = 0;
            else begin
                dot3 = (scaled + 127) / 255;
                if (dot3 > 255) dot3 = 255;
            end
        end
    endfunction

    function [31:0] model;
        input [31:0] cfg, ext, tex, env, prim, prev;
        integer mode_rgb, mode_alpha, c3_rgb, c3_alpha, shift_rgb, shift_alpha, k, sum, d, alpha;
        reg [31:0] result;
        begin
            mode_rgb = cfg & 7;
            mode_alpha = (cfg >> 3) & 7;
            c3_rgb = ext & 3;
            c3_alpha = (ext >> 2) & 3;
            shift_rgb = (cfg >> 27) & 3;
            shift_alpha = (cfg >> 29) & 3;
            result = 0;
            for (k = 1; k <= 3; k = k + 1)
                result = result | (mix(mode_rgb, c3_rgb,
                                       argument(cfg, ext, 0, k, tex, env, prim, prev),
                                       argument(cfg, ext, 1, k, tex, env, prim, prev),
                                       argument(cfg, ext, 2, k, tex, env, prim, prev),
                                       shift_rgb) << (8 * k));
            alpha = mix(mode_alpha, c3_alpha,
                        argument(cfg, ext, 0, 0, tex, env, prim, prev),
                        argument(cfg, ext, 1, 0, tex, env, prim, prev),
                        argument(cfg, ext, 2, 0, tex, env, prim, prev),
                        shift_alpha);
            result = result | alpha;
            if (c3_rgb == 0 && mode_rgb >= 6) begin
                sum = 0;
                for (k = 1; k <= 3; k = k + 1)
                    sum = sum + (2 * argument(cfg, ext, 0, k, tex, env, prim, prev) - 255) *
                                (2 * argument(cfg, ext, 1, k, tex, env, prim, prev) - 255);
                d = dot3(sum, shift_rgb);
                result = (d << 24) | (d << 16) | (d << 8) | (mode_rgb == 7 ? d : alpha);
            end
            model = result;
        end
    endfunction

    always @(posedge clock) begin
        if (m_ready && m_valid) begin
            if (head == tail) begin
                $display("MISMATCH unexpected output %08x", m_color);
                $fatal(1);
            end
            if (m_color !== expected[head % QUEUE]) begin
                $display("MISMATCH conf=%08x ext=%08x in=%08x actual=%08x expected=%08x",
                         conf, confExt, stimulus[head % QUEUE], m_color, expected[head % QUEUE]);
                $fatal(1);
            end
            head = head + 1;
            checks = checks + 1;
        end
        if (m_ready && s_valid) begin
            expected[tail % QUEUE] = model(conf, confExt, s_texSrcColor, s_envColor, s_primaryColor, s_previousColor);
            stimulus[tail % QUEUE] = s_texSrcColor;
            tail = tail + 1;
        end
    end

    task drain;
        begin
            @(negedge clock);
            s_valid = 1'b0;
            m_ready = 1'b1;
            while (head != tail) @(negedge clock);
        end
    endtask

    // Stream `count` fragments of random colours, or of the given ones when
    // count is 0, under the current configuration.
    task stream;
        input integer count;
        input integer stall_percent;
        input [31:0] tex, env, prim, prev;
        integer sent;
        begin
            sent = 0;
            while (sent < (count == 0 ? 1 : count)) begin
                @(negedge clock);
                m_ready = ($urandom(seed) % 100) >= stall_percent;
                seed = seed + 1;
                s_valid = 1'b1;
                if (count == 0) begin
                    s_texSrcColor = tex;
                    s_envColor = env;
                    s_primaryColor = prim;
                    s_previousColor = prev;
                end else begin
                    s_texSrcColor = $urandom(seed);
                    s_envColor = $urandom(seed + 1);
                    s_primaryColor = $urandom(seed + 2);
                    s_previousColor = $urandom(seed + 3);
                    seed = seed + 4;
                end
                @(posedge clock);
                if (m_ready)
                    sent = sent + 1;
            end
            drain();
        end
    endtask

    // Configuration with RGB function `rgb`, alpha function `alpha`, every
    // other field random except that a shift of 3 is undefined.
    function [31:0] random_conf;
        input integer rgb, alpha, r;
        reg [31:0] value;
        begin
            value = r;
            value[2:0] = rgb;
            value[5:3] = alpha;
            if (value[28:27] == 3) value[28:27] = 2;
            if (value[30:29] == 3) value[30:29] = 0;
            value[31] = 1'b0;
            random_conf = value;
        end
    endfunction

    function [7:0] step8;
        input integer v;
        step8 = v * 8 > 255 ? 8'd255 : v * 8;
    endfunction

    integer i, rgb, alpha;
    initial begin
        repeat (4) @(posedge clock);
        resetn = 1'b1;
        repeat (8) @(posedge clock);

        // DOT3 of (128, 128, 128) with itself, texture and constant: GL gives 0.
        // Upstream RasterIX rounded each product and gave (12, 12, 12).
        conf = (6) | (0 << 6) | (1 << 8) | (2 << 18) | (2 << 20);
        confExt = 0;
        stream(0, 0, 32'h808080ff, 32'h808080ff, 32'h00000000, 32'h00000000);
        // DOT3_RGBA with RGB_SCALE 4 on a unit vector pair: 1.0 everywhere.
        conf = (7) | (0 << 6) | (1 << 8) | (2 << 18) | (2 << 20) | (2 << 27);
        stream(0, 0, 32'hff8080ff, 32'hff808000, 32'h00000000, 32'h00000000);
        // Opposite vectors: 0.
        stream(0, 0, 32'h00808000, 32'hff808000, 32'h00000000, 32'h00000000);

        // Every function, with and without combine3 and ZERO sources.
        for (i = 0; i < 1200; i = i + 1) begin
            rgb = i % 8;
            alpha = (i / 8) % 6;
            conf = random_conf(rgb, alpha, $urandom(seed));
            confExt = (i % 3 == 0) ? 32'b0 : ($urandom(seed + 1) & 32'h3ff);
            seed = seed + 2;
            stream(40, (i % 4) * 20, 0, 0, 0, 0);
        end

        // DOT3 over a grid of both arguments with every scale.
        for (i = 0; i < 3 * 33 * 33; i = i + 1) begin
            conf = (6 + (i % 2)) | (1 << 8) | (2 << 18) | (2 << 20) | ((i % 3) << 27);
            confExt = 0;
            stream(0, 0,
                   {step8((i / 3) % 33), 8'd255 - step8((i / 3) % 33), step8(i / 99), 8'hff},
                   {step8(i / 99), step8((i / 3) % 33 + 5), 8'd255 - step8(i / 99), 8'h80},
                   32'h0, 32'h0);
        end

        $display("RESULT PASS checks=%0d", checks);
        $finish;
    end
endmodule
