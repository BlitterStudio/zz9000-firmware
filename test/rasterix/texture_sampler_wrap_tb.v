`timescale 1ns/1ps

// TextureSampler wrap modes against GL's texel-index rules: repeat, clamp to
// edge, mirrored repeat and clamp to border, for nearest (one tap) and linear
// (four taps) addressing, at level 0 and at smaller mip levels.
module texture_sampler_wrap_tb;
    localparam MODE_REPEAT = 0;
    localparam MODE_EDGE = 1;
    localparam MODE_MIRROR = 2;
    localparam MODE_BORDER = 3;

    reg clock = 0;
    reg resetn = 0;
    reg [3:0] width_log2;
    reg [3:0] height_log2;
    reg half_pixel;
    reg s_valid;
    reg [31:0] s_texelS;
    reg [31:0] s_texelT;
    reg clamp_s, clamp_t, mirror_s, mirror_t, border_s, border_t;
    reg [3:0] lod;
    wire m_valid;
    wire [16:0] addr00, addr01, addr10, addr11;
    wire [3:0] border;
    integer checks = 0;
    integer errors = 0;

    always #5 clock = ~clock;

    TextureSampler sampler (
        .aclk(clock),
        .resetn(resetn),
        .textureSizeWidth(width_log2),
        .textureSizeHeight(height_log2),
        .enableHalfPixelOffset(half_pixel),
        .texelAddr00(addr00),
        .texelAddr01(addr01),
        .texelAddr10(addr10),
        .texelAddr11(addr11),
        .texelBorder(border),
        .s_valid(s_valid),
        .s_ready(),
        .s_user(1'b0),
        .s_texelS(s_texelS),
        .s_texelT(s_texelT),
        .s_clampS(clamp_s),
        .s_clampT(clamp_t),
        .s_mirrorS(mirror_s),
        .s_mirrorT(mirror_t),
        .s_borderS(border_s),
        .s_borderT(border_t),
        .s_textureLod(lod),
        .m_valid(m_valid),
        .m_ready(1'b1),
        .m_user(),
        .m_texelSubCoordS(),
        .m_texelSubCoordT()
    );

    // Unwrapped texel index of tap 0 for a coordinate in 2^-15 units on an
    // axis of 2^size texels: floor(u * n - 1/2) for linear, floor(u * n) for
    // nearest.  Tap 1 is the next index.
    function integer tap_index;
        input integer coord;
        input integer size;
        input integer linear;
        reg signed [63:0] scaled;
        begin
            scaled = $signed(coord) * (64'sd1 <<< size);
            if (linear)
                scaled = scaled - 64'sd16384;
            tap_index = scaled >>> 15;
        end
    endfunction

    function integer wrap_index;
        input integer index;
        input integer size;
        input integer mode;
        integer n, m;
        begin
            n = 1 << size;
            case (mode)
                MODE_REPEAT: wrap_index = index & (n - 1);
                MODE_MIRROR: begin
                    m = index & (2 * n - 1);
                    wrap_index = (m < n) ? m : 2 * n - 1 - m;
                end
                default: wrap_index = index < 0 ? 0 : (index >= n ? n - 1 : index);
            endcase
        end
    endfunction

    function integer outside;
        input integer index;
        input integer size;
        input integer mode;
        begin
            outside = (mode == MODE_BORDER) && (index < 0 || index >= (1 << size));
        end
    endfunction

    function integer level_offset;
        input integer w;
        input integer h;
        input integer level;
        integer k, a, b;
        begin
            level_offset = 0;
            for (k = 0; k < level; k = k + 1) begin
                a = (w > k) ? w - k : 0;
                b = (h > k) ? h - k : 0;
                level_offset = level_offset + ((1 << a) << b);
            end
        end
    endfunction

    task check_tap;
        input [16:0] actual_addr;
        input actual_border;
        input integer u_index, v_index, w, h, mode_s, mode_t, offset;
        input [8*4-1:0] name;
        input integer coord_s, coord_t;
        integer expected_border, expected_addr;
        begin
            expected_border = outside(u_index, w, mode_s) || outside(v_index, h, mode_t);
            expected_addr = offset + ((wrap_index(v_index, h, mode_t) << w) | wrap_index(u_index, w, mode_s));
            if (actual_border !== expected_border[0] ||
                (!expected_border && actual_addr !== expected_addr[16:0])) begin
                if (errors < 20)
                    $display("MISMATCH tap=%s w=%0d h=%0d lod=%0d linear=%0d modes=%0d/%0d s=%0d t=%0d border=%0d/%0d addr=%0d/%0d",
                             name, width_log2, height_log2, lod, half_pixel, mode_s, mode_t,
                             coord_s, coord_t, actual_border, expected_border, actual_addr, expected_addr);
                errors = errors + 1;
            end
            checks = checks + 1;
        end
    endtask

    task sample;
        input integer coord_s, coord_t, mode_s, mode_t;
        integer w, h, u0, v0, offset;
        begin
            @(negedge clock);
            s_texelS = coord_s;
            s_texelT = coord_t;
            clamp_s = mode_s == MODE_EDGE || mode_s == MODE_BORDER;
            clamp_t = mode_t == MODE_EDGE || mode_t == MODE_BORDER;
            mirror_s = mode_s == MODE_MIRROR;
            mirror_t = mode_t == MODE_MIRROR;
            border_s = mode_s == MODE_BORDER;
            border_t = mode_t == MODE_BORDER;
            s_valid = 1'b1;
            @(negedge clock);
            s_valid = 1'b0;
            while (!m_valid) @(negedge clock);
            w = (lod < width_log2) ? width_log2 - lod : 0;
            h = (lod < height_log2) ? height_log2 - lod : 0;
            offset = level_offset(width_log2, height_log2, lod);
            u0 = tap_index(coord_s, w, half_pixel);
            v0 = tap_index(coord_t, h, half_pixel);
            check_tap(addr00, border[0], u0, v0, w, h, mode_s, mode_t, offset, "00", coord_s, coord_t);
            if (half_pixel) begin
                check_tap(addr01, border[1], u0 + 1, v0, w, h, mode_s, mode_t, offset, "01", coord_s, coord_t);
                check_tap(addr10, border[2], u0, v0 + 1, w, h, mode_s, mode_t, offset, "10", coord_s, coord_t);
                check_tap(addr11, border[3], u0 + 1, v0 + 1, w, h, mode_s, mode_t, offset, "11", coord_s, coord_t);
            end
        end
    endtask

    // Coordinates in [-3, 3) and the texel edges of both axes near the
    // period boundaries, where mirroring and border decisions change.
    task sweep;
        input integer mode_s, mode_t;
        integer i, k, w, h, edge_s, edge_t;
        begin
            w = (lod < width_log2) ? width_log2 - lod : 0;
            h = (lod < height_log2) ? height_log2 - lod : 0;
            for (i = 0; i < 200; i = i + 1)
                sample($signed($urandom % (6 << 15)) - (3 << 15),
                       $signed($urandom % (6 << 15)) - (3 << 15), mode_s, mode_t);
            for (k = -2; k <= 2; k = k + 1) begin
                for (i = -1; i <= 1; i = i + 1) begin
                    edge_s = (k << 15) + ((half_pixel ? 16384 : 0) >>> w) + i;
                    edge_t = (k << 15) + ((half_pixel ? 16384 : 0) >>> h) + i;
                    sample(edge_s, edge_t, mode_s, mode_t);
                    sample(edge_s - (32768 >>> w), (k << 15) - (32768 >>> h) + i, mode_s, mode_t);
                end
            end
        end
    endtask

    integer ms, mt, size_s, size_t, level, linear;
    initial begin
        s_valid = 1'b0;
        s_texelS = 0;
        s_texelT = 0;
        clamp_s = 0; clamp_t = 0; mirror_s = 0; mirror_t = 0; border_s = 0; border_t = 0;
        lod = 0;
        width_log2 = 3;
        height_log2 = 3;
        half_pixel = 0;
        repeat (2) @(posedge clock);
        resetn = 1'b1;
        for (linear = 0; linear < 2; linear = linear + 1)
            for (size_s = 1; size_s <= 8; size_s = size_s + 1)
                for (size_t = 1; size_t <= 8; size_t = size_t + 3)
                    for (level = 0; level < 3; level = level + 1)
                        if (level < size_s && level < size_t) begin
                            half_pixel = linear;
                            width_log2 = size_s;
                            height_log2 = size_t;
                            lod = level;
                            for (ms = 0; ms < 4; ms = ms + 1)
                                for (mt = 0; mt < 4; mt = mt + 1)
                                    sweep(ms, mt);
                        end
        if (errors != 0) begin
            $display("RESULT FAIL checks=%0d errors=%0d", checks, errors);
            $fatal(1);
        end
        $display("RESULT PASS checks=%0d", checks);
        $finish;
    end
endmodule
