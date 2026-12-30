# Pixel-domain retiming evidence

The paths below recur in the 20-worst setup/hold reports from the master,
ExtraTimingOpt, Default, Explore, and zorro3-default placements. Slack is the
reported positive margin before the change, not a budget. The report names in
the first column identify the measurement source.

| Path and pre-change slack | Change | Latency and alignment contract | Simulation proof |
| --- | --- | --- | --- |
| `overlay_linebuffer/pixel_ready_line_reg -> overlay_draw_delay_reg_srl8`, ExtraTimingOpt setup +0.084 ns | Register the line-tag match as `displayed_line_ready`. | Adds one line-ready stage; `OVERLAY_FILTER_DELAY`/`OVERLAY_PIPE_DELAY` include it with the RGB path. | `run_overlay_scale_sim.sh` and the 31-case formatter sweep pass. |
| `overlay_pos_x -> overlay_read_addr_even`, zorro3-aga Default setup +0.202 ns | Stage the horizontal source position before address and geometry arithmetic. | Adds one source-position stage, included in `OVERLAY_FILTER_DELAY` and all parallel overlay delay lines. | Overlay scale and 31-case formatter sweeps pass. |
| `vga_viewport_x -> counter_scanout`, master +0.171 ns; ExtraTimingOpt +0.222 ns | Precompute viewport bounds and left-border state. | No raster latency; the same inclusive/exclusive predicates consume registered bounds. | The 31-case formatter sweep, including viewport cases, passes. |
| `counter_x -> fractional_y_error`, zorro3-default setup +0.186 ns | Precompute the line-update counter value from `vga_h_max`. | No raster latency; `counter_x == vga_h_max - 1` is evaluated with the precomputed RHS. | The 31-case formatter sweep passes. |
| `watch2_active -> good_intervals`, master setup +0.124 ns | Register interval plausibility before anchor state consumes it. | Source-sync state only; no RGB/sync/DE latency. | Controller and progressive/interlace formatter integrations pass. |
| `lines_since_anchor -> lace_delay_threshold`, ExtraTimingOpt setup +0.302 ns | Register the watchdog-expired predicate before lace-estimator reset selection. | Source-sync state only; no RGB/sync/DE latency. | Controller and progressive/interlace formatter integrations pass. |
| `overlay_pixel/s3_g -> out_rgb`, ExtraTimingOpt hold +0.008 ns | Add a converter-output register for RGB and draw together. | Adds one pixel stage; RGB and draw advance together and formatter delay lines include it. | Overlay scale and 31-case formatter sweeps pass. |
| `vga_overlay_y_step -> overlay_pos_y`, ExtraTimingOpt hold +0.014 ns | Capture overlay start/step values at frame setup. | No steady-state raster latency; position uses the frame-consistent captured configuration. | The 31-case formatter sweep passes. |
| `vga_h_rez -> vga_h_rez_delayed`, zorro3-aga Default hold +0.044 ns | Pipeline the base delayed resolution before overlay-delay selection. | No active-raster latency after mode setup; only the frame-setup value is staged. | The 31-case formatter sweep passes. |

## Frame-setup retiming

The 20-worst setup reports from all five `652cba73` Zorro III placement
attempts and the passing Zorro III AGA placement show the following recurring
configuration paths.  The Zorro III AGA report's 20 worst paths are all at
least `+0.212 ns`; the table records its applicable range as a placement
cross-check.  These are frame or line setup terms, so they can be prepared
before their once-per-line or once-per-frame consumers without changing the
RGB/sync/DE pipeline.

| Recurring path family | Zorro III setup range before change | Zorro III AGA range | Retiming |
| --- | --- | --- | --- |
| `watch{1,2}_last -> cfg_line_clocks`, `cfg_nominal_len`, `cfg_last_pixel`, and `cfg_ext_max` enables | `+0.036` to `+0.142 ns` | `>= +0.350 ns` | Capture adopted geometry on every frame boundary; only `cfg_adopted` records whether that data may engage source sync. |
| `watch{1,2}_last -> cfg_last_line` and `cfg_vsync_end` enables | `+0.127 ns` | `>= +0.380 ns` | Use the same always-captured frame-geometry bundle. |
| `watch{1,2}_last -> good_intervals` enable | `+0.067 ns` | `+0.350 ns` | Register the live/adopted re-arm predicate before it reaches lock-state enables. |
| `vga_scale_source_rows -> fractional_y_error` and its accumulator feedback | `+0.032` to `+0.117 ns` | `+0.385` to `+0.489 ns` | Calculate the next fractional accumulator state during the first two clocks of the line and commit it at the existing line-update edge. |
| `vga_overlay_y_start -> overlay_row_start_sample` | `+0.031` to `+0.117 ns` | `>= +0.390 ns` | Stage the frame-start position and row limit before the floor/edge/weight calculation. |
| `vga_viewport_height -> dvi_rgb` reset mux | `+0.072` to `+0.111 ns` | `+0.212` to `+0.368 ns` | Precompute the vertical viewport end, mirroring the existing horizontal-end register. |

