# ZZ9000 firmware documentation

[BUILD.md](../BUILD.md) covers toolchains, builds, and the host test suites.
[LICENSING.md](../LICENSING.md) covers the licences of the firmware, the SDK,
and programs that use the card.

## Set up the card

| Document | Contents |
| --- | --- |
| [configuration.md](configuration.md) | `ZZ9000.CFG` settings: native video capture, scanlines, Fast RAM, network, SD boot, audio, the RasterIX and ARM CPU clocks, Zorro II and III write timing, AGA video-slot capture, Picasso96 modelines, USB, and Amiga MMU and cache settings. |

## Write Amiga programs that use card services

| Document | Contents |
| --- | --- |
| [sdk/README.md](../sdk/README.md) | SDK v2 layout, the AmigaOS package, and how to build it. |
| [zz9k-library.md](../sdk/docs/zz9k-library.md) | `zz9k.library`: headers, calls and service jobs; `aar.library`'s ZZ9000 platform layer. |
| [zz9k-zorro2-services.md](../sdk/docs/zz9k-zorro2-services.md) | Which services work in the Zorro II host window. |
| [zz9k-crypto-acceleration.md](../sdk/docs/zz9k-crypto-acceleration.md) | Mailbox crypto operations. |
| [zz9k-amissl-provider.md](../sdk/docs/zz9k-amissl-provider.md) | The OpenSSL 3 provider for AmiSSL applications. |
| [zz9k-picture-datatype.md](../sdk/docs/zz9k-picture-datatype.md) | `zz9k-picture.datatype` for JPEG, PNG, and WebP. |
| [zz9k-sound-datatype.md](../sdk/docs/zz9k-sound-datatype.md) | `zz9k-sound.datatype` for MP3, FLAC, and Ogg Vorbis. |
| [zz9k-blockstore.md](../sdk/docs/zz9k-blockstore.md) | `zz9k-blockstore`: create, list, delete and protect the AAR block stores in `AAR/BLOCK` on the SD card, which ARM apps open as disk images. |
| [zz9k-voice.md](../sdk/docs/zz9k-voice.md) | The ZZ9000AX voice engine: up to 32 sample voices at 48 kHz driven by timestamped commands through the Voice API, with `zz9k-voiceplay`; the AHI hardware-mixing modes use it. |
| [zz9k-media-output.md](../sdk/docs/zz9k-media-output.md) | Media sessions that write scaled INDEX8, planar, RGB565 or RGB555 pictures into a shared buffer, with `zz9k-mediaout`. |
| [zz9k-media-subpicture.md](../sdk/docs/zz9k-media-subpicture.md) | Media sessions that draw DVD subtitles and menu highlights over the picture, on the overlay and in a shared buffer: the commands, timing, stills and timeline jumps, limits and costs, with `zz9k-subpic`. |
| [zzplay.md](../sdk/docs/zzplay.md) | The ZZPlay media player. |
| [zz9k-68k-offload.md](../sdk/docs/zz9k-68k-offload.md) | The experimental 68k runner and offload model. |
| [zz9k-modules.md](../sdk/docs/zz9k-modules.md) | Service manifests and the service registry helpers. |
| [zz9k-vendor-services.md](../sdk/docs/zz9k-vendor-services.md) | The vendor service namespace. |
| [zz9k-release-smoke.md](../sdk/docs/zz9k-release-smoke.md) | The release check for a packaged SDK and matching firmware. |

## Write ARM apps for core 1

| Document | Contents |
| --- | --- |
| [AAR standard](https://github.com/BlitterStudio/aar/blob/main/spec/aar.md) | The normative AAR specification, including apps, the Amiga client library and transport. |
| [aar-run manual](https://github.com/BlitterStudio/aar/blob/main/client/run/README.md) | The reference launcher, shipped by the SDK as `Docs/aar-run.guide`. |
| [aar-developer-guide.md](https://github.com/BlitterStudio/aar/blob/main/docs/aar-developer-guide.md) | Building (including freestanding apps), running, memory, scheduling, bit-identical maths, and porting apps. |
| [aar-api.md](https://github.com/BlitterStudio/aar/blob/main/docs/aar-api.md) | Every `aar_*` call and `AAR_*` constant, with the ZZ9000 notes and extension table. |
| [app-runtime.md](app-runtime.md) | The firmware and client contract: AAR, process records and handles, admission, limits and leases, address spaces, transport, teardown, and the SVC interface. |
| [host-runner/README.md in BlitterStudio/aar](https://github.com/BlitterStudio/aar/blob/main/host-runner/README.md) | Running apps on a PC with the host runner. |
| [templates/README.md in BlitterStudio/aar](https://github.com/BlitterStudio/aar/blob/main/templates/README.md) | The app templates, including the freestanding, FPU probe, and ring conformance apps. |

## Work on the firmware

| Document | Contents |
| --- | --- |
| [memory-map.md](memory-map.md) | DDR reservations, the linker image, the record arena and the card pool. |
| [modules.md](modules.md) | Module runtime v2: verified, on-demand codec `.ZZM` modules, service tables and allocation; the CRC check of firmware-update data, the guarded card reboot, and the firmware build id and scroll copy queries. |
| [audio-fabric.md](audio-fabric.md) | Mixing SDK playback, direct-ring audio and the voice engine into the TX ring. |
| [audio-conversion.md](audio-conversion.md) | PCM rate conversion to and from the 48 kHz period. |
| [audio-saturation-ceiling.md](audio-saturation-ceiling.md) | Paula and AX saturation calibration. |
| [ahi-recording-protocol.md](ahi-recording-protocol.md) | The ZZ9000AX recording ring and its protocol. |
| [native-p96-pip.md](native-p96-pip.md) | The Picasso96 PIP overlay plane. |
| [scanout-format.md](scanout-format.md) | The scan-out format override: showing a 16-bit RTG screen as big-endian RGB 4-4-4-4 with `REG_ZZ_SCANOUT_FORMAT`. |
| [async-blit.md](async-blit.md) | Drawing after the acknowledge with `REG_ZZ_BLITTER_ASYNC`: the queued blits, their order, and what a driver must do before the 68k touches a bitmap. |
| [p2d-mask.md](p2d-mask.md) | The planar-to-direct blit ops `OP_P2D` and `OP_P2D_MASK`: GFXData fields, source layout and the mask plane. |
| [transparent-blit.md](transparent-blit.md) | The rectangle copy `OP_COPYRECT_TRANSPARENT`, which skips the source pixels of one colour: detection and GFXData fields. |
| [usb-proxy-protocol.md](usb-proxy-protocol.md) | The USB proxy protocol, version 2. |
| [minigl-module.md](minigl-module.md) | `MINIGL.ZZM`: v3 module format, resource services, app GL, transport acquisition and recovery. |
| [minigl-v29-zz9000-transport.md](minigl-v29-zz9000-transport.md) | The MiniGL wire-v9 transport. |
| [zorro-bus-probe.md](zorro-bus-probe.md) | The optional Zorro III bus probe: cycle timing counters and histograms, the experimental write paths, and `zz9k-busprobe`. |
| [testing/pixel-retiming.md](testing/pixel-retiming.md) | FPGA timing evidence for the pixel-domain paths. |
| [testing/zz9000ax-dig0-feasibility.md](testing/zz9000ax-dig0-feasibility.md) | Why `DIG0` alone cannot carry lossless stereo capture. |
