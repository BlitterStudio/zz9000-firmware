# ZZ9000AX ADAU1701 production profile

The firmware loads the ADAU1701 program from
`ZZ9000_proto.sdk/ZZ9000OS/src/adau_limiter_image.h`. Its authoritative
SigmaStudio 4.7 project is `dsp/limiter-postvolume.dspproj`. The profile runs
at 48 kHz and enables a post-volume, stereo-linked peak limiter at 0.47 FS on
boot.

The codec is the clock master of the FPGA audio bridge, so its serial output
format follows the bitstream. Firmware writes and verifies codec register
`0x081e`: `0x0802` (stereo, 64 bit clocks per frame) when the bitstream
advertises the AX stereo capability (`MNTZORRO_REG7` bit 26), and `0x0c22`
(TDM8) otherwise. ADC left and right leave on `DIG0` and `DIG1` in both, which
are slots 0 and 1 in TDM8. The FPGA hands capture to the same receiver,
formatter, DMA, firmware, and AHI path either way. Rate conversion to and from
this 48 kHz domain is described in
[`docs/audio-conversion.md`](../docs/audio-conversion.md).

Keep the firmware and bitstream together when installing or rolling back a
BOOT image. An older firmware always programs TDM8, which the stereo bridge
cannot capture.

## Signal path

The production graph routes physical left RCA / ADC0 to `Output5` / `DIG0`
and physical right RCA / ADC1 to `Output6` / `DIG1`. It combines ADC/Paula
stereo and FPGA playback in `St Mixer1`, then applies the stereo separation
crossfeed (`SepMixL` / `SepMixR`), low-pass filtering, prefactor, equalizer,
volume/pan, the limiter, and `DAC0` / `DAC1`.