The source-sync validity predicate remains `cfg_adopt_now` at the frame wrap,
so the established quiet window is unchanged. Geometry data is captured
unconditionally only while source sync is disengaged or re-arming; the
registered re-arm predicate removes the wide live/adopted comparison from
lock-state enables. Fractional scaling snapshots its next state after
`counter_x == 0` and commits it on the same `fractional_line_update_x` edge.
The overlay start candidate is captured from VSYNC through the frame wrap.
The viewport-end register holds the same sum that the active-pixel
comparison used directly before the change.

`video_overlay_filter` has one additional interpolation stage between the
horizontal sum and vertical interpolation. The formatter changes
`OVERLAY_FILTER_DELAY` from 9 to 11 and `OVERLAY_PIPE_DELAY` from 13 to 16,
covering the staged source position, the filter stage, and converter-output
stage; RGB, draw, sprite, palette select, split, and sync delay lines retain
their relative timing.

## Formatter OOC timing

Isolated formatter OOC synthesis at `fe6d813b` (2026-10-19 19:55:32 +0200)
gave formatter-pixel WNS/TNS/WHS of `-0.793/-6.342/+0.164 ns` (8 setup
endpoints, 5520 timed pixel endpoints). The run at the head of that work
(2026-10-19 19:57:46 +0200) gave the same `-0.793/-6.342/+0.164 ns` (8 setup
endpoints, 5608 timed pixel endpoints). The OOC constraint therefore did not
improve the aggregate WNS/WHS; the evidence for the retiming is the table of
recurring placed-design paths above. `report_formatter_ooc_timing.tcl`
writes its report beside the OOC run, and `verify_formatter_ooc_timing.tcl`
reads that run directory, so the head report passes the generated-Tcl and
6.667/10.000 ns clock checks.

## I2S LRCLK timing

A first retiming attempt passed LRCLK through the IOB register
`audio_clock.sampled_lrclk`. The ADAU1701 changes LRCLK 5–40 ns after BCLK
falls (`tSODM`, [Table 7, Serial Input/Output Ports](https://www.analog.com/media/en/technical-documentation/data-sheets/ADAU1701.pdf)),
so that register changed at the following BCLK rising edge and shifted the
TDM frame by one serial bit. Hardware validation rejected it: MHI playback
was loudly distorted.

With the stereo bridge, the ADAU1701 clocks two 32-bit I2S slots per
frame at 3.072 MHz. The FPGA samples WS and data on rising edges and
accepts only frames with two 32-clock halves. After two complete frames
it predicts the next WS edge and changes the regenerated WS on the falling
edge of the divided 1.536 MHz serial clock. One bad frame silences that
capture pair without moving the playback clock. Two misses drop lock.
A stopped codec clock resets acquisition. The capture bridge drops slot
padding and preserves the one-bit delay before each 16-bit word.

The 100 MHz PS clock generates four master cycles per falling codec clock
edge. Each pulse stays high for 40 ns. The last low interval absorbs the
difference between 320 ns and the codec period. This keeps the formatter's
256 clocks per frame without letting the PS oscillator set the sample rate.
The master clock stops low if the codec stops. At boot the FPGA holds the
cores and playback formatter in reset for the first 16 master clock edges.
Otherwise a codec that starts after PS reset can leave the receiver silent.
A codec restart leaves that reset released so DMA can continue.

The capture formatter still runs at 25 MHz when BCLK stops. After the first
complete pair, expect 48,000 stereo pairs of silence per second during a
clock outage. This does not restart the serial clock or advance playback.
See the [capture timing probe](../../zz9000ax/README.md#capture-timing-probe).

The recovery check covers DSP resets, which hold reset for at least 1 ms.
It does not cover a single missing BCLK edge. The serial bridge loses lock
after 64 idle ticks at 100 MHz, but the formatter starts its restart guard
after 32 idle ticks at 25 MHz. A pause of about 1 microsecond can therefore
force the bridge to relock without flushing stale receiver samples.

`test/audio/run_clock_sim.ps1` exercises malformed frames, clock loss,
restart, the generated Xilinx I2S cores and the capture formatter buffer.
Check the decoded samples on both channels. Matching two silent transmitter
streams proves nothing.

Run `test/audio/run_clock_sim.ps1 -RestartSweep` to isolate capture glitches.
The bench stops BCLK after each bit of a marked stereo frame, then restarts
with zero data. It checks the serial bridge, raw receiver and formatter input
from the first returning edge. `raw` shows the first two accepted receiver
samples in order. `raw_bad` and `fmt_bad` count nonzero samples. `first_bad`
and `id` identify the first such sample at the formatter. Bit 0 in each
failure mask means a stop after the first codec bit, bit 63 after the last.
The raw mask shows which stops produced stale data inside the receiver.
Nonzero serial data or any leak to the formatter fails the sweep. After
each stop the formatter must also deliver a new stereo test pattern.
The first fresh pair must arrive 520 or 521 ticks after the last silence
pair at 25 MHz. The sweep checks the following interval too. Three restart
cases count accepted stereo pairs across four 4 ms bins, including one
without any codec clock. Expect 192 pairs per bin, 768 in total.

Run the routed timing checks as well: the setup and hold requirements for
`I2SO_D0` apply at the rising edge of `I2SO_MCLK`, the serial clock
forwarded to the codec. The timing gate requires paths for the data and
WS inputs, the bridge to master clock crossing and the playback output.
Hardware playback and recording are separate checks.

The release does not expose LRCLK diagnostics through the block design or
the Zorro register map.
