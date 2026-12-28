`timescale 1ns/1ps

// ColorBlender against an integer model of every valid factor pair under
// ADD, SUBTRACT and REVERSE_SUBTRACT, and of MIN, MAX and blending off.
// Fragments stream with random clock-enable gaps; the configuration changes
// only after the pipeline has drained, as the command parser guarantees.
module color_blender_tb;
    localparam DEPTH = 3;
    localparam FRAGMENTS = 160;

    reg clock = 0;
    reg ce = 0;
    reg [3:0] sfactor = 0;
    reg [3:0] dfactor = 0;
    reg [2:0] equation = 0;
    reg enable = 0;
    reg [31:0] source = 0;
    reg [31:0] destination = 0;
    wire [31:0] color;

    reg [31:0] expected [0:DEPTH];
    reg        live [0:DEPTH];
    integer checks = 0;
    integer failures = 0;
    integer failures_by_equation [0:7];
    integer seed = 1405;
    integer i, s, d, e, n;

    always #5 clock = ~clock;

    ColorBlender #(
        .SUB_PIXEL_WIDTH(8),
        .SUB_PIXEL_CALC_PRECISION(8)
    ) dut (
        .aclk(clock),
        .resetn(1'b1),
        .ce(ce),
        .funcSFactor(sfactor),
        .funcDFactor(dfactor),
        .funcEquation(equation),
        .confEnable(enable),
        .sourceColor(source),
        .destColor(destination),
        .color(color)
    );

    // Byte k of a colour: 3 red, 2 green, 1 blue, 0 alpha.
    function integer channel;
        input [31:0] value;
        input integer k;
        channel = (value >> (8 * k)) & 255;
    endfunction

    function integer source_factor;
        input integer f, k;
        input [31:0] src, dst;
        integer as, ad;
        begin
            as = channel(src, 0);
            ad = channel(dst, 0);
            case (f)
                0: source_factor = 0;
                1: source_factor = 255;
                2: source_factor = channel(dst, k);
                4: source_factor = 255 - channel(dst, k);
                6: source_factor = as;
                7: source_factor = 255 - as;
                8: source_factor = ad;
                9: source_factor = 255 - ad;
                default: source_factor = (k == 0) ? 255 : ((as < 255 - ad) ? as : 255 - ad);
            endcase
        end
    endfunction

    function integer destination_factor;
        input integer f, k;
        input [31:0] src, dst;
        case (f)
            0: destination_factor = 0;
            1: destination_factor = 255;
            3: destination_factor = channel(src, k);
            5: destination_factor = 255 - channel(src, k);
            6: destination_factor = channel(src, 0);
            7: destination_factor = 255 - channel(src, 0);
            8: destination_factor = channel(dst, 0);
            default: destination_factor = 255 - channel(dst, 0);
        endcase
    endfunction

    function [31:0] model;
        input integer sf_code, df_code, eq, on;
        input [31:0] src, dst;
        integer k, sv, dv, st, dt, r;
        begin
            model = 0;
            for (k = 0; k < 4; k = k + 1) begin
                sv = channel(src, k);
                dv = channel(dst, k);
                st = sv * source_factor(sf_code, k, src, dst);
                dt = dv * destination_factor(df_code, k, src, dst);
                case (eq)
                    1: r = (dt > st) ? 0 : (st - dt + 255) >> 8;
                    2: r = (st > dt) ? 0 : (dt - st + 255) >> 8;
                    3: r = (sv < dv) ? sv : dv;
                    4: r = (sv > dv) ? sv : dv;
                    default: r = (st + dt + 255 >= 65536) ? 255 : (st + dt + 255) >> 8;
                endcase
                if (!on)
                    r = sv;
                model = model | (r << (8 * k));
            end
        end
    endfunction

    function [31:0] random_color;
        input integer kind;
        integer r;
        begin
            r = $random(seed);
            case (kind % 4)
                0: random_color = r;
                // Channels at 0, 1, 254 and 255, where the clamps and the
                // saturation act.
                1: random_color = {r[1] ? 8'hff : 8'h00, r[3] ? 8'hfe : 8'h01,
                                   r[5] ? 8'hff : 8'h01, r[7] ? 8'h00 : 8'hfe};
                2: random_color = r & 32'h0f0f0f0f;
                default: random_color = r | 32'hf0f0f0f0;
            endcase
        end
    endfunction

    // One clock edge: the pipeline advances when ce is set.
    task step;
        input on;
        input [31:0] src, dst, want;
        input integer track;
        integer j;
        begin
            ce = on;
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
                live[0] = track;
                if (live[DEPTH - 1]) begin
                    checks = checks + 1;
                    if (color !== expected[DEPTH - 1]) begin
                        failures = failures + 1;
                        failures_by_equation[enable ? equation : 0] =
                            failures_by_equation[enable ? equation : 0] + 1;
                        if (failures <= 20)
                            $display("MISMATCH s=%0d d=%0d eq=%0d en=%0d got=%08x expected=%08x",
                                     sfactor, dfactor, equation, enable, color, expected[DEPTH - 1]);
                    end
                end
            end
        end
    endtask

    // A colour taken at enabled edge t shows at the output after edge t + 2,
    // where the shift above has moved it to index DEPTH - 1.
    task run_config;
        input integer sf_code, df_code, eq, on;
        integer f;
        reg [31:0] src, dst;
        begin
            sfactor = sf_code;
            dfactor = df_code;
            equation = eq;
            enable = on;
            for (f = 0; f < FRAGMENTS; f = f + 1) begin
                src = random_color(f);
                dst = random_color(f + ($random(seed) & 3));
                if (($random(seed) & 7) == 0)
                    step(0, 0, 0, 0, 0);
                step(1, src, dst, model(sf_code, df_code, eq, on, src, dst), 1);
            end
            for (f = 0; f <= DEPTH; f = f + 1)
                step(1, 0, 0, 0, 0);
        end
    endtask

    integer sources [0:8];
    integer dests [0:7];

    initial begin
        sources[0] = 0; sources[1] = 1; sources[2] = 2; sources[3] = 4; sources[4] = 6;
        sources[5] = 7; sources[6] = 8; sources[7] = 9; sources[8] = 10;
        dests[0] = 0; dests[1] = 1; dests[2] = 3; dests[3] = 5; dests[4] = 6;
        dests[5] = 7; dests[6] = 8; dests[7] = 9;
        for (i = 0; i <= DEPTH; i = i + 1)
            live[i] = 0;
        for (i = 0; i < 8; i = i + 1)
            failures_by_equation[i] = 0;
        repeat (4) step(1, 0, 0, 0, 0);
        for (e = 0; e < 3; e = e + 1)
            for (s = 0; s < 9; s = s + 1)
                for (d = 0; d < 8; d = d + 1)
                    run_config(sources[s], dests[d], e, 1);
        // MIN and MAX ignore the factors; equations 5 to 7 add.
        for (n = 0; n < 8; n = n + 1) begin
            run_config(sources[n], dests[n], 3, 1);
            run_config(sources[8 - n], dests[n], 4, 1);
            run_config(sources[n], dests[7 - n], 5 + (n % 3), 1);
            run_config(sources[n], dests[n], n % 5, 0);
        end
        if (failures == 0)
            $display("RESULT PASS checks=%0d", checks);
        else begin
            for (i = 0; i < 8; i = i + 1)
                $display("FAILURES equation=%0d count=%0d", i, failures_by_equation[i]);
            $display("RESULT FAIL failures=%0d checks=%0d", failures, checks);
        end
        $finish;
    end
endmodule
