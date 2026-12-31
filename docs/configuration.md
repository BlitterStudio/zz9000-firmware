# ZZ9000 configuration and compatibility

`ZZ9000.CFG` holds the firmware settings that are read from the FAT32
microSD card. Put it beside `BOOT.bin` in the card root, then power-cycle the
Amiga after editing it. Release ZIPs include the commented
[`ZZ9000.CFG`](../ZZ9000.CFG) sample.

The parser accepts one `key = value` assignment per line. Keys and keyword
values are case-insensitive. `#` and `;` begin comments. Unknown keys and
invalid values are skipped, except that a malformed `fast_ram` assignment
keeps Fast RAM disabled. The file is limited to 8 KiB; data after that limit
is ignored.

ZZTop can write this file through its Settings, Scandoubler, and Audio save
commands. Settings and Scandoubler saves replace the settings they manage and
keep the previous version as `ZZ9000.BAK`. Audio Save keeps every non-audio
line, including hand-written comments and unknown keys, and replaces only the
audio keys. When `ZZ9000.CFG` is missing at boot, the firmware reads
`ZZ9000.BAK` instead.

## Native video capture

Use `videocap_profile` in new files. The three legacy keys after it in the
table are still accepted for existing configurations.

| Key | Accepted values | Effect |
|---|---|---|
| `videocap_profile` | `full_60`, `full_exact`, `filtered_60`, `filtered_pal`, `filtered_pal_exact`, `filtered_ntsc_exact`, `centered_1080p_60`, `centered_1080p_50`, `centered_1080p_match` | Selects a complete native-video profile. The sample default is `filtered_60`. |
| `videocap_mode` | `800x600`, `pal`, `720x576` | Legacy output-mode selector. |
| `videocap_shres` | `filter`, `full` | Legacy filtered or full-detail selector. |
| `nonstandard_vsync` | `off`, `on`, `pal`, `ntsc` | Legacy refresh selector. `on` is the same as `pal`. |
| `videocap_sample` | `average`, `even`, `odd` | Chooses 28 MHz sampling. The sample default is `average`. |
| `videocap_crop_h` | `0`–`4095` | Horizontal capture crop in samples. Omit for automatic crop. |
| `videocap_crop_v` | `0`–`4095` | Vertical capture crop in lines. Omit for automatic crop. |
| `videocap_phase` | `-255`–`255` | Legacy E7M capture-clock phase. Omit unless calibrated. |
| `videocap_c28_phase` | `-896`–`895` | AGA video-slot capture-clock phase. It is independent of `videocap_phase`. |
| `videocap_width` | `256`–`1280`, divisible by 16 | Manual capture width in stored words. Omit for automatic width. |
| `videocap_height` | `100`–`1024` | Manual capture height in source lines. Omit for automatic height. |

A `videocap_width` or `videocap_height` value of `0` is invalid. The runtime
geometry interface uses zero to mean automatic, but the configuration file
accepts only the ranges in the table.

A minimal configuration is:

```ini
videocap_profile = filtered_60
scanline_mode = 2
scanline_parity = 0
```

`filtered_60` uses 800x600 for PAL input and 720x480 for NTSC input.
`full_60` and `full_exact` preserve full SuperHires detail in a 1280x1024
output. `full_exact` uses fixed PAL/NTSC timing approximations of about
49.93/59.95 Hz; it does not phase-lock to the source.

Fullscan uses integer vertical scaling on the classic power-of-two paths. PAL
uses x4 for 256 progressive rows and x2 for 512 interlaced rows to fill the
1024-line raster. A 15 kHz NTSC source uses the same factors for 200 or 400
rows in an 800-line viewport, with 112-line black bars above and below.
Short-line NTSC sources such as Euro72 and DblNTSC keep the captured row
class instead of that letterbox, so the viewport does not clip them.

On full-rate doubled sources such as DblPAL and Euro72, the 640-pixel line is
repeated horizontally and the existing row class sets vertical scaling. A
640x512 class-2 source fills the 1280x1024 capture raster. Filtered capture
and short-line, non-doubled Super72 keep their existing horizontal sampling.
`SCALEX` changes displayed pixels only; 32-bit VDMA rows keep their content
pitch.

