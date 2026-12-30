# ZZ9000 SDK v2 release smoke checklist

Use this procedure to qualify a packaged SDK v2 release with its matching
SDK-service firmware on AmigaOS. Run the commands from the installed package
and replace the example paths with files that load on the test machine.

The checklist covers the full service set on Zorro III. For Zorro II, read
the [Zorro II service matrix](zz9k-zorro2-services.md) first and run only the
steps marked for its layout. Low-level tools that use the default shared heap
are Zorro III diagnostics.

## Procedure

1. Check the service contract.

   ```text
   zz9k-services --check-release
   zz9k-services --all
   zz9k-info
   ```

   Expected result: `zz9k-services --check-release` exits with status
   `0` and ends with `release check ok`. `zz9k-services --all` and `zz9k-info`
   complete without mailbox or query errors and report the available services,
   capabilities and memory information. A missing required capability, service
   flag, opcode range or major-version match blocks the release pair. On
   Zorro II, `APERTURE_LAYOUT` must be present; Zorro III does not advertise
   that Zorro II-only capability. When the firmware reports a build id,
   `zz9k-info` prints it before the `SDK ABI` line as `Firmware build:`
   followed by 12 hex digits, with ` (modified)` appended for an image built
   from a tree with local changes. Firmware that reports no build id gets no
   such line.

2. Run the core surface checks on Zorro III.

   ```text
   zz9k-smoke
   zz9k-surface-info
   zz9k-surfaceops --hold-ticks 0 --loops 1000 --stats --stats-interval 100
   ```

   Expected result: each command completes without a timeout or SDK
   status error. `zz9k-surfaceops` reports loop progress with no failed
   operations, and the RTG display stays usable afterwards. On Zorro II, use
   `zz9k-info` and the client checks below instead; `zz9k-smoke` asks for
   buffers from the default shared heap.

3. Run the Zorro III crypto vectors.

   ```text
   zz9k-hash --alg sha256
   zz9k-hash --alg sha1
   zz9k-hash --alg poly1305
   zz9k-chacha
   zz9k-aead
   ```

   Expected result: every built-in hash, ChaCha20 and AEAD vector
   passes. A digest or vector failure blocks archive and TLS qualification. On
   Zorro II, use the accelerated AmiSSL provider self-test or an HTTPS GET
   through an AmiSSL TLS application instead. With the drop-in
   `amissl.library` installed, follow the hardware check in
   [`zz9k-amissl-provider.md`](zz9k-amissl-provider.md); its self-test reports
   `encrypt via 'zz9000'` and `ALL PASS` when offload is active.

4. Test compression and archives.

   ```text
   zz9k-inflate --selftest
   zz9k-archive l Work:Archives/test.zip
   zz9k-archive t Work:Archives/test.zip
   zz9k-archive x --dry-run -o RAM:zz9k-smoke Work:Archives/test.zip
   zz9k-archive l Work:Archives/test.lha
   zz9k-archive t Work:Archives/test.tar.gz
   zz9k-archive l Archives/split-deflate.7z
   zz9k-archive t Archives/split-deflate.7z
   zz9k-archive x --dry-run -o RAM:zz9k-split Archives/split-deflate.7z
   zz9k-archive l Archives/split-lzma.7z
   zz9k-archive t Archives/split-lzma.7z
   zz9k-archive x --dry-run -o RAM:zz9k-split Archives/split-lzma.7z
   zz9k-archive l Archives/split-lzma2.7z
   zz9k-archive t Archives/split-lzma2.7z
   zz9k-archive x --dry-run -o RAM:zz9k-split Archives/split-lzma2.7z
   ```

   Expected result: `zz9k-inflate --selftest` completes its built-in
   payload checks. Each archive command finishes without CRC, path-safety or
   unexpected unsupported-method errors. The packaged `split-*.7z` fixtures
   list two files. `--dry-run` must not create or overwrite output files.
   Run the archive cases on Zorro II; `zz9k-inflate --selftest` is a Zorro III
   diagnostic.

