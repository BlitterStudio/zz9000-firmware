`timescale 1ns/1ps
/* Integration coverage for the real sampler, input RGB registers, control
 * handshake, recovery gate, two-field line-class hysteresis and frozen
 * raw calibration memory.
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
module videocap_recovery_tb;
    reg cap_clk = 0, axi_clk = 0;
    reg cap_clock_enabled = 1;
    real cap_half_period = 17.621;
    reg cap_reset = 1, axi_resetn = 0;
    reg hsync = 1, vsync = 1, grid_ref = 0;
    reg [23:0] pins = 0;
    reg cal_arm = 0;
    reg [9:0] cal_address = 0;
    reg [3:0] cal_metadata_address = 0;
    wire [31:0] cal_status, cal_data, cal_geometry;
    wire [31:0] cal_metadata_data;
    wire [31:0] live_effective_crop;
    wire capture_ready, line_toggle, anchor_toggle;
    wire [10:0] cap_x, cap_y;
    wire cap_ntsc, cap_interlace;
    wire cap_doubled, cap_short;
    reg request_event = 0;
    reg [31:0] request_raw = 0;
    wire control_send, control_received, control_busy, applied_valid;
    wire [28:0] control_payload;
    wire [31:0] applied_raw;
    integer checks = 0, failures = 0, line_events = 0, anchor_events = 0;
    reg last_line = 0, last_anchor = 0;
    integer old_lines, old_anchors;
    reg [31:0] frozen_status, frozen_geometry;
    reg [31:0] frozen_metadata [0:11];

    always begin
        #(cap_half_period);
        if (cap_clock_enabled) cap_clk = ~cap_clk;
        else cap_clk = 0;
    end
    always #5.003 axi_clk = ~axi_clk;

    videocap_control_source #(.FULLRATE(1)) control (
        .source_clk(axi_clk), .request_event(request_event),
        .request_raw(request_raw), .request_token_valid(1'b1),
        .control_received(control_received), .control_send(control_send),
        .control_payload(control_payload), .busy(control_busy),
        .applied_valid(applied_valid), .applied_raw(applied_raw)
    );

    videocap_sampler #(.BUF_DEPTH(2048), .RGB_MODE(0),
        .CSYNC_VSYNC(0), .FULLRATE(1)) dut (
        .cap_clk(cap_clk), .cap_reset(cap_reset), .capture_ready(capture_ready),
        .vcap_vsync(vsync), .vcap_hsync(hsync), .vcap_r(pins[23:16]),
        .vcap_g(pins[15:8]), .vcap_b(pins[7:0]), .grid_ref(grid_ref),
        .ctl_send(control_send), .ctl_payload(control_payload),
        .ctl_received(control_received), .ctl_read_full_width(applied_raw[2]),
        .live_effective_crop(live_effective_crop),
        .cap_x(cap_x), .cap_y(cap_y), .cap_ntsc(cap_ntsc),
        .cap_interlace(cap_interlace),
        .cap_doubled(cap_doubled), .cap_short(cap_short),
        .cap_line_toggle(line_toggle),
        .cap_frame_anchor_toggle(anchor_toggle),
        .probe_arm_toggle(1'b0), .probe_precrop_raddr(6'd0),
        .axi_clk(axi_clk), .axi_resetn(axi_resetn), .cal_arm(cal_arm),
        .cal_address(cal_address), .cal_status(cal_status), .cal_data(cal_data),
        .cal_metadata_address(cal_metadata_address),
        .cal_metadata_data(cal_metadata_data),
        .cal_geometry(cal_geometry), .buf_rbank(1'b0), .buf_raddr(12'd0)
    );

    task require;
        input condition;
        input [767:0] description;
        begin
            checks = checks + 1;
            if (condition !== 1'b1) begin
                failures = failures + 1;
                if (failures < 24)
                    $display("MISMATCH %0s at %0t status=%08x geometry=%08x",
                        description, $time, cal_status, cal_geometry);
            end
        end
    endtask

    /* Every pixel changes all channels and line/field identity matters.
     * This oracle is based on driven pins, not the sampler's rgbin signal. */
    function [23:0] pixel;
        input integer x, line_number, seed;
        reg [7:0] r, g, b;
        begin
            r = x * 197 + seed;
            g = (x * 53) ^ (line_number * 7) ^ (seed * 3);
            b = (x >> 3) ^ (line_number * 19) ^ (seed * 11);
            pixel = {r, g, b};
        end
    endfunction

    /* Each high-sync pixel is stable for half a clock before capture. The
     * six-sample HSYNC decode plus reset-free one-clock IOB RGB register
     * gives raw sample 0 the pin value at high-sync pixel 4. This explicit
     * four-pixel offset is independent of crop/filter/full-width selection. */
    localparam integer INPUT_OFFSET = 4;
    /* drive_line is the 15 kHz line, 1816 clocks with the sync pulse
     * ending at clock 67; drive_line_n is the same line at any length. */
    task drive_line_n;
        input integer line_number, seed, clks;
        integer x;
        begin
            for (x = 0; x < clks; x = x + 1) begin
                @(negedge cap_clk);
                hsync = x >= 67;
                pins = pixel(x - 67, line_number, seed);
                grid_ref = ((x % 4) == 0);
                @(posedge cap_clk);
            end
            #0.001;
        end
    endtask
    task drive_line;
        input integer line_number, seed;
        begin
            drive_line_n(line_number, seed, 1816);
        end
    endtask

    /* A field begins with VSYNC falling and stays low for its first two
     * lines; begin_field_n drives that start so the class the field runs
     * with can be read before the field is complete. */
    task begin_field_n;
        input integer seed, clks;
        begin
            /* Allow the old high VSYNC state to settle, even after reset. */
            vsync = 1;
            repeat (12) @(negedge cap_clk);
            vsync = 0;
            drive_line_n(0, seed, clks);
            drive_line_n(1, seed, clks);
            vsync = 1;
        end
    endtask
    task rest_of_field_n;
        input integer lines, seed, clks;
        integer y;
        begin
            for (y = 2; y < lines; y = y + 1)
                drive_line_n(y, seed, clks);
        end
    endtask
    task drive_field_n;
        input integer lines, seed, clks;
        begin
            begin_field_n(seed, clks);
            rest_of_field_n(lines, seed, clks);
        end
    endtask
    task drive_field;
        input integer lines, seed;
        begin
            drive_field_n(lines, seed, 1816);
        end
    endtask

    always @(posedge cap_clk) begin
        #0.001;
        if (line_toggle != last_line) begin
            require(capture_ready, "no completed-line event while capture is recovering");
            line_events = line_events + 1;
            last_line = line_toggle;
        end
        if (anchor_toggle != last_anchor) begin
            require(capture_ready, "no frame-anchor event while capture is recovering");
            anchor_events = anchor_events + 1;
            last_anchor = anchor_toggle;
        end
    end

    task request_config;
        input integer h, v;
        input full_width;
        input [1:0] sample_mode;
        begin
            @(negedge axi_clk);
            request_raw = (v << 16) | (h << 4) | (full_width << 2) | sample_mode;
            request_event = 1;
            @(negedge axi_clk);
            request_event = 0;
            repeat (20) @(posedge axi_clk);
            #0.001;
            require(control_busy, "configuration request remains pending until a field boundary");
        end
    endtask

    task check_config;
        input integer h, v;
        input full_width;
        input [1:0] sample_mode;
        integer tries;
        begin
            tries = 0;
            while (control_busy && tries < 200) begin
                @(posedge axi_clk);
                tries = tries + 1;
            end
            #0.001;
            require(!control_busy && applied_valid, "configuration handshake completes after recovery boundary");
            require(applied_raw == ((v << 16) | (h << 4) | (full_width << 2) | sample_mode),
                "acknowledged control retains crop, width and sampling mode");
            require(live_effective_crop == ((v << 16) | h), "effective crop readback survives recovery");
        end
    endtask

    task arm;
        integer tries;
        begin
            @(negedge axi_clk);
            cal_arm = ~cal_arm;
            @(posedge axi_clk); #0.001;
            require(cal_status[1:0] == 2'b10, "new arm invalidates frozen data immediately");
            tries = 0;
            while (cal_status[2] !== cal_arm && tries < 200) begin
                @(posedge axi_clk); #0.001;
                tries = tries + 1;
            end
            require(cal_status[2] === cal_arm, "arm crosses the actual sampler capture domain");
        end
    endtask

    task check_snapshot;
        input integer h, v, seed;
        input ntsc;
        input full_width;
        input [1:0] sample_mode;
        integer tries, index, row, word_index, x, y;
        reg [31:0] expected, identity, timing, row_context;
        reg [15:0] first_timestamp;
        begin
            tries = 0;
            while (!cal_status[0] && tries < 200) begin
                @(posedge axi_clk); #0.001;
                tries = tries + 1;
            end
            require(cal_status[2:0] == {cal_arm, 2'b01}, "snapshot completed with current arm acknowledgement");
            require(cal_status[31:16] != 0, "snapshot identifies a completed source field");
            require(cal_status[5:3] == {ntsc, 2'b00}, "progressive PAL/NTSC telemetry matches source");
            require(cal_geometry == ((v << 12) | h), "snapshot contains applied raw crop geometry");
            first_timestamp = 0;
            for (row = 0; row < 4; row = row + 1) begin
                word_index = row * 3;
                @(negedge axi_clk); cal_metadata_address = word_index;
                @(posedge axi_clk); #0.001; identity = cal_metadata_data;
                @(negedge axi_clk); cal_metadata_address = word_index + 1;
                @(posedge axi_clk); #0.001; timing = cal_metadata_data;
                @(negedge axi_clk); cal_metadata_address = word_index + 2;
                @(posedge axi_clk); #0.001; row_context = cal_metadata_data;
                require(identity[31], "row metadata has prior-line timing history");
                require(identity[30], "row metadata saw the external capture grid");
                require(identity[26:16] == v + 64 + row,
                    "row metadata identifies the exact captured raw source row");
                require(timing[15:0] == 16'd1816,
                    "row metadata preserves the accepted line-edge interval");
                require(row_context[31:20] == 12'd1815,
                    "row metadata preserves the pre-reset sample counter");
                require(row_context[19:8] == 12'd1815,
                    "row metadata preserves the pre-reset phase counter");
                require(row_context[6:0] == {full_width, sample_mode, 1'b1, 1'b0, 2'b00},
                    "row metadata preserves the active sampler configuration");
                if (row == 0)
                    first_timestamp = timing[31:16];
                else
                    require(timing[31:16] == first_timestamp + row * 1816,
                        "row timestamps remain consecutive in the free-running clock domain");
            end
            for (index = 0; index < 1024; index = index + 1) begin
                @(negedge axi_clk);
                cal_address = index;
                @(posedge axi_clk); #0.001;
                x = h + 128 + (index % 256) + INPUT_OFFSET;
                y = v + 64 + (index / 256) - 1;
                expected = {8'b0, pixel(x, y, seed)};
                if (cal_data !== expected && failures < 20)
                    $display("PIXEL index=%0d got=%08x want=%08x x=%0d y=%0d",
                        index, cal_data, expected, x, y);
                require(cal_data === expected, "frozen sample equals raw pin pattern before filtering");
            end
        end
    endtask

    initial begin
        #1000000000;
        $display("RESULT FAIL recovery: watchdog expired");
        $finish;
    end

    initial begin
        $display("CASE configuration and line events through two-field recovery");
        repeat (24) @(posedge cap_clk);
        @(negedge axi_clk); axi_resetn = 1;
        require(!capture_ready, "capture is unavailable throughout reset");
        request_config(279, 40, 1'b1, 2'd0);
        require(!applied_valid, "reset cannot acknowledge the pending new configuration");
        @(negedge cap_clk); cap_reset = 0;
        old_lines = line_events;
        old_anchors = anchor_events;
        drive_field(312, 10);
        require(!capture_ready, "first field boundary remains suppressed");
        require(line_events == old_lines && anchor_events == old_anchors,
            "first recovery field emits no line or anchor tokens");
        check_config(279, 40, 1'b1, 2'd0);
        drive_field(312, 20);
        require(capture_ready, "second field boundary permits clean capture again");
        require(line_events > old_lines && anchor_events > old_anchors,
            "line and anchor events resume after the recovery boundary");

        $display("CASE actual sampler RGB/geometry integration and frozen payload");
        arm();
        drive_field(312, 30);
        check_snapshot(279, 40, 30, 1'b0, 1'b1, 2'd0);
        frozen_status = cal_status;
        frozen_geometry = cal_geometry;
        for (old_lines = 0; old_lines < 12; old_lines = old_lines + 1) begin
            @(negedge axi_clk); cal_metadata_address = old_lines;
            @(posedge axi_clk); #0.001;
            frozen_metadata[old_lines] = cal_metadata_data;
        end
        drive_field(312, 40);
        require(cal_status == frozen_status && cal_geometry == frozen_geometry,
            "new native fields do not mutate published snapshot metadata");
        for (old_lines = 0; old_lines < 12; old_lines = old_lines + 1) begin
            @(negedge axi_clk); cal_metadata_address = old_lines;
            @(posedge axi_clk); #0.001;
            require(cal_metadata_data == frozen_metadata[old_lines],
                "new native fields do not mutate frozen row timing metadata");
        end
        check_snapshot(279, 40, 30, 1'b0, 1'b1, 2'd0);

        $display("CASE rearm and same-boundary crop/filter change");
        request_config(189, 26, 1'b0, 2'd1);
        arm();
        drive_field(312, 50);
        check_config(189, 26, 1'b0, 2'd1);
        require(cal_status[31:16] != frozen_status[31:16], "rearm selects a new field sequence");
        check_snapshot(189, 26, 50, 1'b0, 1'b0, 2'd1);

        $display("CASE stopped capture clock invalidation and pending config recovery");
        old_lines = line_events;
        old_anchors = anchor_events;
        /* Stop with #114's alignment pipeline demonstrably occupied.  The
         * clock-recovery reset must discard this work rather than applying a
         * stale delta after the restarted capture clock becomes ready. */
        while (!(dut.grid_intra_channels_valid ||
                 dut.grid_cross_channels_valid ||
                 dut.grid_intra_delta_valid ||
                 dut.grid_cross_delta_valid))
            @(posedge cap_clk);
        @(negedge cap_clk); cap_clock_enabled = 0;
        #1; cap_reset = 1;
        repeat (100) @(posedge axi_clk); #0.001;
        require(!capture_ready, "clock loss drops readiness without a capture-clock edge");
        require(cal_status[1:0] == 0, "AXI invalidates frozen capture while source clock is stopped");
        require(line_events == old_lines && anchor_events == old_anchors,
            "stopped-clock reset emits no fake toggle events");
        request_config(281, 41, 1'b1, 2'd2);
        require(control_busy, "configuration remains available and waits while source clock is stopped");
        @(negedge axi_clk); cal_arm = ~cal_arm;
        repeat (40) @(posedge axi_clk);
        require(!cal_status[0], "an arm during recovery cannot expose old memory as valid");
        cap_half_period = 17.460;
        cap_clock_enabled = 1;
        repeat (12) @(posedge cap_clk);
        #0.001;
        require(!(dut.grid_intra_channels_valid ||
                  dut.grid_cross_channels_valid ||
                  dut.grid_intra_delta_valid ||
                  dut.grid_cross_delta_valid),
            "clock recovery clears pending grid-alignment pipeline work");
        @(negedge cap_clk); cap_reset = 0;
        drive_field(262, 60);
        require(!capture_ready, "first restarted field remains suppressed");
        require(line_events == old_lines && anchor_events == old_anchors,
            "first restarted field emits no stale line or anchor tokens");
        check_config(281, 41, 1'b1, 2'd2);
        drive_field(262, 70);
        require(capture_ready, "second restarted field restores capture readiness");
        require(!cal_status[0], "recovery requires a fresh arm, never replays an old request");
        arm();
        drive_field(262, 80);
        check_snapshot(281, 41, 80, 1'b1, 1'b1, 2'd2);
        require(line_events > old_lines && anchor_events > old_anchors,
            "native line output resumes with the new configuration");

        $display("CASE automatic vertical crop follows the detected standard");
        /* Both crop axes automatic, full width, average sampling. The
         * source is currently NTSC (262-line fields above). */
        @(negedge axi_clk);
        request_raw = (1 << 29) | (1 << 28) | (1 << 2);
        request_event = 1;
        @(negedge axi_clk); request_event = 0;
        repeat (20) @(posedge axi_clk); #0.001;
        require(control_busy, "auto configuration waits for a field boundary");
        drive_field(262, 90);
        require(applied_valid && !control_busy,
            "auto configuration acknowledged at the field boundary");
        /* One clean field for the re-resolution, then freeze: NTSC V 39. */
        drive_field(262, 95);
        arm();
        drive_field(262, 100);
        require(cal_geometry == ((12'd39 << 12) | 12'd278),
            "NTSC detection re-resolves the automatic vertical crop to 39");
        require(live_effective_crop == ((12'd39 << 16) | 12'd278),
            "live crop readback follows the NTSC automatic crop");
        check_snapshot(278, 39, 100, 1'b1, 1'b1, 2'd0);
        /* Two PAL fields settle the detector, a third applies V 40. */
        drive_field(312, 105);
        drive_field(312, 110);
        drive_field(312, 115);
        arm();
        drive_field(312, 120);
        require(cal_geometry == ((12'd40 << 12) | 12'd278),
            "PAL detection restores the automatic vertical crop to 40");
        require(live_effective_crop == ((12'd40 << 16) | 12'd278),
            "live crop readback follows the PAL automatic crop");
        check_snapshot(278, 40, 120, 1'b0, 1'b1, 2'd0);

        $display("CASE class hysteresis: a partial post-recovery field cannot move the class");
        /* The stock configuration: both crops automatic on the filtered
         * path, so crop_v_eff follows the class - 26 for 15 kHz, 2 for
         * doubled / short - and a wrong class starts the field's tokens
         * 24 lines early. */
        @(negedge axi_clk);
        request_raw = (1 << 29) | (1 << 28) | 2'd0;
        request_event = 1;
        @(negedge axi_clk); request_event = 0;
        repeat (20) @(posedge axi_clk); #0.001;
        require(control_busy, "automatic filtered configuration waits for a field boundary");
        drive_field(312, 200);
        require(applied_valid && !control_busy,
            "automatic filtered configuration acknowledged at the field boundary");
        require(dut.ctl_crop_v_auto_cap && dut.ctl_crop_h_auto_cap &&
                !dut.ctl_full_width_cap,
            "the configuration applies both automatic crops on the filtered path");
        drive_field(312, 201);
        require(!cap_doubled && !cap_short && dut.crop_v_eff == 26 &&
                dut.crop_h_eff == 188,
            "the steady 15 kHz source keeps the 15 kHz class and crop");

        /* Clock loss as in the stopped-clock case above. */
        old_lines = line_events;
        old_anchors = anchor_events;
        @(negedge cap_clk); cap_clock_enabled = 0;
        #1; cap_reset = 1;
        repeat (100) @(posedge axi_clk); #0.001;
        require(!capture_ready, "clock loss drops readiness without a capture-clock edge");
        cap_clock_enabled = 1;
        repeat (12) @(posedge cap_clk);
        /* The clock comes back mid-line, 913 clocks before the line's
         * sync edge, so the first line the restarted sampler measures
         * runs 908 clocks from the sync decoder's own start-up edge: a
         * burst half-line, the line in progress cut by the reset.  That
         * field ends on its VSYNC, and a second VSYNC follows before any
         * line completes, a double pulse whose field between the pulses
         * is shorter than a line: that field measured no line, and only
         * the half-line remains as class input. */
        @(negedge cap_clk); cap_reset = 0;
        repeat (840) @(negedge cap_clk);
        drive_line_n(0, 210, 908);
        require(dut.phase_line_period == 12'd907 && dut.field_max_period == 12'd907,
            "the line in progress at the clock restart measured a burst half-line");
        repeat (12) @(negedge cap_clk); vsync = 0;
        repeat (8) @(negedge cap_clk); #0.001;
        require(!capture_ready, "the boundary after the restart remains suppressed");
        require(!cap_doubled && !cap_short && dut.crop_v_eff == 26,
            "the field that began before the reset does not set the class");
        vsync = 1;
        repeat (300) @(negedge cap_clk);
        require(dut.field_max_period == 0 && dut.phase_line_period == 12'd907,
            "the partial field measured no line; only the half-line remains");
        vsync = 0;
        repeat (8) @(negedge cap_clk); #0.001;
        require(capture_ready, "the second restarted boundary restores capture readiness");
        require(line_events == old_lines && anchor_events == old_anchors,
            "the partial fields emit no line or anchor tokens");
        require(!cap_doubled && !cap_short && dut.crop_v_eff == 26 &&
                dut.crop_h_eff == 188,
            "a partial post-recovery field does not change the class or the automatic crop");
        vsync = 1;
        /* The first captured field after the restart is a full 15 kHz
         * field and must run on the unchanged class and crop. */
        begin : first_restarted_field
            integer y;
            for (y = 0; y < 312; y = y + 1) begin
                drive_line_n(y, 220, 1816);
                if (y == 2)
                    require(capture_ready && !cap_doubled && !cap_short &&
                            dut.crop_v_eff == 26,
                        "the first captured field keeps the 15 kHz class");
            end
        end
        require(line_events > old_lines && anchor_events == old_anchors,
            "line tokens resume on the first full field, on the filtered path");
        require(!cap_doubled && !cap_short && dut.crop_v_eff == 26,
            "the class and crop hold through the first captured field");
        /* Two more full fields agree on 15 kHz: nothing changes. */
        drive_field(312, 221);
        drive_field(312, 222);
        require(!cap_doubled && !cap_short && dut.crop_v_eff == 26,
            "full 15 kHz fields keep the class and crop");

        $display("CASE class hysteresis: a real class change takes two agreeing fields");
        /* The source switches to a doubled-scan mode (Euro72-like: 976
         * clocks a line, 427 lines, progressive).  The field the mode
         * changes in still measures the last 15 kHz line as its longest,
         * so the clean doubled fields are the second and third of the
         * new mode.  The class changes on the boundary that ends the
         * second clean one: not on the first, and not later. */
        drive_field_n(427, 300, 976);
        begin_field_n(301, 976);
        require(!cap_doubled && !cap_short && dut.crop_v_eff == 26 &&
                dut.crop_h_eff == 188,
            "the first doubled field does not yet change the class");
        rest_of_field_n(427, 301, 976);
        begin_field_n(302, 976);
        require(!cap_doubled && !cap_short && dut.crop_v_eff == 26,
            "one clean doubled field does not yet change the class");
        rest_of_field_n(427, 302, 976);
        begin_field_n(303, 976);
        require(cap_doubled && cap_short,
            "the second clean doubled field changes the class");
        require(dut.crop_v_eff == 2 && dut.crop_h_eff == 168,
            "the automatic crop follows the doubled class");
        rest_of_field_n(427, 303, 976);
        begin_field_n(304, 976);
        require(cap_doubled && cap_short && dut.crop_v_eff == 2 && dut.crop_h_eff == 168,
            "the class stays on the doubled source");
        rest_of_field_n(427, 304, 976);
        begin : wait_doubled_crop
            integer crop_wait;
            for (crop_wait = 0; crop_wait < 64; crop_wait = crop_wait + 1) begin
                if (live_effective_crop == ((12'd2 << 16) | 12'd168))
                    crop_wait = 64;
                else
                    @(posedge axi_clk);
            end
        end
        require(live_effective_crop == ((12'd2 << 16) | 12'd168),
            "live crop readback follows the class change");

        $display("CASE class hysteresis: the first captured field after a reset is classified");
        /* Clock loss on the doubled source: the restarted first field is
         * the suppressed one, and the first captured field must already
         * run doubled - the second boundary after a reset has no
         * complete field to agree with and commits on its own. */
        old_lines = line_events;
        @(negedge cap_clk); cap_clock_enabled = 0;
        #1; cap_reset = 1;
        repeat (100) @(posedge axi_clk); #0.001;
        require(!capture_ready, "clock loss on the doubled source drops readiness");
        cap_clock_enabled = 1;
        repeat (12) @(posedge cap_clk);
        @(negedge cap_clk); cap_reset = 0;
        drive_field_n(427, 400, 976);
        require(!capture_ready, "the first restarted doubled field remains suppressed");
        begin_field_n(401, 976);
        require(capture_ready && cap_doubled && cap_short &&
                dut.crop_v_eff == 2 && dut.crop_h_eff == 168,
            "the first captured field after the restart runs doubled");
        rest_of_field_n(427, 401, 976);
        require(line_events > old_lines, "line tokens resume on the doubled source");
        begin_field_n(402, 976);
        require(cap_doubled && cap_short && dut.crop_v_eff == 2,
            "the class holds on the doubled source after the restart");
        rest_of_field_n(427, 402, 976);

        $display("CASE class hysteresis: doubled recovery with an unmeasured field");
        @(negedge cap_clk); cap_reset = 1;
        repeat (12) @(negedge cap_clk);
        cap_reset = 0;
        /* Two VSYNC boundaries with no accepted line between them. */
        repeat (12) @(negedge cap_clk); vsync = 0;
        repeat (8) @(negedge cap_clk); vsync = 1;
        require(!capture_ready, "the first doubled recovery boundary stays suppressed");
        repeat (12) @(negedge cap_clk);
        require(dut.field_max_period == 0, "the doubled recovery field has no measurement");
        vsync = 0;
        repeat (8) @(negedge cap_clk); vsync = 1;
        require(capture_ready && !cap_doubled && !cap_short && dut.crop_v_eff == 26,
            "an unmeasured recovery boundary leaves the reset class and crop");
        drive_line_n(0, 410, 976);
        drive_line_n(1, 410, 976);
        rest_of_field_n(427, 410, 976);
        require(dut.field_max_period == 12'd975, "the first full field measures doubled");
        begin_field_n(411, 976);
        require(capture_ready && cap_doubled && cap_short && dut.crop_v_eff == 2,
            "the first measured field after the empty recovery field sets doubled and crop 2");
        rest_of_field_n(427, 411, 976);
        begin_field_n(412, 976);
        require(cap_doubled && cap_short && dut.crop_v_eff == 2,
            "the next agreeing doubled field holds the class and crop");
        rest_of_field_n(427, 412, 976);

        $display("CASE class hysteresis: an unmeasured field interrupts agreement");
        drive_field(312, 420);
        repeat (12) @(negedge cap_clk); vsync = 0;
        repeat (8) @(negedge cap_clk); vsync = 1;
        require(cap_doubled && cap_short && dut.crop_v_eff == 2,
            "one 15 kHz field does not set the class");
        repeat (12) @(negedge cap_clk);
        require(dut.field_max_period == 0, "the intervening field has no measurement");
        vsync = 0;
        repeat (8) @(negedge cap_clk); vsync = 1;
        drive_line(0, 421);
        drive_line(1, 421);
        rest_of_field_n(312, 421, 1816);
        begin_field_n(422, 1816);
        require(cap_doubled && cap_short && dut.crop_v_eff == 2,
            "an unmeasured field breaks the streak of 15 kHz measurements");
        rest_of_field_n(312, 422, 1816);
        begin_field_n(423, 1816);
        require(!cap_doubled && !cap_short && dut.crop_v_eff == 26,
            "two consecutive 15 kHz fields set the class and crop");

        if (failures)
            $display("RESULT FAIL recovery: %0d failures / %0d checks", failures, checks);
        else
            $display("RESULT PASS recovery: %0d checks", checks);
        $finish;
    end
endmodule
