`timescale 1ns/1ps

module texenv_modulate_tb;
    reg clock = 0;
    reg resetn = 0;
    reg [31:0] conf;
    reg s_valid;
    reg [31:0] s_texSrcColor;
    reg [31:0] s_primaryColor;
    reg [31:0] s_envColor;
    wire m_valid;
    wire [31:0] m_color;
    integer checks = 0;

    always #5 clock = ~clock;

    TexEnv tex_env (
        .aclk(clock),
        .resetn(resetn),
        .conf(conf),
        .confExt(32'b0),
        .s_ready(),
        .s_valid(s_valid),
        .s_user(1'b0),
        .s_previousColor(s_primaryColor),
        .s_texSrcColor(s_texSrcColor),
        .s_primaryColor(s_primaryColor),
        .s_envColor(s_envColor),
        .m_ready(1'b1),
        .m_valid(m_valid),
        .m_user(),
        .m_color(m_color)
    );

    task drive_combiner;
        input [31:0] config_word, texel, primary, constant_color;
        begin
            @(negedge clock);
            while (m_valid) @(negedge clock);
            conf = config_word;
            s_texSrcColor = texel;
            s_primaryColor = primary;
            s_envColor = constant_color;
            s_valid = 1'b1;
            @(negedge clock);
            s_valid = 1'b0;
            while (!m_valid) @(negedge clock);
        end
    endtask

    task check_combiner;
        input [31:0] config_word, texel, primary, constant_color, expected;
        begin
            drive_combiner(config_word, texel, primary, constant_color);
            if (m_color !== expected) begin
                $display("MISMATCH conf=%08x texel=%08x actual=%08x expected=%08x",
                         config_word, texel, m_color, expected);
                $fatal(1);
            end
            checks = checks + 1;
        end
    endtask

    task check_modulate_white;
        input [31:0] texel;
        begin
            check_combiner(32'h00288201, texel, 32'hffffffff, 32'b0, texel);
        end
    endtask

    initial begin
        /* RGB/alpha MODULATE, texture x primary, SRC_COLOR/SRC_ALPHA. */
        s_envColor = 32'b0;
        s_valid = 1'b0;
        s_texSrcColor = 32'b0;
        s_primaryColor = 32'b0;
        repeat (2) @(posedge clock);
        resetn = 1'b1;
        check_modulate_white(32'ha07040ff);
        check_modulate_white(32'h000000ff);
        check_modulate_white(32'hffffffff);
        /* Captured words from test_gl13_combine_routing. */
        check_combiner(32'h49280205, 32'haa8844dd, 32'h3c2814ff, 32'hee22aaff, 32'hdcc06088);
        check_combiner(32'h00280244, 32'haa8844dd, 32'h3c2814ff, 32'hee22aaff, 32'hd62396dd);
        $display("RESULT PASS checks=%0d", checks);
        $finish;
    end
endmodule