5. Activate the JPEG, PNG and MP3 DataType descriptors when they are not
   already active.

   ```text
   copy Storage/DataTypes/ZZ9000-JPEG#? TO DEVS:DataTypes/
   copy Storage/DataTypes/ZZ9000-PNG#? TO DEVS:DataTypes/
   copy Storage/DataTypes/ZZ9000-MP3#? TO DEVS:DataTypes/
   AddDataTypes DEVS:DataTypes/ZZ9000-JPEG
   AddDataTypes DEVS:DataTypes/ZZ9000-PNG
   AddDataTypes DEVS:DataTypes/ZZ9000-MP3
   AddDataTypes LIST
   ```

   Expected result: the descriptors from `Storage/DataTypes` are active, and
   `AddDataTypes LIST` shows `ZZ9000-JPEG`, `ZZ9000-PNG` and `ZZ9000-MP3`.

6. Check direct image decoding, the viewer and the picture DataType.

   ```text
   zz9k-jpeg Work:Pictures/test.jpg
   zz9k-jpeg --fb --hold 200 Work:Pictures/test.jpg
   zz9k-png Work:Pictures/test.png
   zz9k-png --fb --hold 200 Work:Pictures/test.png
   zz9k-pngdecode Work:Pictures/test.png
   ZZView Work:Pictures/test.jpg Work:Pictures/test.png Work:Pictures/test.webp
   zz9k-dtprobe --client Work:Pictures/test.jpg
   zz9k-dtprobe --client Work:Pictures/test.png
   MultiView Work:Pictures/test.jpg
   MultiView Work:Pictures/test.png
   ```

   Expected result: the listed decoders complete without SDK status errors.
   `ZZView` opens one resizable window and its next/previous keys move
   between the images. Use a JPEG larger than the screen. Choose View >
   Actual Size, scroll to the bottom right and resize the window. Check
   that the last row and column remain reachable. Tap each arrow and
   check that the picture moves in steps between the start and end points.
   Drag the knob during a pan and check that the picture follows it while
   the button is down and stays in place on release. Enlarge the window,
   pan diagonally, then cover part of it with another window and scroll.
   Uncover it and check for stale pixels at the edges. Zoom in and out
   with `+` and `-`. Check the center and the percentage in the title.
   Point at an off-center detail and roll the wheel up and down. Check
   that the detail stays under the pointer and each notch moves one step.
   At 200%, hold the left button and drag the picture diagonally. Check
   that the picture follows the pointer, both scrollbars move, and the
   picture stops when you release the button.
   Compare the result with View > Redraw, including after covering and
   uncovering part of the window. Repeat at 125% and 150% and check for
   seams or shifted pixels.
   Uncheck View > Wheel Zoom and scroll vertically at Actual Size.
   Repeat in fullscreen, then return to the window and enable Wheel Zoom.
   Press `F` and check the proportions. Set Slideshow to 2 seconds and
   press `S`. Check that it loops through the list. Press Return and
   check that the pictures keep changing without borders. Press Esc to
   restore the original window, then `S` to stop. Wait another interval.
   The picture should stay put.
   Choose Project > Open and select one ILBM picture. The title should
   say `DataType`. Check that the slideshow cannot start. Zoom in, pan,
   then zoom out and check that the bitmap follows the new position.
   On a Zorro III board with a deep RTG screen, try an opaque ILBM and
   a masked one. Check the colours at Actual Size and the edges at 200%.
   Switch to Actual Size before opening the opaque picture. If its bitmap
   is in graphics memory, `zz9k-info` should show no extra surface until
   the first zoom that scales the picture. If the DataType supplies RGB
   pixels, further zooms should reuse that surface. Compare the masked
   picture with the DataType's software output.
   In Fit, choose Redraw twice. With enough graphics memory the second
   redraw should need no new scale requests. Switch to a different picture
   of the same size and check that Redraw shows the new picture.
   Cancel another Open and confirm the same picture remains. Close the
   viewer and check that `zz9k-info` reports the same number of surfaces
   in use as before. Start `ZZView` without arguments and check that
   the requester opens. Cancel, then double-click the ZZView icon on
   Workbench and check that the same requester opens.
   On an idle Workbench, note the open counts of `asl.library` and
   `gadtools.library` before starting the viewer. Open a PNG and quit
   without using Open. Repeat with Project > Open, then cancel and quit.
   Also quit with `Q` during a fullscreen slideshow. Check that the library
   and `timer.device` open counts return to their starting values after exit.
   `zz9k-pngdecode` reports that the one-shot and session
   pixels match and ends with `one-shot PNG decode ok`. On firmware without
   `ZZ9K_SERVICE_FLAG_IMAGE_PNG_ONE_SHOT` it stops with `this firmware has no
   one-shot PNG decode`, which is not a failure of that firmware.
   Check JPEG, PNG and WebP in RGB555 (15-bit), RGB565 (16-bit) and
   BGRA8888 (32-bit) RTG modes. Check that resize and occlusion redraw through
   visible clips and leave the surrounding RTG contents intact. MultiView and
   `zz9k-dtprobe --client` display JPEG and PNG through `zz9k-picture.datatype`.

   On Zorro II, skip the plain `zz9k-jpeg` command, because it writes its
   output tiles to the default heap. `zz9k-jpeg --fb`, both `zz9k-png` forms
   and the direct decoders in `ZZView` each ask for a 32 KiB host-window
   staging buffer. On a 16 KiB window check the viewer's DataType fallback
   instead. Run the DataType clients on every layout, and `zz9k-pngdecode` when
   the file fits the free host window. While those clients run, `zz9k-info`
   must keep reporting an active acknowledged layout, and the host-window free
   space must return after close.