The limiter outputs also feed `DIG2` / `DIG3` through the `HdmiTapL` and
`HdmiTapR` T connections, so the digital pair carries the same signal as the
line outputs. In the stereo format it leaves the codec on `SDATA_OUT1`. HDMI
audio uses this pair and needs a wired card; see
[HDMI audio](../docs/configuration.md#hdmi-audio).

The crossfeed is a 2x2 matrix, `L' = own*L + cross*R` and `R' = own*R +
cross*L` with `own = (1+s)/2` and `cross = (1-s)/2` for a separation `s` of 0
to 1. The gains sum to one, so the matrix adds no peak and needs no headroom.
The image ships with `own` at 0 dB and `cross` at the SigmaStudio knob floor of
-30 dB; firmware writes the exact words (parameters 4 to 7) at every load,
reload and edit. `ZZ9K_AUDIO_SCENE_PARAM_SEPARATION` and the `audio_separation`
key in `ZZ9000.CFG` set it.

The capture taps precede the mixer and master scene chain. Recording therefore
receives the physical inputs without FPGA playback feeding back into capture.
All line-output sources join before the scene controls, so volume zero mutes
both Paula and AX.

## Recovery while the Amiga is running

When the audio controls are idle, firmware checks the DSP once a second.
Two failed checks in a row trigger a reset and reload. Audio drops out
during recovery. The firmware keeps the playback and capture rings in place
and services Zorro requests between short I2C transfers. It verifies the
program and parameters, restores the active scene and owner trims, then
rearms HDMI audio if enabled.

With the updated FPGA image, a recording that has received a stereo pair
continues at 48 kHz when the codec bit clock stops. The FPGA supplies zeros
while the clock is absent and discards the first two stereo pairs on restart.
Those pairs can contain samples from before the interruption. The first
fresh pair replaces the next scheduled silence pair. This adds less than
one frame of delay at 48 kHz. The sound during the gap is lost.
Playback still depends on the codec clock.

During recovery, scene changes, saves and trim requests return
`SDK_STATUS_BUSY`. Meter and state reads remain available. If a reload
fails, the firmware holds the DSP in reset and retries after 2 seconds,
doubling the delay up to 32 seconds. An Amiga reset takes precedence and
starts the normal reset sequence.

If recovery stalls, check the card's serial log for `[i2c]`. `busy/read`
and `busy/write` mean the bus was still active before a transfer.
`busy/stop` means the bus stayed active after a read. For these messages,
`addr` is the DSP register. For `tx`, `rx` and `clock` it is the device
address. `cr`, `sr`, `isr` and `size` show the controller's control,
status, interrupt status and transfer size registers in hexadecimal.

## Capture timing probe

Set `ZZ9000_AX_PROBE=1` for the diagnostic FPGA build only. The probe observes
the capture formatter input after silence insertion. It records the last
8.192 seconds in 2048 complete 4 ms bins on the independent 25 MHz clock.
A normal bin has about 12288 codec BCLK falling edges and 192 accepted stereo
pairs. During clock loss, look for zero edges, 192 pairs and no nonzero PCM.
Expect one RX interrupt about every five bins in both cases.

For an ARM bench build include [`test/audio/ax_probe.h`](../test/audio/ax_probe.h).
Call `ax_probe_freeze()` shortly after recovery, before stopping the stream.
After stopping, start `unsigned age = 0` and call `ax_probe_print_next(&age)`
once per idle pass until it returns 0 (done) or -1 (invalid status). Log rows
run newest first. Call `ax_probe_arm()` to discard the old history and resume.
Do not use the reader on a normal bitstream: the address is unmapped.

`flags` is hexadecimal. Each set bit means the condition occurred in that bin:

| Mask | Observation |
|---|---|
| `001` / `002` | RX formatter IRQ rose / was high |
| `004` | Capture offered a beat while the formatter was not ready |
| `008` | Accepted channel ID out of left/right order |
| `010` | AX reset asserted |
| `020` | Nonzero 16-bit sample accepted |
| `040` / `080` | Capture VALID / formatter READY |
| `100` | At least one counter wrapped. Discard the counts for this bin. |
| `200` | TX formatter IRQ rose |

An interrupt held high across bins is one edge. The probe measures the
formatter IRQ line, not ARM service or AHI callback times. Compare it with the
published period sequence. To check clock loss and restart in XSim, run
`test/audio/run_clock_sim.ps1` after generating the Vivado I2S IP.

## Regenerate the image

1. Open `dsp/limiter-postvolume.dspproj` in SigmaStudio 4.7.
2. Link, compile, save, and export the system files.
3. Copy the exported `Program_Data_IC_1` and `Param_Data_IC_1` bodies into
   `ZZ9000_proto.sdk/ZZ9000OS/src/adau_limiter_image.h` as
   `Program_Data_Limiter_IC_1` and `Param_Data_Limiter_IC_1`. `adau.h` maps
   the loader's `Program_Data_Normal_ADC_IC_1` and `Param_Data_Normal_ADC_IC_1`
   onto them.
4. Copy the generated parameter map to
   `ZZ9000_proto.sdk/ZZ9000OS/src/adau_limiter_PARAM.h` if the graph changed.
5. Update the image identity values in `test/audio/audio_profile_test.c`.
6. Run the profile test:

   ```sh
   make -C test/audio test
   ```

Firmware holds the DSP core at `0x0018` while it loads and reads back the
program and parameter data. It releases the core at `0x001c` only after the
load succeeds.

## Recorded hardware result

On a ZZ9000AX R1 card, the a203 characterization image captured two distinct
channels through TDM8 slots 0 and 1, while the conventional I2S setup gave an
exact-zero right channel. The production image leaves out the
characterization mode, pattern generator, raw-frame snapshots, and its control
portal.

On an A4000 with the C28 bitstream and AX driver 4.35, stereo I2S capture
returned 192,000 frames per run at 48 kHz. The left input measured 840 Hz
and the right 999 Hz. Right-only capture and reopening duplex also passed.
HDMI audio was off. The test did not cover `DIG2` / `DIG3` on a wired HDMI
receiver.

The pre-limiter project
`zz9000ax/zz9000ax-mix1-lowpass-eq.dspproj` is kept for comparison.
