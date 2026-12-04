`timescale 1ns/1ps

// LodCalculator: with no bias and the full level range it must select the
// levels of the previous half-texel table; with a bias and level clamps it
// must select floor(log2(step * 2^b / 1.5)) + 1 clamped to [min, max].  In
// trilinear mode it must give floor(log2(step * 2^b)), the fraction of that
// logarithm in 1/256 and the second-level flag, checked against a model that
// takes the logarithm from real arithmetic.
module lod_calculator_tb;
    reg clock = 0;
    reg resetn = 0;
    reg enable;
    reg trilinear;
    reg m_ready = 1'b1;
    reg advance = 1'b0;
    reg [3:0] min_level, max_level;
    reg [7:0] mantissa;
    reg signed [5:0] exponent;
    reg [3:0] width_log2, height_log2;
    reg s_valid;
    reg [31:0] s_texelS, s_texelT, s_texelSxy, s_texelTxy;
    wire m_valid;
    wire [3:0] m_lod;
    wire [7:0] m_fraction;
    wire m_two;
    integer checks = 0;
    integer errors = 0;

    always #5 clock = ~clock;

    LodCalculator lod (
        .aclk(clock),
        .resetn(resetn),
        .confEnable(enable),
        .confMinLevel(min_level),
        .confMaxLevel(max_level),
        .confBiasMantissa(mantissa),
        .confBiasExponent(exponent),
        .confTrilinear(trilinear),
        .s_ready(),
        .s_valid(s_valid),
        .s_user(1'b0),
        .s_textureSizeWidth(width_log2),
        .s_textureSizeHeight(height_log2),
        .s_texelS(s_texelS),
        .s_texelT(s_texelT),
        .s_texelSxy(s_texelSxy),
        .s_texelTxy(s_texelTxy),
        .m_ready(m_ready),
        .m_valid(m_valid),
        .m_user(),
        .m_lod(m_lod),
        .m_lodFraction(m_fraction),
        .m_lodTwoLevels(m_two),
        .s_lodAdvance(advance)
    );

    function [14:0] magnitude;
        input [31:0] a, b;
        reg [31:0] d;
        begin
            d = a - b;
            magnitude = d[31] ? ~d[14:0] + 1 : d[14:0];
        end
    endfunction

    // The table this tree used before the LOD register: half-texel steps.
    function [3:0] previous_level;
        input [8:0] half_texels;
        begin
            casez (half_texels)
                9'b00000000?: previous_level = 0;
                9'b000000010: previous_level = 0;
                9'b000000011: previous_level = 1;
                9'b00000010?: previous_level = 1;
                9'b00000011?: previous_level = 2;
                9'b0000010??: previous_level = 2;
                9'b0000011??: previous_level = 3;
                9'b000010???: previous_level = 3;
                9'b000011???: previous_level = 4;
                9'b00010????: previous_level = 4;
                9'b00011????: previous_level = 5;
                9'b0010?????: previous_level = 5;
                9'b0011?????: previous_level = 6;
                9'b010??????: previous_level = 6;
                9'b011??????: previous_level = 7;
                9'b10???????: previous_level = 7;
                9'b11???????: previous_level = 8;
            endcase
        end
    endfunction

    // Largest k with step * 2^b >= 1.5 * 2^(k - 1) texels, the step in 2^-15
    // texel and 2^b = 2^exponent * mantissa / 128: step * mantissa * 2^exponent
    // >= 3 * 2^(k + 20).  Plain integer comparison, one k at a time.
    function integer biased_level;
        input integer step, m, e;
        reg [127:0] lhs, rhs;
        integer k, level;
        begin
            level = -1000;
            for (k = -40; k <= 40; k = k + 1) begin
                lhs = step * m;
                rhs = 3;
                if (e >= 0) lhs = lhs << e; else rhs = rhs << (-e);
                if (k + 20 >= 0) rhs = rhs << (k + 20); else lhs = lhs << (-(k + 20));
                if (lhs >= rhs && step != 0) level = k;
            end
            biased_level = level;
        end
    endfunction

    // log2 fraction of the model, in 1/256 at the centre of each of the 128
    // mantissa bins; the first and the last bin snap to a whole level.
    function integer fraction_model;
        input integer j;
        real v;
        begin
            if (j == 0 || j == 127) begin
                fraction_model = 0;
            end else begin
                v = 256.0 * $ln(1.0 + (j + 0.5) / 128.0) / $ln(2.0) + 0.5;
                fraction_model = $rtoi(v);
                if (fraction_model > 255) fraction_model = 255;
            end
        end
    endfunction

    // The trilinear selection of a step in 2^-15 texel: X = step * mantissa,
    // level = floor(log2 X) + carry + e - 22 clamped to [lo, hi], fraction
    // from the seven bits below the leading one.
    task trilinear_model;
        input integer step, m, e, lo, hi;
        input en;
        output integer lod;
        output integer frac;
        output integer two;
        reg [63:0] x, shifted;
        integer p, j, carry, level, k;
        begin
            x = step;
            x = x * m;
            p = 0;
            for (k = 0; k < 40; k = k + 1)
                if (x[k]) p = k;
            shifted = (x << 7) >> p;
            j = shifted[6:0];
            carry = (j == 127) ? 1 : 0;
            level = p + carry + e - 22;
            frac = 0;
            two = 0;
            if (!en || x == 0 || level < lo) begin
                lod = lo;
            end else if (level >= hi) begin
                lod = hi;
            end else begin
                lod = level;
                frac = fraction_model(j);
                two = frac != 0;
            end
        end
    endtask

    task run_one;
        integer step_s, step_t, step, half_s, half_t, half, expected, lo, hi;
        integer expected_frac, expected_two;
        reg [14:0] ds, dt;
        begin
            @(negedge clock);
            s_valid = 1'b1;
            @(negedge clock);
            s_valid = 1'b0;
            while (!m_valid) @(negedge clock);
            ds = magnitude(s_texelS, s_texelSxy);
            dt = magnitude(s_texelT, s_texelTxy);
            step_s = ds << width_log2;
            step_t = dt << height_log2;
            step = step_s > step_t ? step_s : step_t;
            half_s = ds[14:6] >> (8 - width_log2);
            half_t = dt[14:6] >> (8 - height_log2);
            half = half_s > half_t ? half_s : half_t;
            expected_frac = 0;
            expected_two = 0;
            if (trilinear) begin
                trilinear_model(step, mantissa, exponent, min_level, max_level, enable,
                                expected, expected_frac, expected_two);
            end else if (!enable) begin
                expected = min_level;
            end else if (mantissa == 128 && exponent == 0 && min_level == 0 && max_level == 15) begin
                expected = previous_level(half);
            end else begin
                expected = biased_level(step, mantissa, exponent);
                lo = min_level;
                hi = max_level;
                if (expected < lo) expected = lo;
                if (expected > hi) expected = hi;
            end
            if (m_lod !== expected[3:0] || m_fraction !== expected_frac[7:0] ||
                m_two !== expected_two[0]) begin
                if (errors < 20)
                    $display("MISMATCH w=%0d h=%0d step=%0d enable=%0d tri=%0d bias=%0d*2^%0d/128 clamp=%0d..%0d lod=%0d/%0d/%0d expected=%0d/%0d/%0d",
                             width_log2, height_log2, step, enable, trilinear, mantissa, exponent,
                             min_level, max_level, m_lod, m_fraction, m_two,
                             expected, expected_frac, expected_two);
                errors = errors + 1;
            end
            checks = checks + 1;
            // With the output held, an advance pulse steps only the level.
            if (m_two === 1'b1 && (checks % 4) == 0) begin
                m_ready = 1'b0;
                advance = 1'b1;
                @(negedge clock);
                advance = 1'b0;
                if (m_lod !== expected[3:0] + 4'd1 || m_fraction !== expected_frac[7:0] ||
                    m_two !== 1'b1 || !m_valid) begin
                    if (errors < 20)
                        $display("MISMATCH advance lod=%0d/%0d frac=%0d two=%0d", m_lod, expected + 1,
                                 m_fraction, m_two);
                    errors = errors + 1;
                end
                @(negedge clock);
                if (m_lod !== expected[3:0] + 4'd1) begin
                    $display("MISMATCH advance not held lod=%0d", m_lod);
                    errors = errors + 1;
                end
                m_ready = 1'b1;
                checks = checks + 1;
            end
        end
    endtask

    function [31:0] random_step;
        input integer dummy;
        reg [31:0] r;
        begin
            r = $urandom;
            random_step = ($urandom % 2) ? -(r >> ($urandom % 31)) : (r >> ($urandom % 31));
        end
    endfunction

    integer i;
    initial begin
        s_valid = 1'b0;
        enable = 1'b1;
        trilinear = 1'b0;
        min_level = 0; max_level = 15; mantissa = 128; exponent = 0;
        width_log2 = 8; height_log2 = 8;
        s_texelS = 0; s_texelT = 0; s_texelSxy = 0; s_texelTxy = 0;
        repeat (2) @(posedge clock);
        resetn = 1'b1;
        // Previous selection with no bias and no clamps.
        for (i = 0; i < 200000; i = i + 1) begin
            width_log2 = $urandom % 9;
            height_log2 = $urandom % 9;
            enable = ($urandom % 8) != 0;
            s_texelS = $urandom;
            s_texelT = $urandom;
            s_texelSxy = s_texelS + random_step(0);
            s_texelTxy = s_texelT + random_step(0);
            run_one;
        end
        // Bias and clamps.
        for (i = 0; i < 200000; i = i + 1) begin
            width_log2 = $urandom % 9;
            height_log2 = $urandom % 9;
            enable = ($urandom % 8) != 0;
            min_level = $urandom % 10;
            max_level = min_level + ($urandom % (16 - min_level));
            mantissa = 128 + ($urandom % 128);
            exponent = $signed($urandom % 41) - 20;
            s_texelS = $urandom;
            s_texelT = $urandom;
            s_texelSxy = s_texelS + random_step(0);
            s_texelTxy = s_texelT + random_step(0);
            run_one;
        end
        // Trilinear selection: random bias and clamps.
        trilinear = 1'b1;
        for (i = 0; i < 300000; i = i + 1) begin
            width_log2 = $urandom % 9;
            height_log2 = $urandom % 9;
            enable = ($urandom % 8) != 0;
            min_level = $urandom % 10;
            max_level = min_level + ($urandom % (16 - min_level));
            if ($urandom % 4 == 0) begin
                min_level = 0;
                max_level = 15;
            end
            mantissa = 128 + ($urandom % 128);
            exponent = $signed($urandom % 41) - 20;
            s_texelS = $urandom;
            s_texelT = $urandom;
            s_texelSxy = s_texelS + random_step(0);
            s_texelTxy = s_texelT + random_step(0);
            run_one;
        end
        // Trilinear: steps at and next to powers of two, where the fraction
        // is near 0 or 1 and the carry into the next level happens.
        for (i = 0; i < 100000; i = i + 1) begin
            width_log2 = 8;
            height_log2 = 8;
            enable = 1'b1;
            min_level = $urandom % 3;
            max_level = 6 + ($urandom % 10);
            mantissa = ($urandom % 4 == 0) ? 128 + ($urandom % 128) : 128;
            exponent = $signed($urandom % 5) - 2;
            s_texelS = $urandom;
            s_texelT = $urandom;
            s_texelSxy = s_texelS + ((32'd1 << ($urandom % 15)) + $signed($urandom % 7) - 3) * (($urandom % 2) ? 1 : -1);
            s_texelTxy = s_texelT;
            run_one;
        end
        if (errors != 0) begin
            $display("RESULT FAIL checks=%0d errors=%0d", checks, errors);
            $fatal(1);
        end
        $display("RESULT PASS checks=%0d", checks);
        $finish;
    end
endmodule