7. Check the optional MP3 sound DataType.

   ```text
   AddDataTypes LIST
   MultiView Work:Audio/test-bare.mp3
   MultiView Work:Audio/test.mp3
   ```

   Expected result: `AddDataTypes LIST` routes `ZZ9000-MP3` to
   `zz9k-sound.datatype`, and both an untagged Layer III file and a file with a
   leading ID3v2 tag open through the system `sound.datatype`. On version 47,
   stereo output uses 16-bit left and right planes at the source rate; earlier
   versions use planar 8-bit mono. Repeated open and dispose cycles leave free
   memory stable. Layer II files and bare ID3 data must not be claimed.

   If a Layer III file does not open, check that its first frame immediately
   follows its ID3v2 tag. The recognition hook does not scan for a later frame.
   See [zz9k-sound-datatype.md](zz9k-sound-datatype.md).

8. Check the FLAC and Ogg Vorbis descriptors.

   ```text
   copy Storage/DataTypes/ZZ9000-FLAC#? TO DEVS:DataTypes/
   copy Storage/DataTypes/ZZ9000-OggVorbis#? TO DEVS:DataTypes/
   AddDataTypes DEVS:DataTypes/ZZ9000-FLAC DEVS:DataTypes/ZZ9000-OggVorbis
   MultiView Work:Audio/test.flac
   MultiView Work:Audio/test.ogg
   ZZPlay --audio=ahi Work:Audio/test.flac
   ZZPlay --audio=ahi Work:Audio/test.ogg
   ```

   Expected result: `AddDataTypes LIST` routes `ZZ9000-FLAC` and
   `ZZ9000-OggVorbis` to `zz9k-sound.datatype`; Ogg Opus and Ogg-FLAC are not
   claimed. On firmware that does not advertise the `FLAC_STREAM` or
   `VORBIS_STREAM` capability, the DataType refuses the accelerated path with
   `ERROR_NOT_IMPLEMENTED`.