`centered_1080p_60` and `centered_1080p_50` place the full-rate native picture
inside a 1920x1080 signal with 320-pixel side borders and 28-line top and
bottom borders. Their nominal rates are about 60.03 Hz and 50.02 Hz. They use
the closest legal 100 MHz integer-PLL setting to 148.5 MHz,
52/5/7 = 148.5714286 MHz, with standard blanking unchanged. They run free and
do not lock to the input. Centered 60 Hz requires firmware capability bit 3;
centered 50 Hz requires capability bits 3 and 4. The firmware advertises
those bits only on bitstreams with the viewport and full-rate capture paths.

Use matching firmware, bitstream, `ZZ9000.card`, and ZZTop for centered
profiles. Current ZZTop hides unsupported centered choices and substitutes
`full_60` when it loads or saves an unsupported stored profile. Older firmware
skips an unknown profile token, so writing a centered profile by hand into an
older stack does not guarantee that fallback.

On a filtered profile, a manual capture window is centered in its active
800x600, 720x576, or 720x480 canvas, not in the 1280x1024 fullscan canvas.

`centered_1080p_match` is experimental. With the matching bitstream, firmware,
`ZZ9000.card`, and ZZTop, it adjusts vertical blanking to the captured source
cadence. Interlaced input uses bounded field-pair correction; progressive
input uses direct anchor tracking. During interlaced acquisition or
reacquisition, pixels remain hidden until capture and read phases are safe.
On a bitstream without source-sync support, firmware degrades this selection
to `centered_1080p_60`.

Native-pixel testing on an A4000 with a default-Z3 ZZ9000 showed correct
display for all tested interlace modes and no visual anomalies. That result
does not establish monitor compatibility or tear-free operation on other
systems.

RTG/native changes keep the HDMI signal active when the output timing is
unchanged. A centered native 60 Hz mode and a 1920x1080 RTG mode using the
same timing preset do not require transmitter or pixel-clock retraining.
Different refresh rates or sync timings still require an output-mode change.

When returning from native video, the card restores the last Picasso96 pan
before starting RTG scanout. The hardware pointer follows the latest
show/hide request and uses its latest position when shown; the mouse does not
have to move to bring it back.

A Picasso96 screen that was pulled down keeps its split row across a mode
change. The card applies the row with the vertical scale of the current RTG
mode and shows no split while the row is below the picture or while native
video is shown. The pointer and screen updates continue in both cases.

The runtime geometry request is separate from the configuration file keys.
Firmware capability bit 8 accepts a runtime capture-window request, and bit 10
adds its acknowledgement contract. `REG_ZZ_CONFIG_KEY` queries 28–34 report
the requested and applied dimensions, serials, and `APPLIED_VALID`, `PENDING`,
and `REJECTED` status bits. An accepted request stays pending until stable
native-vblank VDMA programming succeeds. RTG vblanks and failed VDMA setup do
not acknowledge it.

Firmware that reports `REG_ZZ_CONFIG_KEY` query 36 as present (value 1) takes
the request on its own write-only registers: the width goes to
`REG_ZZ_VCAP_GEOMETRY_WIDTH` (`0xa8`), then the height to
`REG_ZZ_VCAP_GEOMETRY_COMMIT` (`0xaa`), which applies the pair. Each staged
width serves one commit; a commit with no staged width sets `REJECTED`.
Firmware 2.9.0 has only the `CARD_FEATURE_VIDEOCAP_GEOMETRY` sequence (width
in `REG_ZZ_USER2`, feature id in `REG_ZZ_USER1`, height through
`REG_ZZ_SET_FEATURE`), which current firmware still accepts. That sequence
overwrites `REG_ZZ_USER1` and `REG_ZZ_USER2`, which the RTG driver caches as
blitter operands, so later blits can use the wrong values.

`VCAP_LIVE_EFFECTIVE_CROP` at host offset `0x140c` reports the automatic crop
the capture domain resolved. After initial classification, the line class
used for automatic crop changes only after two consecutive fields agree.
`REG_ZZ_VIDEOCAP_STATS` (`0x4e`) reports the ten-bit frame line count in both
word halves, including the upper half used by Zorro II reads.

## Scanlines and card options

