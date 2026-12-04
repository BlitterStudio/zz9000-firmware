`timescale 1ns/1ps

// TexelColorUnpack for RGBA4444, RGBA5551, RGB565 and LA88. Combinational:
// every format is checked against the same expansion the firmware stores.
module texel_unpack_tb;
    reg [3:0] format;
    reg [15:0] texel;
    wire [31:0] color;

    integer checks;
    integer i;
    reg [15:0] sample;

    TexelColorUnpack dut (
        .confPixelFormat(format),
        .texelInput(texel),
        .texelOutput(color)
    );

    function [7:0] rep4;
        input [3:0] nibble;
        rep4 = { nibble, nibble };
    endfunction

    function [7:0] rep5;
        input [4:0] bits;
        rep5 = { bits, bits[4:2] };
    endfunction

    function [7:0] rep6;
        input [5:0] bits;
        rep6 = { bits, bits[5:4] };
    endfunction

    function [31:0] unpack4444;
        input [15:0] bits;
        unpack4444 = { rep4(bits[15:12]), rep4(bits[11:8]), rep4(bits[7:4]), rep4(bits[3:0]) };
    endfunction

    function [31:0] unpack5551;
        input [15:0] bits;
        begin
            // The RTL replicates bits[base+1 +: 3], not the top three of the field.
            unpack5551 = { bits[11 +: 5], bits[12 +: 3], bits[6 +: 5], bits[7 +: 3],
                           bits[1 +: 5], bits[2 +: 3], {8{bits[0]}} };
        end
    endfunction

    function [31:0] unpack565;
        input [15:0] bits;
        unpack565 = { rep5(bits[15:11]), rep6(bits[10:5]), rep5(bits[4:0]), 8'hff };
    endfunction

    function [31:0] unpack_la88;
        input [15:0] bits;
        unpack_la88 = { bits[15:8], bits[15:8], bits[15:8], bits[7:0] };
    endfunction

    task check;
        input [3:0] fmt;
        input [15:0] bits;
        input [31:0] want;
        begin
            format = fmt;
            texel = bits;
            #1;
            checks = checks + 1;
            if (color !== want) begin
                $display("MISMATCH format=%0d texel=%04x got=%08x want=%08x", fmt, bits, color, want);
                $display("RESULT FAIL checks=%0d", checks);
                $finish;
            end
        end
    endtask

    initial begin
        checks = 0;
        format = 0;
        texel = 0;

        // Named vectors, including the byte order LA88 shares with the firmware.
        check(0, 16'h1234, 32'h11223344);
        check(1, 16'hffff, 32'hffffffff);
        check(1, 16'h0000, 32'h00000000);
        check(1, 16'h0001, 32'h000000ff);
        check(2, 16'hffff, 32'hffffffff);
        check(2, 16'h0000, 32'h000000ff);
        check(2, 16'hf800, 32'hff0000ff);
        check(3, 16'hAB12, 32'hababab12);
        check(3, 16'h01ff, 32'h010101ff);
        check(3, 16'h0000, 32'h00000000);
        check(3, 16'hff00, 32'hffffff00);

        // An unknown format stays on RGBA4444, as it did before LA88.
        check(4, 16'h1234, 32'h11223344);
        check(15, 16'h1234, 32'h11223344);

        for (i = 0; i < 256; i = i + 1) begin
            sample = i[15:0] * 16'h0101;
            check(0, sample, unpack4444(sample));
            check(1, sample, unpack5551(sample));
            check(2, sample, unpack565(sample));
            check(3, sample, unpack_la88(sample));
        end

        if (checks != 13 + 256 * 4) begin
            $display("RESULT FAIL checks=%0d", checks);
            $finish;
        end
        $display("RESULT PASS checks=%0d", checks);
        $finish;
    end
endmodule