9. Check audio decoding and output.

   ```text
   zz9k-mp3 --stats Work:Audio/test.mp3
   zz9k-mpega-smoke --trace --null-api-check
   zz9k-mpega-smoke --trace --stream-info --stats --freq-max 0 --frames 100 Work:Audio/test.mp3
   ZZPlay --audio=ahi Work:Audio/test.mp3
   ZZPlay --audio=mhi Work:Audio/test.mp3
   ZZPlay --audio=auto Work:Audio/test.mp3
   ZZPlay --audio=none --benchmark Work:Audio/test.mp3
   ZZPlay --audio=ahi Work:Video/test.mpg
   ```

   Expected result: `zz9k-mp3 --stats` reports decoded frames and
   samples without stream-status errors. `zz9k-mpega-smoke --trace
   --null-api-check` prints `null-api check ok`; the stream-info run reports
   the installed `mpega.library` version and revision and finishes without a
   decode error. AHI plays the complete MP3 without a truncated tail. On
   ZZ9000AX with `mhizz9000.library`, explicit MHI and `AUTO` use MHI without
   AHI ownership; `AUTO` may fall back before playback if MHI is unavailable.
   The `--audio=none --benchmark` run finishes without opening an audio backend.

   On Zorro II, omit `zz9k-mp3`. On the 16 KiB generation-2 window,
   `mpega.library` and ZZPlay with AHI cannot allocate their 32 KiB PCM rings
   (`mpega.library` then hands the stream to `LIBS:mpega-software.library` if
   it exists). Qualify accelerated MP3 there through MHI.

10. Check MPEG-1 Program Stream video and P96 PIP.

    ```text
    ZZPlay --fps Work:Video/test.mpg
    ZZPlay --benchmark Work:Video/test.mpg
    ```

    Expected result: ZZPlay identifies the stream and reports `direct
    planar overlay`. Inspect the pixels before you treat FPS output as a pass.
    At 1:1 and after resizing, colours, horizontal placement and all rows are
    correct. Moving, resizing, obscuring and closing the PIP leave the desktop
    clean, the pointer stays on top, and paced and benchmark playback finish
    without SDK errors.

    Resize the PIP away from the source dimensions and return it to 1:1. During
    playback, cycle `ZZScanlines` modes, bring a native PAL/NTSC screen forward,
    then return to the P96 RTG screen. Neither transition may expose stale PIP
    or RTG pixels.

    On Zorro II, ZZPlay plays video only on an acknowledged generation-1 4 MiB
    layout. There, use an aligned source that fits the 224 KiB pool, such as
    352x288 YUY2; 640x360 must fail without reserving memory or changing
    overlay state. The 2 MiB profile has no PIP pool, and the generation-2
    layouts refuse video, so skip this step on them.

    Play a Transport Stream the same way, for example `ZZPlay --fps
    Work:Video/test.ts` for an MPEG-2 or MPEG-1 video with MP2 audio. ZZPlay
    must not report that the firmware refused the stream. The overlay
    behaviour is the same as for the Program Stream and the audio is in sync.
    Also remux an MPEG-1 video with MP2 audio using
    `ffmpeg -i test.mpg -map 0 -c copy -f mpegts -mpegts_m2ts_mode 1 test.m2ts`.
    Play `test.m2ts` with `ZZPlay --fps`. Check the frame count and audio
    against `test.mpg` even if FFmpeg marks both tracks as private data.

11. Check ZZPlay network playback. This needs a running TCP/IP stack;
    the `https://` part also needs AmiSSL 6.1 or later. Use an MP3 station that
    the test network reaches.

    ```text
    ZZPlay http://<station>/stream
    ZZPlay https://<station>/stream
    rx "address ZZPLAY SERVICES"
    ```

    Expected result: both streams play with the station name in the
    playlist and the current track in the title line, and Stop ends them
    cleanly. With ZZPlay open, **Browse...** (Amiga-R) lists Internet radio
    and Plex Media Server, the radio's **Top voted** folder fills, and a
    station from it plays. `SERVICES` returns `plex` and `radio` lines.
    Without AmiSSL, the `https://` item fails with a message and `http://`
    still plays.

