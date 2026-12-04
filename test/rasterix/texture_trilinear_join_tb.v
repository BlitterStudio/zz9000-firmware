`timescale 1ns/1ps

// TextureTrilinearJoin under random back-pressure and bubbles: a single token
// passes unchanged, a first token produces no output, and the second token
// outputs first + (second - first) * f / 256 per channel, rounded half up as
// the CPU renderer's mix_texel.
module texture_trilinear_join_tb;
    localparam FRAGMENTS = 200000;
    localparam MAX_TOKENS = FRAGMENTS * 5 + 64;

    reg clock = 0;
    reg resetn = 0;
    reg s_valid;
    reg [1:0] s_kind;
    reg [7:0] s_fraction;
    reg [31:0] s_texel;
    reg m_ready;
    wire s_ready;
    wire m_valid;
    wire [31:0] m_texel;

    reg        tok_valid [0:MAX_TOKENS - 1];
    reg [1:0]  tok_kind [0:MAX_TOKENS - 1];
    reg [7:0]  tok_fraction [0:MAX_TOKENS - 1];
    reg [31:0] tok_texel [0:MAX_TOKENS - 1];
    reg [31:0] exp_texel [0:FRAGMENTS - 1];
    integer tokens = 0;
    integer expected = 0;
    integer next_token = 0;
    integer next_output = 0;
    integer checks = 0;
    integer errors = 0;

    always #5 clock = ~clock;

    TextureTrilinearJoin dut (
        .aclk(clock),
        .resetn(resetn),
        .s_ready(s_ready),
        .s_valid(s_valid),
        .s_kind(s_kind),
        .s_fraction(s_fraction),
        .s_texel(s_texel),
        .m_ready(m_ready),
        .m_valid(m_valid),
        .m_texel(m_texel)
    );

    // Integer mix: a + (b - a) * f / 256 rounded half up.
    function [7:0] mix;
        input integer a, b, f;
        integer v;
        begin
            v = (a * 256 + (b - a) * f + 128) / 256;
            mix = v;
        end
    endfunction

    function [31:0] mix_pixel;
        input [31:0] a, b;
        input [7:0] f;
        begin
            mix_pixel = { mix(a[31:24], b[31:24], f), mix(a[23:16], b[23:16], f),
                          mix(a[15:8], b[15:8], f), mix(a[7:0], b[7:0], f) };
        end
    endfunction

    integer i, bubbles;
    reg [31:0] first_texel, second_texel, single_texel;
    reg [7:0] fraction;
    reg [3:0] corner;

    // The stream: bubbles with garbage kinds, single tokens, and first/second
    // pairs back to back.  Texels hit the corners 0 and 255 now and then.
    function [31:0] random_texel;
        input integer dummy;
        integer c;
        reg [31:0] t;
        begin
            t = $urandom;
            for (c = 0; c < 4; c = c + 1)
                if ($urandom % 6 == 0)
                    t[c * 8 +: 8] = ($urandom % 2) ? 8'hff : 8'h00;
            random_texel = t;
        end
    endfunction

    initial begin
        for (i = 0; i < FRAGMENTS; i = i + 1) begin
            bubbles = ($urandom % 3 == 0) ? 1 + ($urandom % 3) : 0;
            while (bubbles > 0) begin
                tok_valid[tokens] = 1'b0;
                tok_kind[tokens] = $urandom;
                tok_fraction[tokens] = $urandom;
                tok_texel[tokens] = $urandom;
                tokens = tokens + 1;
                bubbles = bubbles - 1;
            end
            if ($urandom % 3 == 0) begin
                single_texel = random_texel(0);
                tok_valid[tokens] = 1'b1;
                tok_kind[tokens] = 2'b00;
                tok_fraction[tokens] = $urandom;
                tok_texel[tokens] = single_texel;
                tokens = tokens + 1;
                exp_texel[expected] = single_texel;
            end else begin
                first_texel = random_texel(0);
                second_texel = random_texel(0);
                fraction = ($urandom % 8 == 0) ? (($urandom % 2) ? 8'd255 : 8'd1) : $urandom;
                tok_valid[tokens] = 1'b1;
                tok_kind[tokens] = 2'b01;
                tok_fraction[tokens] = $urandom;
                tok_texel[tokens] = first_texel;
                tokens = tokens + 1;
                tok_valid[tokens] = 1'b1;
                tok_kind[tokens] = 2'b10;
                tok_fraction[tokens] = fraction;
                tok_texel[tokens] = second_texel;
                tokens = tokens + 1;
                exp_texel[expected] = mix_pixel(first_texel, second_texel, fraction);
            end
            expected = expected + 1;
        end
        // Flush: bubbles after the last token.
        for (i = 0; i < 8; i = i + 1) begin
            tok_valid[tokens] = 1'b0;
            tok_kind[tokens] = 2'b00;
            tok_fraction[tokens] = 0;
            tok_texel[tokens] = 0;
            tokens = tokens + 1;
        end
    end

    // Drive on the falling edge; a token moves on when the join is ready.
    always @(negedge clock) begin
        if (resetn) begin
            m_ready <= ($urandom % 4) != 0;
            if (next_token < tokens) begin
                s_valid <= tok_valid[next_token];
                s_kind <= tok_kind[next_token];
                s_fraction <= tok_fraction[next_token];
                s_texel <= tok_texel[next_token];
            end else begin
                s_valid <= 1'b0;
            end
        end
    end

    always @(posedge clock) begin
        if (resetn) begin
            // Output consumed by the next stage in this cycle.
            if (m_ready && m_valid) begin
                if (next_output >= expected || m_texel !== exp_texel[next_output]) begin
                    if (errors < 20)
                        $display("MISMATCH output=%0d texel=%h/%h", next_output, m_texel,
                                 exp_texel[next_output]);
                    errors = errors + 1;
                end
                checks = checks + 1;
                next_output = next_output + 1;
            end
            if (s_ready && next_token < tokens)
                next_token = next_token + 1;
        end
    end

    initial begin
        m_ready = 1'b0;
        s_valid = 1'b0;
        s_kind = 2'b00;
        s_fraction = 8'd0;
        s_texel = 32'd0;
        repeat (3) @(posedge clock);
        resetn = 1'b1;
        wait (next_output == expected || errors > 100);
        repeat (4) @(posedge clock);
        if (errors != 0 || checks != FRAGMENTS) begin
            $display("RESULT FAIL checks=%0d errors=%0d", checks, errors);
            $fatal(1);
        end
        $display("RESULT PASS checks=%0d", checks);
        $finish;
    end
endmodule