| Key | Accepted values | Effect |
|---|---|---|
| `scanline_mode` | `0`–`3` | `0` off, `1` black, `2` dimmed, `3` gradient. |
| `scanline_parity` | `0`, `1` | Selects the darkened line parity. |
| `gamma` | `0.20`–`5.00` | Output gamma filter; `1.00` or absent is identity. Above `1.00` brightens, below `1.00` darkens. Ignored by bitstreams without the FPGA gamma LUT. The `ZZGamma` tool changes it live until the next Amiga reset, which restores this value. |
| `int2` | `on`, `off`, `1`, `0` | Selects INT2 instead of INT6. |
| `offscreen_bitmaps` | `on`, `off`, `1`, `0` | Enables or disables Picasso96 off-screen bitmaps. |
| `video_overlay` | `on`, `off`, `1`, `0` | Enables or disables the Picasso96 video window. |
| `rasterix_clock` | `auto`, `on` | Zorro III RasterIX clock. `auto` (default) stops the 3D renderer's clock while it is idle, `on` keeps it running. Ignored by bitstreams without idle clock control. |
| `cpu_clock` | `auto`, `performance`, `powersave` | `auto` (default) drops from the working clock to 500 MHz after 500 ms without work and, where supported, to 400 MHz after 5 seconds. `performance` skips these idle steps. Both follow the [temperature limit](#arm-cpu-temperature-limit). `powersave` keeps 500 MHz. |
| `cpu_overclock` | `667`–`1100` | Working clock of the card's ARM CPU in MHz; see [ARM CPU overclock](#arm-cpu-overclock). `667` (default) is no overclock. |
| `zorro3_write` | `safe`, `fast`, `fastest` | How early the card answers a Zorro III access to its memory; see [Zorro III write path](#zorro-iii-write-path). `fast` is the default. A line with any other value, or with none, selects `safe`. Ignored by bitstreams with one write path. |

Scanline mode and parity can change live. Save them to keep the setting
across a reset. Existing `ENV:` variables and `ZZ9000.card` tooltypes take
precedence over equivalent file settings; remove old overrides when migrating.

The firmware applies `rasterix_clock` at boot. A client can also change the
mode of the running card, which leaves the file as it is; see
[Reading and changing the RasterIX clock](modules.md#reading-and-changing-the-rasterix-clock).

The firmware applies `cpu_clock` at cold boot. If the file contains no
valid setting, it uses `auto`. A client can change the policy of the running
card and leave the file as it is; see
[Reading and changing the ARM CPU clock](modules.md#reading-and-changing-the-arm-cpu-clock).
The CPU and RasterIX clock settings are independent.

### ARM CPU overclock

`cpu_overclock` raises the clock the ARM CPU works at. The firmware reads it
at cold boot only and rounds the value to the nearest step of the ARM PLL,
16.67 MHz: 683, 700, 717, 733, 750, 767, 783, 800 and so on up to 1100 MHz.
A value outside 667 to 1100 is ignored.

With the key set, `auto` and `performance` can reach this clock instead of
667 MHz. The idle speeds and `powersave` do not change.
The card boots at 667 MHz, moves to the I/O PLL for about 200 µs
while the ARM PLL locks to the new plan, and then selects it. If the PLL
does not lock, the CPU stays at 500 MHz until the next power cycle. A clock
plan the firmware does not own (see `cpu_clock`) keeps 667 MHz.

The firmware keeps its time base, the private timers and the I2C bus rates
correct at the new clock. The watchdog timeout shortens from 12.9 s to
7.8 s at 1100 MHz. The CPU_1x clock of the peripherals rises with the CPU
clock, from 111 MHz to 183 MHz at 1100 MHz.

The Zynq-7020 is rated for 667 MHz (speed grade -1) or 766 MHz (-2).
Anything above the rating is outside the data sheet: it may work, fail at
once or fail when warm, and it raises the chip temperature. Raise the value
in small steps and watch the temperature in ZZTop. If the card no longer
starts, remove the line from `ZZ9000.CFG` on another computer.

A CPU that hangs at the overclock ends in a reset by the card's watchdog.
The firmware reads the reset reason at boot: after a watchdog reset it
skips the overclock for that boot and runs at 667 MHz, so the card stays
usable and the file can be changed. The next power cycle or card reboot
tries the overclock again.

The console reports the result once: `[clock] ARM CPU overclocked to
<n> MHz`, a temperature limit, or why the overclock was not applied.

### ARM CPU temperature limit

On cards with CPU clock control, the firmware checks the chip temperature
before the first boost and every 250 ms in the main loop. It limits the
working clock even in `performance` mode and with ZZTop closed.

| When the chip reaches | Maximum CPU clock | Release this limit below |
|---|---|---|
| 70 °C | 900 MHz | 65 °C |
| 75 °C | 667 MHz | 70 °C |
| 80 °C | 500 MHz | 75 °C |

The most restrictive limit applies. For example, a card set to 1100 MHz
that reaches 80 °C stays at 500 MHz until it cools below 75 °C. It can
then reach 667 MHz, 900 MHz below 70 °C and 1100 MHz below 65 °C.
A limit never raises the clock. `auto` can still idle at 400 MHz.
The firmware leaves the policy and `ZZ9000.CFG` unchanged.

In ZZTop, **Clocks** shows the actual speed and any thermal limit.
A failed temperature sensor self-test also limits the CPU to 500 MHz.
Clock changes wait for any I²C transfer to finish. This limit cannot
shut down the card or guarantee stability above the chip's rated speed.
Keep the heatsink fitted and maintain airflow. If the temperature keeps
rising at 500 MHz, switch off and check the cooling.

### Gamma

The `gamma` value is the boot gamma. `REG_ZZ_GAMMA` (`0x64`) changes the output
gamma live, in hundredths (`20`–`500`, `0` or `100` for identity), and the
change lasts until the next Amiga reset. A reset restores the boot gamma: the
`gamma` value when the file sets one and the bitstream has the gamma LUT,
otherwise identity. `REG_ZZ_CONFIG_KEY` query 35 (`ZZ_CONFIG_KEY_GAMMA`)
reports the applied gamma in hundredths. Query 40 (`ZZ_CONFIG_KEY_GAMMA_BOOT`)
reports the boot gamma, the value a reset restores. Both are absent on a
bitstream without the gamma LUT. Firmware that restores the boot gamma at an
Amiga reset reports query 40 as present; firmware without it keeps a live
change across a reset until the card powers off.

In ZZTop, open Scandoubler from the button above Audio or from
`Project > Scandoubler`. Its Capture control opens sampling, framing, and
native-picture calibration. `Project > Settings` edits INT2, MAC, HDF,
off-screen bitmap, and overlay settings; `Project > Audio` edits audio
settings. General Settings save leaves absent native keys inactive, while
Scandoubler save writes the displayed native settings.

See the driver's [Output/Refresh profile table](https://github.com/BlitterStudio/zz9000-drivers#scandoubler-output-and-refresh)
for supported selector combinations.

## Zorro III write path

On Zorro III there are three levels:

- `safe` reads the bus one clock later than `fast` and answers a write after
  the card's memory port has taken it. This is the timing of firmware without
  the `zorro3_write` key.
- `fast` answers a write when it is handed to the memory port.
- `fastest` is `fast` with two additions for card memory: the card answers a
  write before the data strobes, and it reads ahead, so that the reads that
  follow are answered sooner.

Register accesses and Zorro II are the same at every level. BusSpeedTest on an
A4000 with a 68060 at 50 MHz measures, in millions of bytes per second:

| Longword access | `safe` | `fast` | `fastest` |
|---|---:|---:|---:|
| Writes | 9.9 | 11.0 | 14.1 |
| Reads | 6.3 | 6.3 | 8.3 |

`fastest` needs a bitstream with the early write. With another one a request
for it selects `fast`. With the early write the card has already answered when
the strobes arrive, so each data strobe of such a write has to last at least
30 ns; for the two strobe pairs of a longword `fastest` asks what `fast` asks,
that they arrive within 9 ns of each other, because a write that finds the
card's write port busy is a `fast` write. On every level read data is driven
for at least 10 ns before DTACK.

`fast` is the default. If the picture shows wrong pixels, or file transfers
and firmware updates fail their checks, go back one level: from `fastest` to
`fast`, or from `fast` to `safe`.

- On ZZTop's System page, choose the level in `Zorro III writes` and save. The
  choice applies as soon as it is made, so the save already runs at the new
  level.
- Or set `zorro3_write` in `ZZ9000.CFG` with the SD card in another computer,
  and switch the Amiga off and on.

The firmware applies the key at cold boot. The bitstream starts at `safe`, and
the firmware leaves it there when a `zorro3_write` line holds anything but
`safe`, `fast` or `fastest`, when the file is longer than the 8 KiB the
firmware reads, or when it could not read the SD card or the file at boot. The
serial console line `[CFG] Zorro III memory writes:` names the level in use,
and says when the file asked for `fastest` and the bitstream lacks it. An
Amiga reset keeps the level in use.

A program can read and change the level of the running card. Write key 50
(`ZZ9K_CFG_KEY_Z3_WRITE`) as a 16-bit word to board offset `0xE8` and read
the 32-bit group back. The lower half is 1 when the bitstream has two write
paths, and the upper half is then the level in use: 0 (`ZZ9K_Z3_WRITE_SAFE`),
1 (`ZZ9K_Z3_WRITE_FAST`) or 3 (`ZZ9K_Z3_WRITE_FASTEST`). To change it, write
one of the three values as a 16-bit word to board offset `0x140`
(`ZZ9K_REG_Z3_WRITE`); other values are ignored. The change applies from the
next bus cycle and leaves the file as it is. Read the level back to see
whether the card took `fastest`. From a shell, `zz9k-busprobe mode` shows and
sets the level, and `zz9k-busprobe verify` writes to the card and reads back
at the level in use; see
[Zorro III bus probe](zorro-bus-probe.md#use-it-from-the-amiga).

## Fast RAM, network, and SD boot

| Key | Accepted values | Effect |
|---|---|---|
| `fast_ram` | `on`, `off`, `1`, `0` | Requests Zorro III Fast RAM on a supporting image. |
| `mac` | Six hexadecimal octets separated by `:` or `-` | Overrides the Ethernet MAC address. |
| `hdf` | `off`, or a root-level filename up to 63 printable ASCII characters | Selects the SD-boot HDF. `off` disables SD boot. The default HDF name is `zz9000.hdf`. |

`hdf` names cannot start with `.` or include a path separator, drive prefix,
`#`, `;`, whitespace, or non-printable ASCII.

The same FAT partition can hold AAR block stores: image files in the folder
`AAR/BLOCK` that ARM apps open as disks. `zzsd.device` serves only the HDF,
and the HDF is never a block store. The firmware does the SD card work of
both, and of firmware updates and `ZZ9000.CFG` saves, one after the other,
so they never touch the card at once. Raw configuration reads and SD boot
commands also stay pending while a core-1 job owns the card. The Amiga can
keep reading their status while it waits. Make stores with
[`zz9k-blockstore`](../sdk/docs/zz9k-blockstore.md); the firmware does not
create the folder on its own.

Fast RAM stays disabled unless a valid `fast_ram = on` decision is available.
The Fast RAM loader runs before the Zorro slot is advertised, and runs again
on a later warm reset. A missing, malformed, unreadable, truncated, or
too-slow configuration leaves Fast RAM disabled for that pass. Firmware also
requires the bitstream's `MNTZORRO_REG7` Fast-RAM-base capability, so current
firmware withholds Fast RAM from an older bitstream even when the
configuration requests it. On an unstable 68040/68060 system, remove
`fast_ram` or set it to `off`, then reboot.

Software reboot is unavailable once the card has advertised Fast RAM;
see [Restarting the card after an update](modules.md#restarting-the-card-after-an-update).

Fast RAM needs the bitstream and RTG driver that belong to the installed
firmware. Firmware 2.9.0 and later use a different Fast RAM location and the
RTL capability that guards it; install the matching set before enabling
`fast_ram`.

## ZZ9000AX audio

The audio control plane stores eight scenes, an active scene, a baseline,
per-card clean ceilings, and a boot limiter threshold. Values are decimal.

| Key or family | Accepted values | Effect |
|---|---|---|
| `audio_active` | `0`–`7` | Scene selected at boot and after each Amiga warm reset. |
| `audio_baseline` | Unsigned 16-bit decimal | Paula/AX balance packed as `paula*256+ax`, with each leg `0`–`255`; 127 is 0 dB. |
| `audio_separation` | `0`–`100` | Stereo separation of all card output, Paula and AX alike, in percent. 100 (the default) is full stereo; 0 is mono. About 70 suits headphones. Firmware applies it at boot, and an audio scene save writes it back. |
| `audio_limiter` | `1`–`100` | Limiter threshold in hundredths of full scale. Absent or invalid uses 47 (0.47 FS); 95 suits the new ZZ9000 Audio card. |
| `audio_ceiling_paula` | `1`–`4095` | Measured clean Paula-only ceiling. |
| `audio_ceiling_ax` | `1`–`4095` | Measured clean AX-only ceiling. |
| `audio_scene<N>_lpf` | `N` = `0`–`7`; `1`–`23900` | Low-pass cutoff in Hz. `23900` is the DSP default. |
| `audio_scene<N>_eq01`, `_eq23`, `_eq45`, `_eq67`, `_eq89` | `N` = `0`–`7`; packed pair with each field `0`–`100` | EQ bands, packed as `hi*128+lo`; 50 is 0 dB. |
| `audio_scene<N>_out` | `N` = `0`–`7`; packed pair with each field `0`–`100` | Prefactor and volume, packed as `prefactor*128+volume`. |
| `audio_scene<N>_pan` | `N` = `0`–`7`; `0`–`100` | Stereo pan: 0 left, 50 center, 100 right. |
| `audio_scene<N>_nm1` through `_nm8` | `N` = `0`–`7`; packed printable-ASCII pair | Scene name chunks, packed as `c1*256+c2`. `0` ends the name. |

The firmware weights Paula by `audio_ceiling_ax/audio_ceiling_paula`, caps
each leg at its configured ceiling, then limits the combined output. Both
ceiling keys must be present for either to take effect. The fallback ceilings
are Paula 48 and AX 80, measured on one R1 card. They do not guarantee a clean
limit on every board. With no saved baseline, the fallback mix is Paula 36 and
AX 72, for weighted level 132/160. Saved ceiling and baseline values take
precedence, including older 256/256 or 192/255 values. Recalibrate instead of
raising a ceiling to hide distortion.

LPF, EQ, prefactor, and volume process the shared Paula/AX output. Absent
scene keys keep the firmware defaults, and a stored scene that fails
validation is replaced by its default scene. The active saved scene is
applied at cold boot and after each Amiga warm reset, before an application
can allocate the audio device.

### HDMI audio

| Key | Accepted values | Effect |
|---|---|---|
| `hdmi_audio` | `on`, `off`, `1`, `0` | `on` asks for the line output mix on HDMI as well, as 48 kHz, 16-bit stereo PCM. Absent or `off` keeps the DVI output. |

The bundled bitstreams use stereo I2S for AX recording even with HDMI audio
off. Install or roll back the firmware and bitstream together: older
firmware sends TDM8, which the new recording path cannot receive.

HDMI audio needs all of the following:

- A ZZ9000AX.
- A digital audio connection to the card's HDMI transmitter. The
  [stock ZZ9000AX installation](https://mntre.com/documentation/zz9000ax-manual-r1.pdf)
  does not make one. MNT's
  [R-3 manual](https://mntmn.com/media/ZZ9000_info_md/zz9000-manual-r3.pdf)
  lists J7 as the transmitter's digital audio input, introduced in R-2. The
  key does not create the connection, and the firmware cannot detect it.
- A bitstream that advertises the AX stereo capability (`MNTZORRO_REG7` bit
  26). With any other bitstream the firmware leaves the output as DVI and
  sends no audio.
- A display that accepts audio over HDMI. Leave the key off for a DVI-only
  display.

If you hear interference over HDMI, switch off the Amiga and check the
wiring between the ZZ9000 and the ZZ9000AX. Keep the digital audio leads
close together with a ground wire alongside them. In
[one wired setup](https://github.com/BlitterStudio/zz9000-firmware/issues/65#issuecomment-8260779624),
twisting the existing bundle of Dupont leads to the AX a few turns
eliminated the noise without adding another ground wire.

The firmware reads the key at cold boot. `REG_ZZ_CONFIG_KEY` query 51
(`ZZ_CONFIG_KEY_HDMI_AUDIO`) reports the file's setting, 1 or 0, and reports
it as absent when the file does not set the key. It does not show whether the
card is sending audio.

Audio Save keeps the line. In ZZTop 3.5 or later, choose **Audio** >
**HDMI audio** and click **Save**. **Default (off)** removes the line.
Older versions of ZZTop drop `hdmi_audio` when you save Settings or
Scandoubler changes. Add the line again after using them.

## AGA video-slot capture

The `zorro3-aga` bitstream captures AGA pixels from the 28 MHz video-slot
signal. Its capture MMCM runs at about 908–916 MHz with one capture clock per
source pixel. E7M bitstreams remain the route for the A3000 and other
machines, and the fallback on an A4000. Configuration cannot change the clock
source.

Build the release AGA bitstream on a Vivado 2018.3 host:

```bash
./build_variant_bitstreams.sh zorro3-aga
```

For a separate Windows diagnostic image, run:

```powershell
.\build_bitstream.ps1 -CaptureC28
```

The diagnostic output is
`bootimage_work/capture-c28/zz9000_ps_wrapper.bit`, separate from packaged
release bitstreams. Package it with matching ARM firmware by passing both
`--bitstream` and a separate `--output` path to `build_bootimage.sh`.

Use the matching `ZZCapture` tool from
[zz9000-drivers](https://github.com/BlitterStudio/zz9000-drivers) to inspect
clocks and calibrate a still SuperHires pattern. It checks raw RGB values and
frame stability, sweeps the phase circle, refines clean boundaries, and
retests the midpoint. On success it prints `videocap_c28_phase`; saving is
explicit. Run `Stack 32768` in the Amiga Shell before calibration or applying
a phase.

`videocap_c28_phase` and `videocap_phase` use different phase units. Keep
both when saving unrelated settings. Calibrate on affected PAL and NTSC
machines after cold and warm boots, then check lores, hires, SuperHires,
progressive, interlaced, filtered, and full-detail output. Calibration checks
raw input pixels only. It does not qualify vertical geometry or the HDMI path
after capture. Keep a working `BOOT.bin` for recovery.

## Custom Picasso96 modelines

`ZZ9000.card` 2.11 or later, with firmware that advertises
`ZZ_FW_CAP_CUSTOM_MODE` (capability bit 7), accepts custom progressive RTG
timings, including 960x720. The driver sends active dimensions, sync
positions, totals, common sync polarity, and a legal pixel-clock PLL tuple
through the custom-mode register window.

| Property | Limit |
|---|---|
| Active size | Width 320–2560 pixels, aligned to 8; height at least 200 |
| Porch and sync | Positive front porch, sync width, and back porch on both axes |
| Total dimensions | At most 4095 |
| Pixel clock | 25–165 MHz; achieved PLL clock must be within 0.5% of the request |
| Scan and sync polarity | Progressive only; HSync and VSync use the same polarity |

Firmware stages a full modeline before applying it. Invalid or incomplete
requests leave the live mode unchanged. A PLL lock failure restores the
previous output. Video interrupts are deferred during the transaction; audio
and other interrupts stay enabled. Packaged presets keep their output timings
and their original P96 polarity flags.

Use P96's temporary test display before saving a custom mode. Firmware
acceptance does not mean the monitor supports the mode. Back up `BOOT.bin`,
`ZZ9000.card`, and P96 settings first. See the
[driver instructions](https://github.com/BlitterStudio/zz9000-drivers#picasso96-graphics).

## USB host stack

Install the USB driver and firmware from the same release. The matched pair
negotiates USB proxy protocol v2 before advertising persistent interrupt,
simple ISO, or realtime ISO support. The driver leaves capabilities disabled
when the firmware does not advertise the required support.

The transport supports control, bulk, persistent interrupt, and high-speed or
split full-speed ISO IN/OUT. Full-speed ISO needs a high-speed hub transaction
translator. Direct low-speed devices remain unadvertised. MIDIStreaming uses
its descriptor-defined bulk endpoints; enabling USB-audio ISO does not reroute
MIDI through ISO.

Host-side models cover mailbox ownership, EHCI retirement, error mapping,
periodic cadence, ISO descriptors and batches, and stop/reset races. They do
not qualify physical devices. Consult the drivers repository's
[`docs/usb-qualification-matrix.md`](https://github.com/BlitterStudio/zz9000-drivers/blob/master/docs/usb-qualification-matrix.md)
for hardware evidence and unavailable topologies. Run the matched `ZZDiag`
binary on AmigaOS to collect driver and firmware capabilities, epochs,
counters, queue state, schedule bits, and recent events.

## Amiga MMU and cache settings

On 68040/68060 systems, configure every pure ZZ9000 RAM window in the
Amiga-side MMU tool. For optional Zorro III Fast RAM, `Writethrough` has shown
the best recorded performance because reads can use cache while writes reach
the board immediately. In MuLibs/MMULib terms:

```text
For 28014 5 SetCacheMode {base} {size} Valid Writethrough
```

Avoid `CopyBack` for ZZ9000 RAM unless the driver and workload are known to be
cache-coherent. Keep MMIO, register, boot, USB, Ethernet, and other FPGA/ARM
shared windows cache inhibited or data no-cache. If `Writethrough` is unstable,
use `Data NoCache` or `CacheInhibit` for the configured Zorro RAM range. Leave
instruction cache enabled. 68030 systems do not need this workaround.