12. Check the ARM app runtime on Zorro III. Install `Libs/aar.library` and
    `C/aar-run` from this package, with `zz9k.library` and `mmu.library` (not
    needed on a 68EC030) beside them, and build `hello.elf`, `echo.elf` and
    `ringflood.elf` from `templates/` in
    [BlitterStudio/aar](https://github.com/BlitterStudio/aar).

    ```text
    Stack 32768
    aar-run RAM:hello.elf
    zz9k-app-echo-test RAM:echo.elf 300
    zz9k-app-ringtest RAM:ringflood.elf 10
    ```

    Expected result: `aar-run` returns after `hello.elf` exits, and
    `zz9k-app-echo-test` ends with `zz9k-app-echo-test: PASS (300 messages)`.
    The echo test covers the library's open, load, start, 32-byte message
    exchange under the message credit, stop, status and close. A failure
    reports the last recorded phase; keep the trace lines printed before it.

    `zz9k-app-ringtest` runs three phases: 1.5 s idle, where the app only
    answers pings; the flood, 10 seconds here, where the app keeps the
    app-to-host ring full; and 1.5 s idle again. It ends with
    `zz9k-app-ringtest: PASS`. Its report lists sequence gaps, wrong-byte
    messages, counter-word reads that ran backwards or lagged a delivered
    message, mode-change acknowledgements, and ping round trips per phase. The
    tool reads the counter word through a cache-inhibited mapping from
    `aar.library`; without that mapping the run fails with
    `the app has no usable counter block`.

    Ping round trips are two figures. The idle figure times the ring and the
    app's wake-up, and `MAXLAT=<ms>` limits it (for example `MAXLAT=5` fails
    the run when an idle ping takes over 5 ms). The flood figure is queueing
    delay: during the flood each PONG waits behind a full ring of DATA and the
    68k's drain, so it has no limit and is not a transport bound.

    The run passes only when every error count is zero and it shows coverage:
    the app's DONE message, at least 100 counter reads, and at least 3
    answered pings in each phase. Missing coverage is a FAIL. Each PONG must
    answer a ping that was sent; unmatched or duplicate PONGs and a PONG count
    that differs from the app's DONE fail the run. Every ping that was sent
    must be answered, after a 0.5 s grace for replies in flight after the last
    ping; the `unanswered` count in the report must be 0, because that is what
    shows host-to-app delivery. Each mode change must be acknowledged with the
    DATA count the 68k has seen, and no DATA may follow the acknowledgement of
    QUIET. Keep the report. Run it once on an idle Amiga and once with a
    CPU-heavy task running; a late ring shows in the idle figure of the loaded
    run.

## Failure routing

- Stop on service discovery, mailbox, capability, opcode or major-version
  failures. Reflash a firmware image from the matching release pair before
  you investigate higher-level clients.
- Route allocation, shared-buffer or surface errors to the memory and surface
  services. A slower `zz9k-surfaceops` run while audio is active is contention
  evidence unless a command times out or returns an error.
- Route crypto-vector and TLS-offload failures to the crypto service and the
  AmiSSL provider. Route archive CRC, path-safety, overwrite-policy or
  streamed-extraction failures to `zz9k-archive`.
- Route direct image decode failures to the image service or shared-buffer
  path; route MultiView-only failures to `zz9k-picture.datatype`.
- Route AHI failures to accelerated decode or AHI output, MHI-only failures to
  `mhizz9000.library` and ZZ9000AX ownership, and MPEGA-only failures to
  `mpega.library`.
- Route network-only ZZPlay failures (files play, streams do not) to the
  TCP/IP stack, AmiSSL or the station before the audio services. Browse
  failures while streams work belong to the service modules.
- Treat corruption outside the PIP as a stop condition. Keep the UART log
  and the exact artifact hashes.
- Route `aar-run` load or exit failures to the app runtime and launcher, and
  `zz9k-app-echo-test` failures to `aar.library` (its ZZ9000 platform layer,
  `aar_zz9000`). Keep the `[app]` lines from the UART log. When the echo test
  passes and `zz9k-app-ringtest` fails, route lost or wrong messages and a
  backwards or lagging counter to the queue pair and the memory mapping of the
  host-visible blocks (the cache-inhibited mapping the platform layer makes),
  not to the transport library.
