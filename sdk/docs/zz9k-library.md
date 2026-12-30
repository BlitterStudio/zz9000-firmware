# zz9k.library

`zz9k.library` is the AmigaOS 3.x API for SDK v2. It serializes mailbox requests for Amiga programs and provides synchronous, asynchronous and message-port calls for the firmware services described below. New programs should use the library instead of programming the mailbox registers directly.

The current interface is `zz9k.library` version 2, revision 47 (`ZZ9K_LIBRARY_NAME`, `ZZ9K_LIBRARY_VERSION` and `ZZ9K_LIBRARY_REVISION` in `sdk/amiga/include/zz9k/library_vectors.h`). SDK v2 needs firmware with the SDK service registry (service discovery); older firmware cannot run SDK v2 tools or `zz9k.library`. Query capabilities and the service descriptor before using an optional operation.

## Contents

- [Build](#build)
- [Headers and helpers](#developer-headers)
- [ARM app client](#arm-app-client)
- [ABI map](#abi-map) and [library calls](#library-calls)
- [Calling the library](#synchronous-calls)
- [Selecting a card](#selecting-a-card)
- [Memory and surfaces](#shared-buffer-allocation-flags)
- [Image service](#image-scaling) and [video service](#streaming-video-sessions)
- [Audio service](#audio-decode-jobs), [control plane](#audio-control-plane-and-metering), [direct rings](#audio-fabric-direct-ring-plane) and [voice engine](#voice-engine)
- [Codec service](#decompression-jobs) and [crypto service](#crypto-hash-jobs)
- [Asynchronous calls](#async-calls)
- [Library compatibility history](#library-compatibility-history)
- [Cancellation](#async-cancellation), [register clobbers](#register-clobbers) and [example](#example)

## Build

The SDK builds its m68k AmigaOS tools with these flags (plus `-Werror`):

```sh
m68k-amigaos-gcc -fcommon -noixemul -Os -s \
  -Iinclude -Ihost/include -Iamiga/include \
  examples/amiga-library/zz9k-library-demo.c \
  -o build/zz9k-library-demo
```

If you compile `host/src/zz9k_host.c` into your program, GCC's default
`-fno-common` works. Recompile that file when updating an older SDK.
An old object built without `-fcommon` can prevent libnix from opening
`dos.library` and crash the program before `main()`.

The repository build scripts, `scripts/build-m68k-amigaos.sh` and `scripts/build-m68k-amigaos.ps1`, also build the demo:

```powershell
powershell -ExecutionPolicy Bypass -File scripts\build-m68k-amigaos.ps1
```

## Developer Headers

The SDK ships the usual Amiga library metadata next to the inline caller
header:

- `amiga/fd/zz9k_lib.fd` lists the public LVOs for stub generation.
- `amiga/include/clib/zz9k_protos.h` declares the C prototypes.
- `amiga/include/proto/zz9k.h` provides inline m68k calls.

New C programs can include `proto/zz9k.h`. Ported code and build systems that
expect FD and clib files can use those instead.

These files, the headers under `amiga/include/`, `host/include/zz9k/` and
`include/zz9k/` (except `module.h` and `service_registry.h`) and the
header-only helpers are MIT, so a program under any licence can include them
to call `zz9k.library`. `zz9k.library` itself is GPL-3.0-or-later. See
[LICENSING.md](../../LICENSING.md) at the top of the firmware repository
(`Docs/LICENSING.guide` in the SDK package).

`zz9k/sdk.h` is the umbrella include for application code. It pulls in the
SDK v2 ABI, the host, request and reply types, and the helper headers. AmigaOS
programs still include `proto/zz9k.h` to call the resident library.

AmigaOS tools linked with `zz9k_host.o` can call `zz9k_visit_boards` to
inspect AutoConfig entries without opening a mailbox. It visits all matching
Zorro III entries, then all Zorro II entries. Copy any record that must outlive
the callback. `ZZ9K_BOARD_HAS_SDK` means the magic register matched, not that
the firmware supports a particular service. `ZZ9K_BOARD_HAS_AX` reflects
the hardware presence strap and is meaningful only when `ZZ9K_BOARD_HAS_SDK`
is set. The visit does not change the default board used by library calls.

### Text and capability helpers

`zz9k/text.h` holds small header-only text helpers, so a program that only
calls `zz9k.library` does not have to link `zz9k_host.o` to print status
names:

```c
#include "zz9k/text.h"

printf("decode failed: %s (%d)\n", zz9k_status_text(status), status);
printf("surface format: %s\n", zz9k_surface_format_text(surface.format));
printf("service: %s\n", zz9k_service_text(ZZ9K_SERVICE_IMAGE));
```

It also has `zz9k_image_codec_text()` and
`zz9k_compression_algorithm_text()`. `zz9k_known_service_count()` and
`zz9k_known_service_id()` enumerate the built-in service IDs the SDK knows,
for checking the firmware service registry.

The header-only capability helpers are in `zz9k/caps.h`:

```c
#include "zz9k/caps.h"

uint32_t required = ZZ9K_CAP_SHARED_ALLOC | ZZ9K_CAP_IMAGE_DECODE;
if (!zz9k_has_capabilities(caps.capability_bits, required)) {
  uint32_t missing = zz9k_missing_capabilities(caps.capability_bits,
                                               required);
  printf("missing SDK caps: 0x%08lx\n", (unsigned long)missing);
}
```

`zz9k_has_service_flags()` and `zz9k_missing_service_flags()` do the same for
the service descriptor flags that `ZZ9KQueryService()` returns.
`zz9k_capability_name()` and `zz9k_service_flag_name()` return a fixed
command-line name for a known bit, or `0` for an unknown bit:

```c
const char *name = zz9k_capability_name(ZZ9K_CAP_IMAGE_DECODE);
if (name) {
  printf("capability: %s\n", name);
}
```

`zz9k_known_capability_count()` / `zz9k_known_capability_bit()` and
`zz9k_known_service_flag_count()` / `zz9k_known_service_flag()` enumerate
every bit the SDK knows, so a tool needs no table of its own.
`zz9k_service_capability_mask()` and
`zz9k_service_advertised_by_capabilities()` compare the global capability word
with the service descriptors. Each built-in service family has its own
capability bits: core/mailbox, memory, surface, gfx, image, audio, codec,
storage, crypto, diagnostics and module loading. Firmware should advertise a
service only when the matching capability bit is set and `ZZ9KQueryService()`
returns a stable descriptor for it.

### Release check

To check that the SDK and the firmware on a card belong to the same release,
run:

```text
zz9k-services --check-release
```

The command requires service discovery, queries the expected SDK v2 services,
and checks their capabilities, service flags, service version major, opcode
base and opcode count. It also checks capabilities that the firmware
advertises globally:

- `AUDIO_STREAM_DRAIN`, which `mhizz9000.library` requires before it allocates
  a decoder;
- `HOST_WINDOW_HEAP`, which Zorro II MHI and `mpega.library` staging allocate
  from;
- on Zorro II, `APERTURE_LAYOUT`, which makes that mapping verifiable. Zorro
  III firmware does not set this bit.

Missing bits are reported as `release missing firmware capabilities`. The
command exits nonzero on any mismatch. Matching firmware ends with:

```text
release check ok
```

[`zz9k-release-smoke.md`](zz9k-release-smoke.md) is the package-level smoke
pass. It groups the shipped tools by service family and lists the pass signal
and failure routing for each check.

### Surface, image, shared-buffer and crypto helpers

`zz9k/compression.h` builds the shared-buffer descriptors that archive and
datatype tools pass to the codec service. It does not parse archives.

`zz9k/surface.h` sizes SDK surfaces before `ZZ9KAllocSurfaceEx()`:

```c
#include "zz9k/surface.h"

uint32_t pitch;
uint32_t length;
uint32_t format = zz9k_surface_native_rtg_format();

if (zz9k_surface_layout(width, height, format, &pitch, &length)) {
  ZZ9KAllocSurfaceEx(width, height, format, 0, pitch, &surface);
}
```

`zz9k_surface_rect_fits()` and `zz9k_surface_rect_fits_bpp()` check that a
`ZZ9KRect` stays inside a surface's width, height, pitch and length, including
integer overflow. `zz9k_known_surface_flag_count()` /
`zz9k_known_surface_flag()` and `zz9k_surface_flag_name()` give fixed names
for surface flags such as `cpu-visible`, `framebuffer` and `arm-local`.

The same header builds descriptors for common surface operations:
`zz9k_surface_build_fill_desc()`,
`zz9k_surface_build_framebuffer_fill_desc()`,
`zz9k_surface_build_copy_desc()` and
`zz9k_surface_build_framebuffer_backup_copy_descs()`. Its colour helpers pack
fill colours the way the firmware reads them: 32-bit formats use logical
`0xAARRGGBB`, `RGB565` and `RGB555` use packed 16-bit values, and indexed
surfaces use the palette index.

`zz9k/image_geometry.h` holds the rectangle math of the SDK image tools, so
datatypes and viewers can build framebuffer or surface scaler descriptors
without tool code:

```c
#include "zz9k/image_geometry.h"

ZZ9KRect area = { left, top, width, height };
ZZ9KRect draw;
ZZ9KScaleImageClippedDesc desc;

if (zz9k_image_choose_draw_rect_in_area(&area, image_w, image_h, &draw) &&
    zz9k_image_build_clipped_scale_desc(&desc, surface.handle,
                                        image_w, image_h,
                                        &draw, &area,
                                        ZZ9K_SCALE_BILINEAR)) {
  ZZ9KScaleImageClipped(&desc);
}
```

`zz9k/image.h` builds one-shot decode descriptors, image-session begin
descriptors for surface, framebuffer or tile output, and bounded input feed
descriptors.

`zz9k/shared.h` copies CPU-side bytes into or out of `ZZ9KSharedBuffer.data`,
clears ranges and compacts streaming input in a shared buffer. Each helper
checks the range against the mapped buffer and uses volatile byte access:

```c
#include "zz9k/shared.h"

if (!zz9k_shared_copy_to(&input, 0, bytes, byte_count)) {
  /* handle bad shared-buffer range */
}
```

`zz9k/crypto.h` looks up digest sizes and builds descriptors for plain
hashes, HMAC, Poly1305, ChaCha20 streams, ChaCha20-Poly1305 and AES-GCM AEAD,
X25519 and P-256 key exchange, P-256 key generation, modular exponentiation,
and ECDSA-P256 and RSA signature verification:

```c
#include "zz9k/crypto.h"

ZZ9KCryptoStreamDesc stream;

if (zz9k_crypto_build_chacha20_desc(&stream, input.handle, 0,
                                    input.length, output.handle, 0,
                                    key.handle, 0, nonce.handle, 0, 1)) {
  ZZ9KCryptoStream(&stream, &result);
}
```

### Mailbox clients and resource ownership

The mailbox has one completion ring, and nothing detects a second client that
reads it directly. An old statically linked client that reads the ring itself
can take a completion meant for the library and hang it. Install
`zz9k.library` and `amissl.library` from the same release:
`amissl.library` sends its SDK work through `zz9k.library`.

Each task that opens the library gets a nonzero client id. The library writes
it into reserved entry-flag bits (`ZZ9K_ENTRY_CLIENT_ID_MASK`) of every
request that task makes, including the Voice API calls and the shared buffers
they allocate. A task that never opened the library sends client 0 on every
path; firmware treats its requests as unowned.

On an opener's final `CloseLibrary()`, the library sends
`ZZ9K_OP_CLIENT_RELEASE` and sends it again while the firmware answers
`ZZ9K_STATUS_BUSY`, that is while the opener's sessions, streams and buffers
are still finishing on the ARM. The firmware then frees what that opener
owns. The library's service task also releases the opener record and client
id of a task that ended without `CloseLibrary()`.

A release touches only what the releasing opener owns. It stops the AX
playback pump only when the pump plays that opener's media session or audio
stream, so a tool that opens and closes `zz9k.library` beside a player leaves
the player's audio running.

Client ids need revision 38 (`ZZ9K_LIBRARY_MIN_REVISION_CLIENT_RECLAIM`).
Revisions 38 to 43 stamped the id on `ZZ9KCall()` and `ZZ9KCallAsync()` only.
The host helpers that wait for their reply, among them `ZZ9KVoiceOpen()`,
`ZZ9KVoiceClose()` and `ZZ9KVoiceReset()`, and the buffers an open allocates,
sent client 0. A voice session opened through them was owned by client 0, the
final `CloseLibrary()` did not end it, and the opener could not upload to it
with `ZZ9KCall()`. Require `ZZ9K_LIBRARY_MIN_REVISION_VOICE_CLIENT_ID` (44)
before an opener mixes Voice API calls and `ZZ9KCall()` on one session or
relies on its release to close the session.

## ARM app client

Programs reach the ARM app runtime through `aar.library`, the resident client
library of the [AAR standard](https://github.com/BlitterStudio/aar/blob/main/spec/aar.md),
shipped as `Libs/aar.library`. Its portable API is in the
[aar client reference](https://github.com/BlitterStudio/aar/blob/main/docs/aar-client-api.md).
It claims an app, maps its control block and its pair of queues
cache-inhibited, loads and starts the image, serves the requests the app posts,
exchanges messages and input events, keeps the lease and closes the claim.
Underneath, it uses `zz9k.library` (revision 36 or later) for the mailbox
calls only: `aar.library` opens it once, from its dispatcher process, and
never drives the board registers itself.

The SDK build links two parts into one `build/aar.library`:

- the portable core, the AmigaOS shell and the probe (`client/src/aar_core.c`,
  `aar_shell.c` and `aar_probe.c`) and the shared image rules
  (`loader/aar_image.c`), all from the aar repository (MIT), pinned in
  `sdk/AAR_REF` (`sh scripts/fetch-aar.sh`);
- the ZZ9000 platform layer, `sdk/amiga/src/aar_zz9000.[ch]` (GPL), which
  implements the platform interface `client/src/aar_plat.h` with the private
  mailbox operations of `zzapp_proto.h`, the board and `mmu.library` or, on a
  68EC030, an access control register.

[LICENSING.md](../../LICENSING.md) gives the licence of the linked library and
the permission for programs that call its vectors through the MIT headers.
The SDK package ships those headers under `Developer/Include` (`proto/aar.h`,
`libraries/aar.h`, `libraries/aar_zz9000.h`, the generated `clib`, `pragmas`
and `inline` files, and the `aar/app.h` and `aar/transport.h` they include)
and the FD file as `Developer/FD/aar_lib.fd`.

```c
#include <proto/aar.h>

struct Library *AARBase;

AARBase = OpenLibrary(AAR_LIB_NAME, AAR_LIB_VERSION);
AAROpen(&handle, NULL, &reason);                /* QUERY, CLAIM, map, bind queues */
AARSetTags(handle, AAR_TAG_PRIVATE_MIB, 64, TAG_DONE);   /* optional */
AARLoadFile(handle, "RAM:echo.elf");            /* or AARLoadMemory */
AARStart(handle, argv, argc);
for (;;) {                                      /* the poll loop */
    while (AARServiceNext(handle, &req) == AAR_OK) {
        /* serve req.op with req.arg[], req.ptr (mapped buffer) ... */
        AARServiceReply(handle, &req);          /* result, out[], reply_flags */
    }
    /* AARGetMessage / AARSendMessage / AARPostEvent ... */
}
AARClose(handle);                               /* the card returns everything */
CloseLibrary(AARBase);
```

`aar-run`, the reference launcher, and `libaarserve.a`, the serving loop it is
built on, come from the same pinned checkout (`client/run` and `client/serve`,
MIT). They link no code of this repository and call `aar.library` through its
vectors. `aar-run` serves an app's files, console, display, audio and input.
With `aar.library` revision 4 or later, `aar-run` uses
[`AARLoadFileEx`](https://github.com/BlitterStudio/aar/blob/main/docs/aar-client-api.md#aarloadfileex)
to show how much of the ELF it has read. With older libraries the bar shows
activity only. See `Docs/aar-run.guide` for the `SPLASH` option. The SDK
ships `C/aar-run` and builds its manual from
[aar client/run/README.md](https://github.com/BlitterStudio/aar/blob/main/client/run/README.md).
The loop installs the log sink with `AARSetLogSink`.
`Developer/Lib/libaarserve.a` and `libraries/aar_serve.h` let a program embed
the same loop.

What a caller has to know:

- Every buffer the card names (control block, queues, console, file data,
  audio ring, load buffer) is a board offset (a token) in memory that the card
  allocated 8 KiB aligned and sized. On a CPU with an MMU, the platform layer
  makes it cache-inhibited with `mmu.library` once per block (`CacheClearE`,
  `SetProperties`, `RebuildTree`), and the core keeps the mapping for the
  claim. `mmu.library` 41 or later is opened at the first claim or map, so
  `AARQuery` works without it. `AARSharedMap` maps any other token, for
  example the counter block an app publishes, and `AARSharedToken` is its
  inverse. `AARSharedUnmap` only does bookkeeping: the memory stays
  cache-inhibited, because restoring pages through `mmu.library` costs about
  0.7 s per range.
- On a 68EC030, or a 68030 where `mmu.library` is missing or reports no
  working MMU, one access control register of the CPU (AC1, or AC0 when AC1 is
  in use; TT1 and TT0 on the full 68030) makes the whole card window
  cache-inhibited instead. The card's Zorro III Fast RAM is a separate board
  and stays cached. The register keeps its value after the library closes. A
  68020 has no data cache and needs neither. `AAROpen` answers `AAR_E_NOSYS`
  when both registers are in use, when one of them lets part of the window be
  cached, and on a 68040 or 68060 without `mmu.library` or without an MMU
  (68EC040, 68EC060): there Kickstart uses both data registers itself.
- The ZZ9000 extension table, `AARExt(AAR_PLATFORM_ZZ9000,
  AAR_EXT_ZZ9000_CLIENT)`, has `surface_alloc(bytes, &handle, &ptr)` and
  `surface_free(handle)`. They return a stable, host-visible, cache-inhibited
  block of the card's shared heap (`ZZ9KAllocShared` of the `zz9k.library` the
  platform layer already holds) for a window or scaling surface. Its address
  does not move until it is freed, so it holds no lock and can be published as
  an `AARSharedToken`. The size is rounded up to whole 4 KiB granules, the base
  is granule-aligned and the contents are cleared, so an alias of it exposes
  nothing else. The card does not know about aliases a caller makes: free the
  handle after releasing them. A handle left open is reclaimed when the
  library closes `zz9k.library`. The table goes on with `surface_can_copy`,
  `surface_copy` and `scanout_blank_in`, which `aar-run` uses to show a
  window frame (see
  [Card-local window copies](../../docs/app-runtime.md#card-local-window-copies)),
  and ends with `surface_scale_target`, which hands the drawing of a scaled
  screen to the card (see
  [Card-drawn scaled displays](../../docs/app-runtime.md#card-drawn-scaled-displays)).
- `AARInfo.groups` follows the capability word of the card's `QUERY`, so it
  equals what `aar_get_info` reports to an app on that card, including
  `AAR_GROUP_CODEGEN` and `AAR_GROUP_BLOCK` (block stores need the SD card's
  FAT volume). `AARInfo.api_minor` is the lower of the card's API minor and
  the library's own.
- `AARInfo.max_image_bytes` is 1 GiB (`ZZAPP_IMAGE_MAX_BYTES`), the largest
  file a card that streams images into the app's memory takes. The library
  reports it whatever the card, including older firmware that stages the
  file and takes 16 MiB. The library reads the card's `STREAM_LOAD`
  capability (0x100 in `AAR_ZZ9000_INFO_CAPS`) from the last `QUERY` it
  sent (an `AARQuery`, or the first claim after it attached the card) when
  a load begins. On a card without it the library refuses a `LOAD_CHUNK`
  that ends past 16 MiB with `AAR_E_INVAL` before it reaches the card, so a
  larger load fails there with `AARLoadFile`, `AARLoadFileEx` or
  `AARLoadMemory`. See
  [Load, start and stop](../../docs/app-runtime.md#load-start-and-stop).
- `AARInfo.shared_max_mib` is 62 on the ZZ9000, the largest limit the card
  grants (`ZZAPP_SHARED_MAX_MIB`, the app's shared alias window).
  `AARSetTags` with `AAR_TAG_SHARED_MIB` above it returns `AAR_E_INVAL`.
  The firmware check is described under
  [Load, start and stop](../../docs/app-runtime.md#load-start-and-stop).
- The firmware enforces the
  [claim lease](../../docs/app-runtime.md#leases). The library requests
  `ZZAPP_CLIENT_LEASE_EXTENDED` unless `AAR_TAG_LEASE_EXTENDED` says otherwise.
  A vertical-blank interrupt server stores the counter of every open handle
  about every 100 ms, so an owner that is blocked for a long time (a
  requester, `Forbid()`) keeps its app. The interrupt renews only while the
  library's dispatcher process (priority 5) has run in the last 5 s. If the
  dispatcher is killed or starved, renewal stops and the card's own expiry
  ends the claim. About once a second the dispatcher also looks for owners
  that died without closing their handles, and stops and releases their
  claims. A task must not rename itself while it owns a handle. An owner that
  is alive but stuck keeps its app alive.
- `AARServiceNext()` returns the app's next request (file, console, display,
  audio) with its buffer already mapped, and moves messages and logs in front
  of it aside. `AARServiceReply()` posts the completion and rings the card's
  doorbell (`ZZAPP_OP_KICK`, coalesced, asynchronous). The doorbell request
  belongs to the claim, so tasks that serve different claims never share one.
  `AARSendMessage()` and `AARPostEvent()` also ring it after each post that
  reaches the completion queue, so a parked app wakes at once. `AAR_E_BUSY`
  means the completion queue is full: try again. `AARServiceNext()` also
  returns `AAR_E_BUSY` when no request is waiting; that is not an error.
- When the firmware publishes its event block (`QUERY` `EVENTS`, see
  [the runtime contract](../../docs/app-runtime.md#the-control-block-and-the-doorbell)),
  the platform layer maps it once, cache-inhibited, at the first claim. The
  dispatcher reads one word of it per pass (`events_sample`), and the 15 group
  words only when that word moved. `claim_news` then answers from those
  samples, without touching the card, whether a claim's group changed since
  that claim last asked (the group is the record index / 32; records from 480
  up use the global count). Firmware without the block reports 0, and the
  library polls every armed claim.
- Messages are 32 bytes. Sending is credited: at most `AAR_MSG_CAPACITY` (63)
  messages may be unconsumed by the app (`AAR_CB_MSG_CONSUMED`), else
  `AAR_E_BUSY`. A message the app sends waits in the library's inbox of 64
  until read. When that inbox is full, the next message stays at the SQ head
  and the app gets `AAR_E_BUSY` once the queue fills. Nothing is dropped. The
  caller must drain messages with `AARGetMessage()` as well as serve requests:
  a request behind a held message cannot pass it and resumes only after the
  caller takes messages.
- The library's counters (`sq_blocked` counts pump passes held at a full
  inbox) are in the ZZ9000 extension table, next to the list of all claims on
  the card, the administrative release of any of them and the lease test
  hook. The log sink is not in this table; it is the base call
  `AARSetLogSink`. `list(cursor, &info)` returns the first live claim whose
  slot is at or after `cursor` and puts that slot in `info.index`. The next
  cursor is `info.index + 1`; passing `info.index` again returns the same
  claim. It returns 0 when no claim is left.
- `AARPostEvent()` coalesces mouse motion (it sums `dx` and `dy` while the
  button state stays the same). When the completion queue is full it drops
  the newest event and counts it in `AAR_CB_EVENTS_DROPPED`.
- A handle belongs to the task that opened it. A call from another task
  answers `AAR_E_OWNER`; only `AARMessageSignal` may be called from any task.
  After `AARClose()`, or when any mailbox call answers `AAR_E_STALE` (the card
  revoked the claim after a lost lease or a quarantine), the library drops
  every pointer of the claim and answers `AAR_E_STALE` to all later calls
  without touching the memory, which the card may reuse. The library looks up
  a closed handle pointer before using it, so it answers `AAR_E_STALE` instead
  of crashing.
- `AARStatus()` reads the control block: state, end reason, exit code, fault
  record, load progress and accounting. The caller passes the size of the
  structure it wants; a poll with `size = 16` reads three words. The status
  stays readable after the app ended, until the handle is closed.
- `AARAudioRead()` takes frames, not samples or bytes. The library attaches
  the ring when it sees the `AUDIO_OPEN` completion and detaches it at
  `AUDIO_CLOSE`. The ring's indices are little-endian aligned 32-bit words,
  each read or written with one long access, so the app cannot see a partial
  carry while the client advances its read index. Indices wrap modulo 2^32;
  the sample slot wraps at the ring's frame capacity.

`zz9k-app-echo-test <path-to-echo.elf> [count]` is the hardware smoke client.

`zz9k-app-ringtest <path-to-ringflood.elf> [seconds] [MAXLAT=<ms>]` floods the
app-to-host ring and checks every message, ping latency, and a counter word
read through a cache-inhibited mapping; see step 12 of
[the release smoke procedure](zz9k-release-smoke.md#procedure). Both are
clients of `aar.library`. The host test `tests/aar_zz9000_test.c` runs the
library's portable core and the ZZ9000 platform layer against the firmware's
`zzapp_xport.c` (the same queue code at both ends) over a fake board.

## ABI map

All multi-byte mailbox fields use the byte order defined by `zz9k/abi.h`. The service base identifies an opcode range; query the service before sending an optional opcode.

| Service | Base | Main capability | Public descriptor types |
| --- | ---: | --- | --- |
| Core | `0x0000` | `ZZ9K_CAP_MAILBOX` | `ZZ9KCaps`, `ZZ9KServiceInfoPayload` |
| Memory | `0x0100` | `ZZ9K_CAP_SHARED_ALLOC` | `ZZ9KSharedBuffer` |
| Surface | `0x0200` | `ZZ9K_CAP_SURFACES` | `ZZ9KSurfaceDesc`, `ZZ9KPaletteQueryDesc` |
| Image | `0x0400` | `ZZ9K_CAP_IMAGE_DECODE` / `ZZ9K_CAP_IMAGE_SCALE` | `ZZ9KScaleImageDesc`, `ZZ9KImageDecodeDesc`, `ZZ9KImageSession*Desc` |
| Audio | `0x0500` | `ZZ9K_CAP_AUDIO_DECODE` | `ZZ9KAudio*Desc` |
| Codec | `0x0600` | `ZZ9K_CAP_COMPRESSION` | `ZZ9KDecompress*Desc` |
| Crypto | `0x0800` | `ZZ9K_CAP_CRYPTO` | `ZZ9KCrypto*Desc` |
| Diagnostics | `0x0900` | `ZZ9K_CAP_DIAGNOSTICS` | `ZZ9KDiag*Payload` |
| Module | `0x0a00` | `ZZ9K_CAP_MODULES` | `ZZ9KModuleStatus*Payload` |
| Video | `0x0b00` | `ZZ9K_CAP_VIDEO_DECODE` | `ZZ9KMediaSession*Desc` |
| App | `0x0c00` | None | Private to `aar.library` ([ARM app client](#arm-app-client)); the block-store operations take inline payloads ([zz9k-blockstore.md](zz9k-blockstore.md)) |
| Console | `0x8200` | None | `ZZ9KConsoleEncodePayload` |

The module service has no descriptor: `ZZ9KQueryService()` answers
`ZZ9K_STATUS_NOT_FOUND` for it, and `ZZ9K_OP_MODULE_STATUS` works without
one. The console encoder is a firmware service in the vendor range, used by
AmiNetXDuo; `zz9k/abi.h` documents its request.

### Opcode map

| Service | Opcodes |
| --- | --- |
| Core | `0x0000` NOP, `0x0001` QUERY_CAPS, `0x0002` PING, `0x0003` CANCEL, `0x0004` QUERY_SERVICE, `0x0005` QUERY_APERTURE_LAYOUT, `0x0006` CLIENT_RELEASE |
| Memory | `0x0100` ALLOC_SHARED, `0x0101` FREE_SHARED, `0x0102` MEM_FILL, `0x0103` MEM_COPY |
| Surface | `0x0200` ALLOC_SURFACE, `0x0201` FREE_SURFACE, `0x0202` MAP_FRAMEBUFFER_SURFACE, `0x0203` FILL_SURFACE, `0x0204` COPY_SURFACE, `0x0205` QUERY_PALETTE (Zorro III only) |
| Image | `0x0400` SCALE_IMAGE, `0x0401` DECODE_JPEG, `0x0402` DECODE_PNG (one-shot; needs `ZZ9K_SERVICE_FLAG_IMAGE_PNG_ONE_SHOT`), `0x0403` DECODE_GIF (reserved; always `UNSUPPORTED`), `0x0404` IMAGE_SESSION_BEGIN, `0x0405` IMAGE_SESSION_FEED, `0x0406` IMAGE_SESSION_CLOSE, `0x0407` SCALE_IMAGE_CLIPPED, `0x0408` IMAGE_ANIMATION_FRAME_NEXT, `0x0409` IMAGE_ANIMATION_FRAME_PRESENT, `0x040a` IMAGE_ANIMATION_FRAME_RETIRE, `0x040b` IMAGE_ANIMATION_RESTART |
| Audio | `0x0500` DECODE_MP3, `0x0501` MIX_AUDIO and `0x0502` RESAMPLE_AUDIO (not implemented; `UNSUPPORTED`), `0x0503` STREAM_BEGIN, `0x0504` STREAM_FEED, `0x0505` STREAM_READ, `0x0506` STREAM_CLOSE, `0x0507` STREAM_PLAY, `0x0508` STREAM_STOP, `0x0509`–`0x050e` control and metering, `0x050f`–`0x0511` reserved, `0x0512` FABRIC_STATE_GET, `0x0513` RING_ACQUIRE, `0x0514` RING_RELEASE, `0x0515` STREAM_GAIN, `0x0516` STREAM_BEGIN_EX, `0x0517` OUTPUT_CLOCK, `0x0518` VOICE_OPEN, `0x0519` VOICE_CLOSE, `0x051a` VOICE_RESET, `0x051b` VOICE_UPLOAD |
| Codec | `0x0600` DECOMPRESS, `0x0601` DECOMPRESS_TEST, `0x0602` STREAM_BEGIN, `0x0603` STREAM_READ, `0x0604` STREAM_CLOSE, `0x0605` STREAM_FEED, `0x0606` DECOMPRESS_BATCH |
| Crypto | `0x0800` HASH, `0x0801` STREAM, `0x0802` AEAD, `0x0803` KX, `0x0804` VERIFY, `0x0805` MODPOW |
| Diagnostics | `0x0900` DIAG_READ, `0x0901` DIAG_TIMING, `0x0902` DIAG_SCHED, `0x0903` DIAG_MEMORY |
| Module | `0x0a00` MODULE_STATUS, `0x0a01` MINIGL_MODULE_ACQUIRE, `0x0a02` MINIGL_MODULE_RELEASE ([MiniGL module](../../docs/minigl-module.md)) |
| Video | `0x0b00`–`0x0b03` reserved (retired video-session ops, answered `ZZ9K_STATUS_UNSUPPORTED`); `0x0b04`–`0x0b10` media-session begin/write/decode/audio-read/present/discard/status/audio-bind/audio-unbind/close/output-config/subpicture/refresh |
| App | `0x0c00` QUERY, `0x0c01` CLAIM, `0x0c02` LOAD_BEGIN, `0x0c03` LOAD_CHUNK, `0x0c04` LOAD_END, `0x0c05` START, `0x0c06` STOP, `0x0c09` LIST, `0x0c0a` RELEASE, `0x0c0b` KICK; block-store administration for `zz9k-blockstore` ([zz9k-blockstore.md](zz9k-blockstore.md)): `0x0c0c` BLOCK_LIST, `0x0c0d` BLOCK_CREATE, `0x0c0e` BLOCK_CREATE_STATUS, `0x0c0f` BLOCK_DELETE, `0x0c10` BLOCK_PROTECT |
| Console | `0x8200` CONSOLE_ENCODE |

Firmware answers an opcode it does not implement with
`ZZ9K_STATUS_UNSUPPORTED`. The audio service descriptor covers 28 opcodes,
through `0x051b`. The voice engine opcodes `0x0518` to `0x051b` work on both
buses, and the descriptor sets `ZZ9K_SERVICE_FLAG_AUDIO_VOICE` and
`ZZ9K_SERVICE_FLAG_AUDIO_VOICE_STEREO` on Zorro III and on Zorro II. The
Zorro II section of [zz9k-voice.md](zz9k-voice.md) describes the host-window
limit there.

`ZZ9K_OP_MODULE_STATUS` takes a 48-byte `ZZ9KModuleStatusRequestPayload`
whose only nonzero field is the big-endian, zero-based `index`. It returns a
48-byte `ZZ9KModuleStatusPayload` with big-endian module ID, version, ABI,
slot address, image and BSS sizes, state and `detail`; `name` is a
NUL-terminated module name. While the module is loaded, `detail` is the strong
reference count. In other states it is the state reason, for
`ZZ9K_MODULE_REJECTED_SERVICE` the missing service ID. An index outside the
fixed manifest returns `ZZ9K_STATUS_NOT_FOUND`.

### Public descriptor layout

The public descriptors use 32-bit fields. The builders in the SDK helper headers check basic ranges and encode the matching mailbox payload.

| Struct | Fields, in layout order | Header |
| --- | --- | --- |
| `ZZ9KSurfaceDesc` | `width`, `height`, `pitch`, `format`, `flags`, `handle`, `offset`, `reserved[5]` | `zz9k/abi.h` |
| `ZZ9KScaleImageDesc` | `src_surface`, `dst_surface`, source `x/y/w/h`, destination `x/y/w/h`, `filter`, `flags` | `zz9k/abi.h` |
| `ZZ9KImageDecodeDesc` | source handle/offset/length, destination surface and rectangle, `output_format`, `flags` | `zz9k/abi.h` |
| `ZZ9KImageSessionBeginDesc` | `codec`, `output_mode`, destination surface and rectangle, `output_format`, tile handle/stride/rows, `flags` | `zz9k/abi.h` |
| `ZZ9KAudioDecodeDesc` | source handle/offset/length, destination handle/offset/capacity, output rate/channels/format, `flags` | `zz9k/abi.h` |
| `ZZ9KAudioStreamBeginDesc` | MP3 ring handle/capacity, PCM ring handle/capacity, output rate/channels/format, low/high water, `flags` | `zz9k/abi.h` |
| `ZZ9KDecompressDesc` | source handle/offset/length, destination handle/offset/capacity, `algorithm`, `flags` | `zz9k/abi.h` |
| `ZZ9KCryptoHashDesc` | source handle/offset/length, destination handle/offset, key handle/offset/length, `algorithm`, `flags` | `zz9k/abi.h` |

## Library calls

The vector table has 63 public functions (`ZZ9K_LVO_FUNCTION_COUNT`), from
`-30` to `-402`; the `ZZ9K_LVO_*` constants in `library_vectors.h` name each
offset. Every call returns a `ZZ9K_STATUS_*` code, except `ZZ9KVoiceWrite()`,
which returns the number of records it queued. A call added after the first
revisions has a minimum-revision constant: check `lib_Revision` against it
before calling (see [Library compatibility history](#library-compatibility-history)).

| LVO | Call | Registers | Minimum revision |
| ---: | --- | --- | --- |
| `-30` | `ZZ9KQueryCaps(caps)` | a0 | None |
| `-36` | `ZZ9KQueryService(service_id, service)` | d0, a0 | None |
| `-42` | `ZZ9KPing(payload, payload_len, reply_payload, reply_len)` | a0, d0, a1, a2 | None |
| `-48` | `ZZ9KCall(request, reply, timeout_ticks)` | a0, a1, d0 | None |
| `-54` | `ZZ9KCallAsync(async, request, callback, user_data)` | a0, a1, a2, a3 | None |
| `-60` | `ZZ9KCallAsyncBatch(asyncs, requests, count, callback, user_data, queued)` | a0, a1, d0, a2, a3, a4 | None |
| `-66` | `ZZ9KPoll(max_completions, completed)` | d0, a0 | None |
| `-72` | `ZZ9KAllocShared(length, alignment, flags, buffer)` | d0, d1, d2, a0 | None |
| `-78` | `ZZ9KFreeShared(handle)` | d0 | None |
| `-84` | `ZZ9KMemFill(handle, offset, length, value)` | d0, d1, d2, d3 | None |
| `-90` | `ZZ9KMemCopy(dst_handle, dst_offset, src_handle, src_offset, length)` | d0, d1, d2, d3, d4 | None |
| `-96` | `ZZ9KAllocSurface(width, height, format, flags, surface)` | d0, d1, d2, d3, a0 | None |
| `-102` | `ZZ9KAllocSurfaceEx(width, height, format, flags, pitch, surface)` | d0, d1, d2, d3, d4, a0 | None |
| `-108` | `ZZ9KFreeSurface(handle)` | d0 | None |
| `-114` | `ZZ9KMapFramebufferSurface(surface)` | a0 | None |
| `-120` | `ZZ9KScaleImage(desc)` | a0 | None |
| `-126` | `ZZ9KReadDiag(diag)` | a0 | None |
| `-132` | `ZZ9KCallAsyncMsg(async, request, reply_port)` | a0, a1, a2 | None |
| `-138` | `ZZ9KCallAsyncBatchMsg(asyncs, requests, count, reply_port, queued)` | a0, a1, d0, a2, a3 | `ZZ9K_LIBRARY_MIN_REVISION_CALL_ASYNC_BATCH_MSG` (1) |
| `-144` | `ZZ9KCancelAsync(async)` | a0 | `ZZ9K_LIBRARY_MIN_REVISION_CANCEL_ASYNC` (2) |
| `-150` | `ZZ9KWaitAsync(async, timeout_polls, polls_run)` | a0, d0, a1 | `ZZ9K_LIBRARY_MIN_REVISION_WAIT_ASYNC` (3) |
| `-156` | `ZZ9KWaitAsyncBatch(asyncs, count, timeout_polls, completed, polls_run)` | a0, d0, d1, a1, a2 | `ZZ9K_LIBRARY_MIN_REVISION_WAIT_ASYNC_BATCH` (4) |
| `-162` | `ZZ9KDecodeImage(opcode, desc, result)` | d0, a0, a1 | `ZZ9K_LIBRARY_MIN_REVISION_ACCEL_JOB_WRAPPERS` (5) |
| `-168` | `ZZ9KCryptoHash(desc, result)` | a0, a1 | `ZZ9K_LIBRARY_MIN_REVISION_ACCEL_JOB_WRAPPERS` (5) |
| `-174` | `ZZ9KCryptoHashBatch(descs, results, count, max_in_flight, timeout_ticks)` | a0, a1, d0, d1, d2 | `ZZ9K_LIBRARY_MIN_REVISION_CRYPTO_HASH_BATCH` (6) |
| `-180` | `ZZ9KCryptoStream(desc, result)` | a0, a1 | `ZZ9K_LIBRARY_MIN_REVISION_CRYPTO_STREAM` (7) |
| `-186` | `ZZ9KCryptoStreamBatch(descs, results, count, max_in_flight, timeout_ticks)` | a0, a1, d0, d1, d2 | `ZZ9K_LIBRARY_MIN_REVISION_CRYPTO_STREAM_BATCH` (8) |
| `-192` | `ZZ9KCryptoAead(desc, result)` | a0, a1 | `ZZ9K_LIBRARY_MIN_REVISION_CRYPTO_AEAD` (9) |
| `-198` | `ZZ9KCryptoAeadBatch(descs, results, count, max_in_flight, timeout_ticks)` | a0, a1, d0, d1, d2 | `ZZ9K_LIBRARY_MIN_REVISION_CRYPTO_AEAD_BATCH` (10) |
| `-204` | `ZZ9KFillSurface(desc)` | a0 | `ZZ9K_LIBRARY_MIN_REVISION_SURFACE_OPS` (11) |
| `-210` | `ZZ9KCopySurface(desc)` | a0 | `ZZ9K_LIBRARY_MIN_REVISION_SURFACE_OPS` (11) |
| `-216` | `ZZ9KImageSessionBegin(desc, result)` | a0, a1 | `ZZ9K_LIBRARY_MIN_REVISION_IMAGE_SESSIONS` (13) |
| `-222` | `ZZ9KImageSessionFeed(desc, result)` | a0, a1 | `ZZ9K_LIBRARY_MIN_REVISION_IMAGE_SESSIONS` (13) |
| `-228` | `ZZ9KImageSessionClose(session, flags)` | d0, d1 | `ZZ9K_LIBRARY_MIN_REVISION_IMAGE_SESSIONS` (13) |
| `-234` | `ZZ9KScaleImageClipped(desc)` | a0 | `ZZ9K_LIBRARY_MIN_REVISION_SCALE_IMAGE_CLIPPED` (14) |
| `-240` | `ZZ9KDecodeJpeg(desc, result)` | a0, a1 | `ZZ9K_LIBRARY_MIN_REVISION_TYPED_IMAGE_DECODE` (15) |
| `-246` | `ZZ9KDecodePng(desc, result)` | a0, a1 | `ZZ9K_LIBRARY_MIN_REVISION_TYPED_IMAGE_DECODE` (15) |
| `-252` | `ZZ9KDecodeGif(desc, result)` | a0, a1 | `ZZ9K_LIBRARY_MIN_REVISION_TYPED_IMAGE_DECODE` (15) |
| `-258` | `ZZ9KDecodeMp3(desc, result)` | a0, a1 | `ZZ9K_LIBRARY_MIN_REVISION_AUDIO_DECODE` (21) |
| `-264` | `ZZ9KAudioStreamBegin(desc, result)` | a0, a1 | `ZZ9K_LIBRARY_MIN_REVISION_AUDIO_STREAM` (22) |
| `-270` | `ZZ9KAudioStreamFeed(desc, result)` | a0, a1 | `ZZ9K_LIBRARY_MIN_REVISION_AUDIO_STREAM` (22) |
| `-276` | `ZZ9KAudioStreamRead(session, pcm_read, flags, result)` | d0, d1, d2, a0 | `ZZ9K_LIBRARY_MIN_REVISION_AUDIO_STREAM` (22) |
| `-282` | `ZZ9KAudioStreamClose(session, flags, result)` | d0, d1, a0 | `ZZ9K_LIBRARY_MIN_REVISION_AUDIO_STREAM` (22) |
| `-288` | `ZZ9KCryptoKeyExchange(desc, result)` | a0, a1 | `ZZ9K_LIBRARY_MIN_REVISION_CRYPTO_KX` (23) |
| `-294` | `ZZ9KCryptoVerify(desc, valid)` | a0, a1 | `ZZ9K_LIBRARY_MIN_REVISION_CRYPTO_VERIFY` (24) |
| `-300` | `ZZ9KAudioStreamPlay(session, flags, result)` | d0, d1, a0 | `ZZ9K_LIBRARY_MIN_REVISION_AUDIO_PLAYBACK` (25) |
| `-306` | `ZZ9KAudioStreamStop(session, flags, result)` | d0, d1, a0 | `ZZ9K_LIBRARY_MIN_REVISION_AUDIO_PLAYBACK` (25) |
| `-312` | `ZZ9KQueryPalette(desc)` | a0 | `ZZ9K_LIBRARY_MIN_REVISION_QUERY_PALETTE` (28) |
| `-318` | `ZZ9KAudioStreamSetGain(session, gain, flags, result)` | d0, d1, d2, a0 | `ZZ9K_LIBRARY_MIN_REVISION_AUDIO_STREAM_GAIN` (31) |
| `-324` | `ZZ9KImageAnimationFrameNext(session, flags, result)` | d0, d1, a0 | `ZZ9K_LIBRARY_MIN_REVISION_IMAGE_ANIMATION` (32) |
| `-330` | `ZZ9KImageAnimationFramePresent(session, frame_token, flags, result)` | d0, d1, d2, a0 | `ZZ9K_LIBRARY_MIN_REVISION_IMAGE_ANIMATION` (32) |
| `-336` | `ZZ9KImageAnimationFrameRetire(session, frame_token, flags, result)` | d0, d1, d2, a0 | `ZZ9K_LIBRARY_MIN_REVISION_IMAGE_ANIMATION` (32) |
| `-342` | `ZZ9KImageAnimationRestart(session, flags, result)` | d0, d1, a0 | `ZZ9K_LIBRARY_MIN_REVISION_IMAGE_ANIMATION` (32) |
| `-348` | `ZZ9KAudioStreamBeginEx(desc, result)` | a0, a1 | `ZZ9K_LIBRARY_MIN_REVISION_AUDIO_STREAM_EX` (33) |
| `-354` | `ZZ9KVoiceOpen(desc, session)` | a0, a1 | `ZZ9K_LIBRARY_MIN_REVISION_AUDIO_VOICE` (42) |
| `-360` | `ZZ9KVoiceClose(session)` | a0 | `ZZ9K_LIBRARY_MIN_REVISION_AUDIO_VOICE` (42) |
| `-366` | `ZZ9KVoiceReset(session)` | a0 | `ZZ9K_LIBRARY_MIN_REVISION_AUDIO_VOICE` (42) |
| `-372` | `ZZ9KVoiceUpload(session, desc)` | a0, a1 | `ZZ9K_LIBRARY_MIN_REVISION_AUDIO_VOICE` (42) |
| `-378` | `ZZ9KVoiceWrite(session, records, count)` | a0, a1, d0 | `ZZ9K_LIBRARY_MIN_REVISION_AUDIO_VOICE` (42) |
| `-384` | `ZZ9KVoiceGetStatus(session, status)` | a0, a1 | `ZZ9K_LIBRARY_MIN_REVISION_AUDIO_VOICE` (42) |
| `-390` | `ZZ9KCryptoModPow(desc, result)` | a0, a1 | `ZZ9K_LIBRARY_MIN_REVISION_CRYPTO_MODPOW` (45) |
| `-396` | `ZZ9KOpenBoard(address, card)` | d0, a0 | `ZZ9K_LIBRARY_MIN_REVISION_BOARD_CONTEXT` (47) |
| `-402` | `ZZ9KCloseBoard(card)` | a0 | `ZZ9K_LIBRARY_MIN_REVISION_BOARD_CONTEXT` (47) |

## Synchronous Calls

Use the high-level wrappers, such as `ZZ9KQueryCaps()`, `ZZ9KPing()`,
`ZZ9KAllocShared()`, `ZZ9KAllocSurfaceEx()`, `ZZ9KScaleImage()`,
`ZZ9KScaleImageClipped()`, `ZZ9KFillSurface()`, `ZZ9KCopySurface()`,
`ZZ9KDecodeImage()`, `ZZ9KDecodeJpeg()`, `ZZ9KDecodePng()`,
`ZZ9KDecodeGif()`, `ZZ9KImageSessionBegin()`, `ZZ9KImageSessionFeed()`,
`ZZ9KImageSessionClose()`, `ZZ9KCryptoHash()`, `ZZ9KCryptoHashBatch()`,
`ZZ9KCryptoStream()`, `ZZ9KCryptoStreamBatch()`, `ZZ9KCryptoAead()` and
`ZZ9KCryptoAeadBatch()`, for normal calls. The resident library serializes
short mailbox submissions and completion-ring drains, but never holds that
lock while a synchronous caller waits.

`ZZ9KDecodePng()` works on firmware that advertises
`ZZ9K_SERVICE_FLAG_IMAGE_PNG_ONE_SHOT` and returns `ZZ9K_STATUS_UNSUPPORTED`
on firmware without it. `ZZ9KDecodeGif()` always returns
`ZZ9K_STATUS_UNSUPPORTED`: there is no GIF decoder. See
[Image Decode Jobs](#image-decode-jobs).

When the completion ring is empty, a synchronous call polls its producer index
for up to 250 microseconds. Firmware normally answers in about 6
microseconds, so short calls finish inside that window. The library clears
the poll timer's signal before reusing the timer for a 1 ms wakeup. If
another task drains the ring and signals the caller, the caller can return
without waiting for that millisecond to expire. Otherwise the timer wakes
the caller to drain the ring itself. The caller's timeout stays a wall-clock
budget in DOS ticks. A slow call does not block another task's submission.

A completion interrupt that reaches the dispatcher while another task holds
the transport lock is not lost: the dispatcher signals itself again, up to 200
times in a row, and after that the vertical-blank tick picks it up.

If the ring is still empty on a later poll after the busy window, the
caller releases the transport lock and asks for the dispatcher if it is
not running. A dispatcher that cannot start is not retried on every call;
the 1 ms timer keeps working without it.

```c
ZZ9KCaps caps;
if (ZZ9KQueryCaps(&caps) != ZZ9K_STATUS_OK) {
  /* handle error */
}
```

For other service calls, fill a `ZZ9KRequest` and call `ZZ9KCall()`.

### Raw host contexts and completion IRQs

`zz9k_open(ZZ9KContext **ctx)` discovers and opens a board context. `zz9k_attach_mailbox(ZZ9KContext **ctx, const ZZ9KBoard *board, volatile ZZ9KMailboxDescriptor *mailbox, volatile uint16_t *doorbell, volatile uint16_t *irq_ack)` attaches a context to transport addresses the caller already knows. Close either with `zz9k_close()`.

The static library transport inside `zz9k_open()` requires library revision
`ZZ9K_LIBRARY_MIN_REVISION_STATIC_PROXY` (36) and returns
`ZZ9K_STATUS_LIBRARY_TOO_OLD` with an older resident library. Revisions 34
and 35 have the same LVOs, but a synchronous call such as `ZZ9KPing()` there
discards a reply that is not its own instead of forwarding it to the resident
pending-request registry, so a proxied asynchronous request can stay pending
forever.

Raw contexts poll by default. `zz9k_arm_completion_irq(ctx)` makes `zz9k_call()` wait on the SDK completion interrupt when the firmware advertises `ZZ9K_CAP_IRQ_COMPLETION`; it returns `ZZ9K_STATUS_UNSUPPORTED` on the host or without that capability. The arming task is the wake target, so one task must own every armed call. `zz9k_disarm_completion_irq()` reverses it. An armed wait is bounded by the context's offload budget, set with `zz9k_set_offload_timeout_ms()`, or else by `ENV:ZZ9K_SYNC_WAIT_TIMEOUT_MS` (default 5 seconds), read once per context. A slow call holds the shared mailbox lock until it completes or times out.

The typed request builders in `zz9k/request.h` fill mailbox payloads for you:

```c
#include "zz9k/request.h"

ZZ9KRequest request;
zz9k_request_ping(&request, (const uint8_t *)"ping", 4);
ZZ9KCall(&request, &reply, ZZ9K_DEFAULT_TIMEOUT_TICKS);
```

The builders clear the request, set the opcode and inline-payload flags, check
basic arguments, and encode multi-byte payload fields in the mailbox byte
order. They are header-only, so Amiga tools can use them without linking a
helper object.

Async callers can decode replies with the typed decoders in `zz9k/reply.h`:

```c
#include "zz9k/reply.h"

ZZ9KCaps caps;
if (zz9k_reply_caps(&async.reply, &caps) == ZZ9K_STATUS_OK) {
  /* use caps */
}
```

The decoders check the completion status, expected opcode, payload length
and mailbox byte order before they fill the public SDK structs.

## Shared-Buffer Allocation Flags

`ZZ9KAllocShared(length, alignment, flags, buffer)` accepts `enum ZZ9KAllocFlags` from library revision 26 (`ZZ9K_LIBRARY_MIN_REVISION_ALLOC_FLAGS`).

| Flag | Value | Effect and limit |
| --- | ---: | --- |
| `ZZ9K_ALLOC_HOST_WINDOW` | `1U << 0` | Requires CPU-visible memory. Zorro III ignores the bit because all of the shared heap is mapped there. On a matched Zorro II stack, the library checks the returned range against the acknowledged aperture layout and the AutoConfig size. With generation-2 firmware, the 2 MB and 4 MB profiles provide a 16 KiB host heap and the 8 MB profile 80 KiB, because each profile reserves 48 KiB for the Zorro II audio direct ring (see [Zorro II service support](zz9k-zorro2-services.md)). Generation-1 firmware provided 64 KiB and 128 KiB. Firmware without layout support keeps a fixed 4 MB layout, so a HOST_WINDOW request on a 2 MB board returns `ZZ9K_STATUS_UNSUPPORTED` before any mailbox request. The library frees a returned allocation it rejects on the card. Firmware support: `ZZ9K_CAP_HOST_WINDOW_HEAP`. |
| `ZZ9K_ALLOC_CARD_ONLY` | `1U << 1` | Keeps the allocation card-side. `ZZ9KSharedBuffer.data` is `NULL`, as for `ZZ9K_SURFACE_FLAG_ARM_LOCAL` surfaces. Use it for buffers used by handle only, such as audio rings. It avoids the Zorro II 4 MB board-window limit. |
| `ZZ9K_ALLOC_MEDIA` | `1U << 2` | Zorro III only (`ZZ9K_CAP_MEDIA_INPUT`, `ZZ9K_SERVICE_FLAG_MEMORY_MEDIA_INPUT`); Zorro II answers `ZZ9K_STATUS_UNSUPPORTED`. Requires `ZZ9K_ALLOC_CARD_ONLY` and no `ZZ9K_ALLOC_HOST_WINDOW`. Allocates owner-tracked storage from the card pool's 64 MiB media-input class instead of the shared heap, for media files preloaded to the card. The length is at most 64 MiB and the alignment at most 64 KiB; anything else returns `ZZ9K_STATUS_BAD_REQUEST`. |

`ZZ9K_CAP_APERTURE_LAYOUT` advertises a layout that can be queried. `zz9k_query_aperture_layout()` returns the checked layout of either generation; the generation is in the profile word.
`zz9k_read_diag_memory()` reports the layout state and the host-heap total,
free, largest-block, allocation and invalid-slot counters that `zz9k-info`
prints.

Keep host-window allocations small and short-lived. Every host-visible SDK
client shares the Zorro II heap: the MHI driver's feed staging, mpega's
staging and compact PCM ring, 32 KiB image-view staging, archive stream
chunks, datatype tiles and crypto scratch. Card-only rings do not use it.

`ZZ9KMemFill()` fills `length` bytes of a shared buffer from `offset` with
`value`, and `ZZ9KMemCopy()` copies between two shared buffers; both run on
the card. `ZZ9KFreeShared()` frees a buffer by handle.

## Surface Jobs

SDK v2 has zero-copy surface operations that run on the ARM, on SDK surfaces
and on the mapped RTG framebuffer surface (`ZZ9KMapFramebufferSurface()`):

```c
#include "zz9k/surface.h"

ZZ9KRect rect = {32, 32, 160, 80};
ZZ9KSurfaceFillDesc fill;

if (zz9k_surface_build_framebuffer_fill_desc(
      &fill, &rect, zz9k_surface_color_rgb(0x20, 0x40, 0xff), 0U)) {
  ZZ9KFillSurface(&fill);
}
```

`ZZ9KFillSurface()` stores the logical `0xAARRGGBB` colour in the destination
surface's byte order. `ZZ9KCopySurface()` copies a rectangle between surfaces
of the same format; either side can be the framebuffer handle. Check
`ZZ9K_CAP_SURFACE_OPS` or the surface service descriptor before using these
operations.

When you copy or scale from the live framebuffer to a separate surface,
the ARM reads the pixels left by earlier RTG draws without changing the
screen. This also applies to clipped scaling. You do not need to wait
for vertical blank before taking a snapshot.

Surface format names give the memory byte order at increasing addresses. The
native 32-bit RTG framebuffer format is `ZZ9K_SURFACE_FORMAT_BGRA8888`, the
BGRA mode the Picasso96 driver advertises. ARGB and RGBA are valid offscreen
SDK formats, but decoders and blits that write to the RTG screen should use
BGRA to avoid swizzling. `zz9k_surface_native_rtg_format()` and
`zz9k_surface_is_native_rtg_format()` save hard-coding that choice.

In an RTG screen mode the active framebuffer is already card-side DDR3,
managed by the same firmware as Picasso96. Keep graphics work on the ARM where
possible: copy, fill, scale, decode and restore through SDK surfaces or the
framebuffer handle instead of moving pixels through m68k-visible memory.

`ZZ9K_SURFACE_FLAG_ARM_LOCAL` requests a large temporary surface. It is a
valid SDK surface handle for copy, fill, scale and decode on the ARM, but it is
not mapped into the Amiga CPU address space and `ZZ9KSurface.data` may be
`NULL`. Use it for framebuffer snapshots and other card-local scratch work
that needs no m68k pixel access. Firmware must reserve the ARM-local heap
apart from RTG scratch areas, because Picasso96 template and sprite uploads
also use card-side DDR.

`zz9k-surfaceops` is the real-card smoke test. On AmigaOS it opens an
Intuition window and works on the window's inner rectangle. It saves a guarded
framebuffer rectangle to an ARM-local backup surface, fills an inner
framebuffer rectangle, fills an ARM-local source surface, copies that source to
the framebuffer, and restores the guarded rectangle with another ARM surface
copy. After choosing the rectangle it uses absolute framebuffer coordinates and
ignores layers, so it can draw over a window moved in front of it. Do not use
that drawing model for viewers or datatypes.

`zz9k-bench` measures a 1280x720 BGRA8888 ARM-local surface copy as
`ARM local copy`. It fills and copies the surfaces entirely on the ARM and
DDR3 side, without mapping the pixels into m68k address space, so the line
tracks card-local bandwidth at RTG sizes.

The `CPU shared write 16K` and `CPU shared write 256K` lines measure the other
direction: the Amiga CPU running `memcpy` from local RAM into a shared buffer
over the Zorro bus. `ARM local copy` never crosses the bus and `ARM mem copy`
runs on the card; these two lines show what the 68k pays to push bytes to the
card, which bounds any per-frame 68k-to-ARM transfer such as game state or
offload payloads. The small block shows the per-transfer overhead and the
large block the sustained Zorro write rate. Expect them to be much slower than
the card-local lines and to vary with the host's Zorro implementation (Zorro
II or III, accelerator bus bridges).

### Diagnostics

`ZZ9KReadDiag(ZZ9KDiagInfo *diag)` returns completion counters, the last status, the pending request count, shared-buffer and heap usage, and the mailbox location and ring size. Library revision 12 (`ZZ9K_LIBRARY_MIN_REVISION_DIAG_SURFACES`) appends `surfaces_used` and `allocator_invalid_slots`; require that revision before reading those fields.

### Palette query

`ZZ9KQueryPalette()` reads the display-global INDEX8 CLUT into a caller-provided shared buffer. Set `ZZ9KPaletteQueryDesc.start` and `count` (at most `ZZ9K_PALETTE_MAX_ENTRIES`) and provide room for `count * ZZ9K_PALETTE_ENTRY_BYTES`. The entries are consecutive `0x00RRGGBB` words; they go to a buffer because the 256-entry table does not fit in the 48-byte reply. `desc.surface` is reserved for per-surface tables and does not select a palette. `ZZ9K_PALETTE_QUERY_FLAG_SECONDARY` is reserved; the firmware returns `ZZ9K_STATUS_UNSUPPORTED` for it because it does not shadow the secondary CLUT. Require `ZZ9K_LIBRARY_MIN_REVISION_QUERY_PALETTE` and `ZZ9K_SERVICE_FLAG_SURFACE_PALETTE_QUERY`.

The palette query works on Zorro III only. The firmware shadows the CLUT only on the upload path the Zorro III RTG driver uses, so on Zorro II the shadow never fills. A Zorro II card does not advertise `ZZ9K_SERVICE_FLAG_SURFACE_PALETTE_QUERY`, and `ZZ9K_OP_QUERY_PALETTE` returns `ZZ9K_STATUS_UNSUPPORTED` there whatever the arguments. The shadow is cleared at card init and at an Amiga reset. After that it follows the palette uploads, so it matches the display CLUT, which a video mode change does not clear.

## Image Scaling

`ZZ9KScaleImage()` scales a source surface into another SDK surface of the
same format or into the mapped framebuffer. Firmware that advertises
`ZZ9K_SERVICE_FLAG_IMAGE_SCALE_BGRA_TO_RGB555_RGB565` also converts BGRA8888
sources to RGB565 or RGB555 destinations while scaling, so viewers can draw
on 16-bit and 15-bit RTG screens. `ZZ9K_SCALE_NEAREST` always works. Firmware
with the bilinear scaler also accepts `ZZ9K_SCALE_BILINEAR` for 32-bit formats
and for the BGRA-to-RGB15/16 conversion. The bicubic and Lanczos constants are
reserved and return `UNSUPPORTED`. Check
`ZZ9K_SERVICE_FLAG_IMAGE_SCALE_BILINEAR` on the image service descriptor
before submitting bilinear jobs, or use
`zz9k_image_scale_filter_supported_by_service()`.

`ZZ9KScaleImageClipped()` takes the same full source and destination
rectangles plus a destination clip rectangle. The scaler intersects the
destination with the clip before writing pixels and keeps the mapping of the
full destination rectangle. Windowed redraw and damage-region handling use it
to keep framebuffer writes inside the visible region. It requires
`ZZ9K_LIBRARY_MIN_REVISION_SCALE_IMAGE_CLIPPED` and
`ZZ9K_SERVICE_FLAG_IMAGE_SCALE_CLIPPED`.
`zz9k_image_service_supports_clipped_scale()` checks both the clipped-scale
opcode count and the filter-specific service flags.

`zz9k/image_geometry.h` provides `ZZ9KRect`,
`zz9k_image_fit_size_to_area()`, `zz9k_image_choose_draw_rect_in_area()`,
`zz9k_image_build_framebuffer_scale_desc()`,
`zz9k_image_build_surface_scale_desc()`,
`zz9k_image_build_clipped_scale_desc()`,
`zz9k_image_build_surface_clipped_scale_desc()` and
`zz9k_image_count_scale_slices()`, plus the service checks for filter and
clipped-scale support. Use them for datatype and window redraws: they keep
the full image-to-window mapping and can restrict writes to the current clip
rectangle. The default slice size, `ZZ9K_IMAGE_SCALE_DEFAULT_SLICE_ROWS`, is
96 destination rows. The SDK picture tools group more rows in one request
for narrow clips. For example, panning sideways by 32 screen pixels in a
526-pixel-high view needs only one scale request for the exposed strip.

`zz9k-scaletest` tests both paths on hardware:

```sh
zz9k-scaletest --nearest
zz9k-scaletest --bilinear
zz9k-scaletest --clip --bilinear
```

The `--clip` path builds its framebuffer descriptor with the same public
helper, so it is a small hardware test of the calls datatype and viewer code
should use.

## Image Decode Jobs

The image service decodes from a shared buffer into a surface. Firmware
decodes JPEG with libjpeg-turbo into 32-bit SDK surfaces. PNG decodes through
libpng, as a streaming image session or, on firmware that advertises
`ZZ9K_SERVICE_FLAG_IMAGE_PNG_ONE_SHOT`, as a one-shot job (see
[One-shot PNG](#one-shot-png)). The GIF opcode (`ZZ9K_OP_DECODE_GIF`,
`0x0403`) is reserved: the firmware has no GIF decoder and always returns
`ZZ9K_STATUS_UNSUPPORTED`.

```c
ZZ9KImageDecodeDesc desc;
ZZ9KRequest request;
ZZ9KRect target = {0, 0, target_surface.width, target_surface.height};

if (zz9k_image_build_decode_desc(&desc, compressed_buffer.handle, 0,
                                 compressed_size, target_surface.handle,
                                 &target, target_surface.format, 0)) {
  zz9k_request_decode_jpeg(&request, &desc);
}
```

Synchronous callers can use `ZZ9KDecodeJpeg()`, `ZZ9KDecodePng()`,
`ZZ9KDecodeGif()`, or the generic `ZZ9KDecodeImage()` /
`zz9k_decode_image()`. Async callers build the request with
`zz9k_request_decode_jpeg()` and decode the completion with
`zz9k_reply_image_decode_result()`.

The typed decode calls need library revision 15. A program that calls
`ZZ9KDecodeJpeg()`, `ZZ9KDecodePng()` or `ZZ9KDecodeGif()` through
`proto/zz9k.h` should check:

```c
if (ZZ9KBase->lib_Revision <
    ZZ9K_LIBRARY_MIN_REVISION_TYPED_IMAGE_DECODE) {
  /* use an older path or fail cleanly */
}
```

`examples/amiga-typed-decode/zz9k-typed-decode-demo.c` is a short example of
this API. It loads one JPEG into a shared buffer, selects
`zz9k_surface_native_rtg_format()`, sizes the output with
`zz9k_surface_layout()`, allocates an ARM-local surface, and calls
`ZZ9KDecodeJpeg(&desc, &result)`.

### One-shot PNG

`ZZ9KDecodePng()` and `zz9k_request_decode_png()` use the same
`ZZ9KImageDecodeDesc` as the JPEG call: the PNG file sits in one shared
buffer, and the decoded pixels go to a surface. Check
`ZZ9K_SERVICE_FLAG_IMAGE_PNG_ONE_SHOT` on the image service before calling.
Firmware without the flag returns `ZZ9K_STATUS_UNSUPPORTED` for every
one-shot PNG request.

The job runs the same decoder as a PNG image session, so a file decodes to the
same pixels and fails with the same status either way. It decodes
non-interlaced and Adam7 PNG, 8-bit and 16-bit, with palette, grey, RGB and
alpha. The session limits apply: at most 24 megapixels, 8192 pixels wide, and
the shared decode-state budget for interlaced images. While it runs, the job
holds one of the four image session slots, so it returns
`ZZ9K_STATUS_NO_MEMORY` when all four are open.

| Field | Behavior |
| --- | --- |
| `output_format` | Must equal the surface format and be `ZZ9K_SURFACE_FORMAT_ARGB8888`, `RGBA8888`, `BGRA8888` or `RGB888`. Any other value returns `ZZ9K_STATUS_UNSUPPORTED`. |
| `dst_x`, `dst_y` | Where the top-left pixel lands. An origin beyond the surface returns `ZZ9K_STATUS_BAD_REQUEST`. |
| `dst_width`, `dst_height` | Size of the area the image must fit in, from `dst_x`, `dst_y`. Zero means to the surface edge. A larger image returns `ZZ9K_STATUS_BAD_REQUEST`; PNG is never scaled. |
| `flags` | `ZZ9K_IMAGE_DECODE_FLAG_FIT` returns `ZZ9K_STATUS_UNSUPPORTED`, as it does for a PNG session. `ZZ9K_IMAGE_DECODE_FLAG_PRESERVE_ASPECT` has no effect without FIT. Unknown bits return `ZZ9K_STATUS_BAD_REQUEST`. |

A corrupt or truncated file returns `ZZ9K_STATUS_IO_ERROR`; the surface may
then hold part of the image. On success `ZZ9KImageDecodeResult` carries the
PNG size, the output format, and `bytes_written` (width times height times
bytes per pixel). Core 1 decodes the file in 64 KiB slices, so other requests
are still served; a surface that is ARM-local or the mapped framebuffer
decodes on core 0 instead. Use an image session for files that do not fit a
shared buffer or when the image needs scaling or tiled output.

`zz9k-pngdecode` (`C/zz9k-pngdecode` in the SDK package) is the smoke test for
this call. `zz9k-pngdecode file.png` decodes the file one-shot and through a
session into two surfaces, prints both pixel checksums, and checks that they
match, that FIT is refused, and that the GIF call returns `UNSUPPORTED`.

### Image sessions

Large JPEG files should use image sessions instead of a one-shot input buffer
plus a full output surface. The Amiga feeds compressed data through a bounded
shared staging buffer and receives partial completions until the image is
complete:

```c
ZZ9KImageSessionBeginDesc begin;
ZZ9KImageSessionFeedDesc feed;
ZZ9KImageSessionResult result;
ZZ9KRect target = {0, 0, framebuffer.width, framebuffer.height};
uint32_t output_format;

output_format = zz9k_surface_native_rtg_format();
if (zz9k_surface_is_native_rtg_format(framebuffer.format) &&
    zz9k_image_build_framebuffer_session_begin_desc(
      &begin, ZZ9K_IMAGE_CODEC_JPEG, &target, output_format, 0) &&
    ZZ9KImageSessionBegin(&begin, &result) == ZZ9K_STATUS_OK) {
  /* Fill staging buffer, call ZZ9KImageSessionFeed() until COMPLETE. */
  ZZ9KImageSessionClose(result.session, 0);
}
```

Programs that need the session LVOs should check
`ZZ9K_LIBRARY_MIN_REVISION_IMAGE_SESSIONS`.

For a decode straight to the screen, select
`zz9k_surface_native_rtg_format()` and confirm the mapped framebuffer with
`zz9k_surface_is_native_rtg_format()`. That keeps the caller on the native
32-bit RTG byte order without repeating the format constant. Also use
`ZZ9KQueryCaps()` / `ZZ9KQueryService()` to confirm that the running firmware
advertises `ZZ9K_CAP_IMAGE_DECODE`.
`zz9k_image_stream_required_service_flags()` builds the service flag mask for
a streaming JPEG or PNG session, including the framebuffer or tile flag the
output mode needs. The image service descriptor reports the decoder features
with these flags:

| Flag | Meaning |
| --- | --- |
| `ZZ9K_SERVICE_FLAG_IMAGE_JPEG_BASELINE` | Baseline JPEG decode is available. |
| `ZZ9K_SERVICE_FLAG_IMAGE_JPEG_PROGRESSIVE` | Progressive JPEG decode is available. |
| `ZZ9K_SERVICE_FLAG_IMAGE_JPEG_DIRECT_BGRA` | JPEG can emit BGRA without an intermediate RGB buffer. |
| `ZZ9K_SERVICE_FLAG_IMAGE_JPEG_SCALING` | JPEG decode can scale. |
| `ZZ9K_SERVICE_FLAG_IMAGE_PNG_DIRECT_BGRA` | Streaming PNG can write 32-bit BGRA to a surface or framebuffer. Interlaced PNG and tile output are supported; PNG fit scaling and APNG are not. |
| `ZZ9K_SERVICE_FLAG_IMAGE_PNG_ONE_SHOT` | `ZZ9K_OP_DECODE_PNG` decodes a PNG file held in one shared buffer to a surface. `ZZ9K_OP_DECODE_GIF` stays unsupported. |
| `ZZ9K_SERVICE_FLAG_IMAGE_RGB888_OUTPUT` | Decoders can write `ZZ9K_SURFACE_FORMAT_RGB888`. |
| `ZZ9K_SERVICE_FLAG_IMAGE_SCALE_BILINEAR` | `ZZ9K_SCALE_BILINEAR` is accepted for 32-bit surfaces. |
| `ZZ9K_SERVICE_FLAG_IMAGE_SCALE_CLIPPED` | `ZZ9KScaleImageClipped()` is available. |
| `ZZ9K_SERVICE_FLAG_IMAGE_SCALE_BGRA_TO_RGB555_RGB565` | Scaling converts BGRA8888 to RGB555 or RGB565. |
| `ZZ9K_SERVICE_FLAG_IMAGE_STREAMING_INPUT` | Image sessions accept bounded input chunks. |
| `ZZ9K_SERVICE_FLAG_IMAGE_TILE_OUTPUT` | Image sessions can emit bounded BGRA tiles. |
| `ZZ9K_SERVICE_FLAG_IMAGE_FRAMEBUFFER_OUTPUT` | Image sessions can write the mapped RTG framebuffer. |
| `ZZ9K_SERVICE_FLAG_IMAGE_WEBP` | WebP image sessions; see [WebP decoding](#webp-decoding). |
| `ZZ9K_SERVICE_FLAG_IMAGE_WEBP_ANIMATION` | Timed WebP frames; see [Animation frames](#animation-frames). |

The libjpeg-turbo backend advertises baseline JPEG, progressive JPEG, direct
BGRA output and bounded fit scaling for image sessions. Fit scaling uses
libjpeg-turbo DCT scaling first, then a bounded row scaler when the image is
still larger than the target framebuffer. The libpng backend writes directly
or through staged tiles, as the interlace mode and destination require; use
the ARM scaler to fit or enlarge a PNG. `zz9k-services` prints these flags as
`jpeg-baseline`, `jpeg-progressive`, `jpeg-direct-bgra`, `jpeg-scaling`,
`png-direct-bgra`, `png-one-shot`, `scale-bilinear`, `scale-clipped`,
`streaming-input`, `tile-output` and `framebuffer-output`.

### WebP decoding

Codec ID `ZZ9K_IMAGE_CODEC_WEBP = 4` needs the image-service flag
`ZZ9K_SERVICE_FLAG_IMAGE_WEBP = 1U << 28`. Firmware decodes with libwebp
1.6.0, in the `WEBP.ZZM` module it loads on demand. The public image helpers,
picture.datatype, ZZView and ZZPlay use WebP when the flag is advertised.
Do not infer support from the codec constant or the generic image-decode
capability; a missing flag means the firmware has no WebP decoder.

An image session accepts lossy and lossless WebP with alpha. For animated
input it produces the first fully composited canvas, including frame offsets
and transparent canvas regions; later frames go through the
[animation calls](#animation-frames). The session checks the complete
container before any output.

- Input is assembled once in ARM-local storage, using the declared RIFF
  length. Each copied fragment is acknowledged at once; no output is published
  until EOF has validated the container and the still image or first canvas
  has decoded.
- Tile output reuses the caller's bounded tile buffer. After the compressed
  bytes are consumed, drain with empty EOF feeds, copy each `TILE_READY`
  result before the next feed, and continue until `COMPLETE`. Drains consume
  no input bytes.
- For surface, framebuffer and tiled output, the first `COMPLETE` reply
  reports the decoded canvas size in `tile_width` and `tile_height`.
  `bytes_written` counts all pixel bytes in that canvas, excluding row
  padding. For tiled output this is a total, not another tile to copy.
  Further empty EOF feeds return `COMPLETE` with `bytes_written` set to zero.
- The firmware limits are 8 MiB of compressed input, 8192 pixels per
  dimension and 6 MiPixels per canvas. One WebP session reserves the shared
  72 MiB decode-state budget, and the input, canvases, allocation headers and
  decoder workspace must fit in it. All of a session's allocations come from
  its own arena of a few large regions, so the frame count does not use
  entries of the 64-entry core-1 reset tracker. Running out of memory or
  tracker entries returns `NO_MEMORY`, even for inputs within those limits.
  The limits are implementation bounds, and inputs within them are not
  guaranteed to decode.
- Decoding requires core 1. An ARM-local destination surface must match the
  decoded canvas size exactly and use an explicit cache handoff. Partial
  ARM-local destination rectangles and FIT decoding are unsupported.
- An animation surface pitch must hold whole two-pixel YUV422CGX macropixels
  (`((width + 1) / 2) * 4` bytes). PRESENT copies the frame into the open
  `RGBFB_YUV422CGX` P96 PIP source bitmap, clipped to that bitmap. The PIP must
  be open before PRESENT, and its source width must be even. A PIP that is
  reopened, for example by a fullscreen toggle, is repainted with the frame on
  show. A bound SDK video session takes precedence over the PIP.
- A completed output, an error and a close release the decoder allocations.
  A core-1 fault poisons the session and reclaims its tracked blocks without
  running stale destructors.

### Animation frames

When the image service advertises `ZZ9K_SERVICE_FLAG_IMAGE_WEBP_ANIMATION`, the resident frame LVOs `ZZ9KImageAnimationFrameNext()`, `ZZ9KImageAnimationFramePresent()`, `ZZ9KImageAnimationFrameRetire()` and `ZZ9KImageAnimationRestart()` control timed WebP frames. Require `ZZ9K_LIBRARY_MIN_REVISION_IMAGE_ANIMATION`.

### Image Tool Smoke Tests

`zz9k-jpeg` decodes its built-in 2x2 JPEG vector when no file is given. It can
also decode a JPEG file into an offscreen BGRA surface, or show it in an RTG
window with `--fb`:

```sh
zz9k-jpeg
zz9k-jpeg Work:Pictures/test.jpg
zz9k-jpeg --fb Work:Pictures/test.jpg
zz9k-jpeg --fb --fit Work:Pictures/large.jpg
zz9k-jpeg --view Work:Pictures/test.jpg
zz9k-jpeg --fb --resize --hold 500 Work:Pictures/test.jpg
zz9k-jpeg --fb --hold 200 Work:Pictures/test.jpg
zz9k-jpeg --fb --keep Work:Pictures/test.jpg
```

On AmigaOS, `--fb` opens the shared image-window helper in fixed-size mode,
streams the JPEG into a bounded ARM-local BGRA source surface, and has the ARM
scaler draw that source into the window's inner rectangle. No pixels pass
through the m68k CPU. A large JPEG is decoded to a source surface no larger
than the framebuffer first, then scaled to the window. The tool backs up the
affected framebuffer rectangle with an ARM-local surface copy, shows the
image, and restores the rectangle before it exits. The helper requests
refresh events even in fixed-size mode and redraws on refresh. Drawing is
split into small clipped-scale bands, so a large bilinear draw does not hold
one mailbox call for long. Windowed redraws and the restore ask the helper for
the visible clips first and draw or copy only those. `--hold N` sets the
display time. `--view` is the standalone viewer mode: it implies windowed
framebuffer output, enables resizing, and waits for the window to close
instead of a fixed hold time.

`--resize` enables the window's size gadget, handles resize events, and
redraws through `ZZ9KScaleImageClipped()` after checking the image service for
`scale-clipped`. It is the hardware test of the clipped scaler path. Without
it, `--fb` uses a fixed-size window.

`zz9k-png` is the PNG hardware smoke tool. It streams a PNG file through the
image-session API in bounded input chunks and writes direct BGRA output to an
ARM-local surface, or draws it in an Intuition window with `--fb`:

```sh
zz9k-png Work:Pictures/test.png
zz9k-png --fb Work:Pictures/test.png
zz9k-png --fb --fit Work:Pictures/large.png
zz9k-png --view Work:Pictures/test.png
zz9k-png --fb --resize --hold 500 Work:Pictures/test.png
zz9k-png --fb --hold 200 Work:Pictures/test.png
zz9k-png --fb --keep Work:Pictures/test.png
```

On AmigaOS, `--fb` uses the same image-window path as `zz9k-jpeg`. The PNG
decoder writes to an ARM-local BGRA source surface, and the ARM scaler draws
it into the window's inner rectangle. Refresh and resize redraws query the
visible window clips before submitting clipped scale bands. Unless `--keep`
is given, the affected framebuffer rectangle is backed up with ARM surface
copies, and the restore copies back only the visible clips. Static PNG,
including interlaced input, is supported, and image sessions also support
tile output. APNG playback is not supported.

Double-click `ZZView` on Workbench or run it without arguments to choose
one or more pictures. You can also pass their names from the Shell:

```sh
ZZView Work:Pictures/test.jpg Work:Pictures/test.png Work:Pictures/test.webp
```

Use Project > Open (`O`) to replace the list. Cancel or a selection with
no displayable pictures leaves the current picture in place. You can also
set a picture icon's Default Tool to the installed path of `ZZView`.
The driver installer puts it beside `ZZPlay` in `SYS:Utilities/ZZ9000`
by default. If you used `C:zz9k-view` as a Default Tool, change it to
`SYS:Utilities/ZZ9000/ZZView` or the path you chose during installation.

View > Fit to Window (`F`) keeps the picture's proportions as you resize
the window. This is the starting mode. View > Actual Size (`1`) shows one
screen pixel per image pixel. Choose Zoom In (`+` or `=`) or Zoom Out (`-`)
to change the scale around the center of the view. The window title shows
the percentage. The scale carries over to the next picture.

Point at a detail and roll the wheel up to zoom in or down to zoom out.
The viewer keeps that detail under the pointer until it reaches an image
edge. Over a black margin the wheel zooms around the center instead.
Uncheck View > Wheel Zoom to scroll vertically at a fixed scale. The
choice applies in fullscreen too.

At a fixed scale, hold the left mouse button and drag the picture to
pan, even in fullscreen. For smoother dragging on large pictures, try
200% or 300%. At these settings the viewer can move the part already
on screen and scale just the newly exposed strips when the window is
unobstructed and the ZZ9000 draws the picture.

You can also drag a scrollbar. Each arrow key
moves one eighth of the visible width or height. A picture smaller than
the window stays centered. In Fit mode Right and Down advance to the
next picture, and Left and Up go back. Space and Backspace work in all
modes and skip files the viewer cannot display.

Press Return to fill the screen without window borders. You can still
use the menus, zoom and pan with the keyboard. Return or Esc restores the
original window. `R` redraws. `Q` quits in either view. Esc or the close
gadget quits in the normal window.

For a slideshow, open two or more pictures and press `S`. The viewer
loops through the list until you press `S` again. Choose 2, 5, 10 or 30
seconds from the Slideshow menu. The default is 5 seconds. The interval
starts when each picture appears. You can switch into or out of fullscreen
while the slideshow runs.

The ZZ9000 decodes JPEG, PNG and WebP into card memory. On native 32-bit
BGRA screens, Actual Size copies the visible pixels with `ZZ9KCopySurface()`.
When panning at Actual Size, Picasso96 can move the pixels already on
screen and the viewer draws only the newly exposed edges. The picture
must fill an unobscured window with at least as many pixels as an 828 by
526 view. Above 100%, smaller windows can also use this shortcut when
the pan moves the picture by a whole number of screen pixels.

Fit, zoom and color conversion use `ZZ9KScaleImageClipped()`. When memory
permits, the viewer saves one fully visible scaled view of up to 8 MiB
in graphics memory. It can then redraw the same view without scaling it
again. Moving or resizing the window, changing pictures, zooming or
scrolling discards that copy.

Leaving Fit reloads a JPEG at full resolution if Fit used a smaller
preview. RGB555 and RGB565 RTG screens require
`ZZ9K_SERVICE_FLAG_IMAGE_SCALE_BGRA_TO_RGB555_RGB565`.
An animated WebP shows its first composited canvas as a still;
ZZPlay plays timed animation.

For other formats, or if the card cannot load or draw the picture, the
viewer tries the installed AmigaOS picture DataTypes. The title shows
`DataType` instead of the card codec.

On Zorro III, the viewer blits an opaque DataType picture directly at 1:1
if Picasso96 already holds the bitmap in graphics memory. The first time
the picture needs scaling or the bitmap is in system memory, the viewer
copies the pixels to a card surface. That first zoom can take longer than
subsequent zooms. The copy needs a Picasso96 screen deeper than 8 bits that
matches the card's current framebuffer, and `PDTM_READPIXELARRAY`
(picture.datatype V43) to read the pixels as RGB.
When another screen takes over the display,
the viewer draws the DataType bitmap in software. It also does this on Zorro II,
on other screens, for pictures with a mask, alpha channel or transparent
colour, for HAM and Extra-Halfbrite pictures, and when the pixel read, a card
allocation, the copy or a card draw fails. Software scaling needs a second
bitmap for the scaled picture and supports dimensions up to 16383 pixels on
either axis. `zz9k-jpeg --view` and `zz9k-png --view` remain codec smoke
tests.

Viewer and datatype output should enumerate the visible layer or damage clip
regions and draw only inside those regions, so refresh,
occlusion and window stacking behave as Intuition and Layers expect. The
diagnostic tools' framebuffer rectangle model, with its hold and restore
steps, is not suitable there. The shared image-window helper has
host-tested rectangle intersection and damage-clip list construction in
`zz9k_image_window_intersect_rect()` and
`zz9k_image_window_build_damage_clips()`. On AmigaOS,
`zz9k_image_window_visible_clips()` walks the window layer's `ClipRect` list,
skips obscured clip rectangles, intersects the visible ones with the requested
damage rectangle, and returns the clipped draw list. The JPEG and PNG smoke
tools use that list for visible fill, scale and restore, so they can test
window stacking on real hardware.

`zz9k-jpeg-stream-demo` is the same bounded-input path written against the
public `zz9k.library` LVOs. It is a starting point for datatype classes and
other Amiga libraries that must use the stable LVO interface instead of the
SDK host helpers:

```sh
zz9k-jpeg-stream-demo Work:Pictures/test.jpg
zz9k-jpeg-stream-demo --fb Work:Pictures/test.jpg
```

The tool prints allocator diagnostics before it allocates its shared input
buffer. If it reports `no-memory`, compare the printed shared-buffer count,
surface count, invalid allocator slot count and largest free heap block to
tell leaked SDK resources from an allocator metadata problem.

## Streaming Video Sessions

The video service does not depend on one codec or container. It decodes
through media sessions (`ZZ9K_OP_MEDIA_SESSION_*`). A session is created with
separate `video_codec`, `container` and `output_format` fields plus an audio
codec (`ZZ9KMediaSessionBeginDesc`). Firmware advertises the combinations it
decodes with `ZZ9K_SERVICE_FLAG_VIDEO_*` bits. `output_format` is
`ZZ9K_VIDEO_OUTPUT_DIRECT_OVERLAY` (the P96 overlay) or
`ZZ9K_VIDEO_OUTPUT_SHARED_BUFFER`, which writes scaled pictures into a buffer
the client reads. The shared-buffer output, its opcode
`ZZ9K_OP_MEDIA_SESSION_OUTPUT_CONFIG`, status page 6 and the `zz9k-mediaout`
tool are described in [zz9k-media-output.md](zz9k-media-output.md).

The subpicture layer draws DVD subtitles and menu highlights into the pictures
of either output (`ZZ9K_OP_MEDIA_SESSION_SUBPICTURE`,
`ZZ9K_OP_MEDIA_SESSION_REFRESH`, status page 7 and the `zz9k-subpic` tool). It
is described in [zz9k-media-subpicture.md](zz9k-media-subpicture.md).

The video-session opcodes `0x0b00` to `0x0b03` (begin, write, decode, close)
are retired. The numbers stay reserved: firmware answers them with
`ZZ9K_STATUS_UNSUPPORTED` and will not reuse them. The host library has no
`zz9k_video_session_*` calls, request or reply helpers, or
`ZZ9KVideoSession*Desc` and `ZZ9KVideoSessionResult` types; use the media
session calls below. The `ZZ9K_VIDEO_SESSION_*` flag and state constants stay
in `zz9k/abi.h` because ZZPlay uses them.

The decoder configuration and source geometry are fixed for a session. A
decode that produces a frame holds it. `zz9k_media_session_present` publishes
the decoder-owned planar frame to the active overlay compositor and
`zz9k_media_session_discard` drops it; the client passes no P96 bitmap pointer
or pitch:

```c
ZZ9KMediaSessionBeginDesc begin = {0};
ZZ9KMediaSessionMainResult result;

begin.video_codec = ZZ9K_VIDEO_CODEC_MPEG1;
begin.container = ZZ9K_VIDEO_CONTAINER_MPEG_PS;
begin.width = width;
begin.height = height;
begin.output_format = ZZ9K_VIDEO_OUTPUT_DIRECT_OVERLAY;
begin.audio_codec = ZZ9K_MEDIA_AUDIO_NONE;
zz9k_media_session_begin(ctx, &begin, &result);

/* After writing input: decode a picture, then present it. */
zz9k_media_session_decode(ctx, result.session, 0U, &result);
zz9k_media_session_present(ctx, result.session, 0U, &result);
```

Compressed input arrives in bounded shared-buffer chunks with
`ZZ9KMediaSessionWriteDesc`; mark the final chunk with
`ZZ9K_MEDIA_SESSION_WRITE_EOF`. The firmware may take part of a write:
`bytes_written` reports this write's count and `bytes_accepted` the running
total, and the client resends the rest (with the EOF flag again if it was the
final chunk). End of input takes effect only once the last byte is in.
The `ZZ9K_MEDIA_SESSION_RESULT_NEED_INPUT`, `FRAME_HELD` and `DONE` result
flags drive the client loop without exposing backend state.

`build/zzplay` is the standalone AmigaOS media player. It is packaged and
installed as `ZZPlay`; the build output keeps the lower-case name:

```text
ZZPlay Work:Video/test.mpg
ZZPlay --fps Work:Video/test.mpg
ZZPlay --benchmark Work:Video/test.mpg
ZZPlay Work:Audio/test.mp3
ZZPlay --audio=ahi Work:Audio/test.mp3
ZZPlay --audio=mhi Work:Audio/test.mp3
ZZPlay --audio=none --benchmark Work:Audio/test.mp3
```

It plays MPEG-1 and MPEG-2 Program Streams and Transport Streams, WebM and
Matroska, MP3, FLAC and Ogg Vorbis (see [zzplay.md](zzplay.md) for the full
format list). MPEG video opens a P96 overlay window, publishes decoder-owned
planar frames directly, and paces through `timer.device`. Standalone MP3 uses
the accelerated audio-stream service with generic AHI output, or the optional
`mhizz9000.library` path when ZZ9000AX is present.

ZZPlay also plays MP3, FLAC and Ogg Vorbis audio from `http://` and
`https://` addresses through `bsdsocket.library` (with AmiSSL 6.1 or later for
`https://`), and lists and searches music services through the service modules
in `C/Providers/`: internet radio and Plex Media Server. Network audio uses
the same card decode and output paths as files; [zzplay.md](zzplay.md)
describes the network, Browse window, modules and ARexx.

On a matched Zorro II stack, Program Stream and Transport Stream video works
only after the driver has acknowledged a generation-1 layout with a PIP pool
large enough for the aligned YUV422 frame. It uses a 24 KiB input window and a
32 KiB PCM ring. Video too large for the pool is unsupported, and P96 rejects
any pool overrun. The standalone MP3 fallback uses a card-only compressed ring
plus 32 KiB PCM and 16 KiB staging windows.

For standalone MP3, `--audio=auto` tries to acquire MHI before playback and
falls back to accelerated decode plus AHI only when that acquisition fails.
`--audio=mhi` never falls back. `--audio=ax` is not a standalone-MP3 backend,
and MHI is not a Program Stream or Transport Stream MP2 backend. ZZPlay holds
only one AHI, MHI or direct-AX owner at a time.

`--fps` prints rolling and final playback FPS plus `decode-call` FPS, which
leaves out deliberate pacing and includes time waiting for earlier queued
overlay composition. `--benchmark` also turns off pacing, so playback FPS is
the uncapped end-to-end throughput for firmware comparisons. Console reports
are sampled every two seconds to keep their own cost small. Program Stream and
Transport Stream audio is synchronized to video through AHI or a compatible
direct AX output. A new codec is added as a codec/container backend entry and
advertised with a service flag; the session lifecycle stays the same.

**MPEG Program Stream sessions** (`ZZ9K_VIDEO_CODEC_MPEG1` or
`ZZ9K_VIDEO_CODEC_MPEG2` with `ZZ9K_VIDEO_CONTAINER_MPEG_PS`) decode pictures
up to a 1920-pixel side and 1920&times;1088 pixels in either orientation; a
larger picture fails at Begin with `ZZ9K_STATUS_UNSUPPORTED`. At HD sizes
playback is best effort: late video may be dropped to keep the audio going.
Frames carry the picture size; the plane pitches are the macroblock-rounded
coded width. MPEG-1 sessions take audio `ZZ9K_MEDIA_AUDIO_NONE` or
`ZZ9K_MEDIA_AUDIO_MP2`; MPEG-2 sessions also take LPCM and AC-3. For these
sessions `ZZ9K_MEDIA_DECODE_SKIP_TO_KEYFRAME` skips B-pictures (no other
picture predicts from them). When playback is far behind,
`ZZ9K_MEDIA_DECODE_SKIP_TO_I_PICTURE` discards dependent P and B pictures
until the next I picture resets the reference chain. Skipped pictures still
advance the video clock, so a client can catch up without holding audio
behind video.

**MPEG Transport Stream sessions** (`ZZ9K_VIDEO_CODEC_MPEG1` or
`ZZ9K_VIDEO_CODEC_MPEG2` with `ZZ9K_VIDEO_CONTAINER_MPEG_TS`, container id 3)
have the Program Stream size limits, frame layout, timeline and skip flags.
The input is 188-byte packets, or 192-byte M2TS packets (a 4-byte timestamp
before each 188-byte packet). The firmware finds the packet size from the sync
bytes and finds them again after damaged bytes. It follows the first program
of the PAT, and in its PMT the first video stream of stream type 0x01 or 0x02
and the first audio stream of type 0x03 or 0x04.

FFmpeg can mark MPEG tracks as private data (0x06) in M2TS. For a program
registered as HDMV, ZZPlay and `MPEG2.ZZM` can fill a missing track from
a private entry, including one with a language tag. A matching PES start
must carry the appropriate stream ID and an MPEG video sequence header or
MPEG audio frame header in the same packet. Explicit MPEG types take
priority. Ordinary 188-byte TS packets still require explicit types.

Audio is `ZZ9K_MEDIA_AUDIO_NONE` or `ZZ9K_MEDIA_AUDIO_MP2` for both codecs; Begin
refuses AC-3 and LPCM with `ZZ9K_STATUS_UNSUPPORTED`. Other streams, packets
with the transport error flag and packets without payload are skipped. A gap
in the continuity counter of a followed stream drops the picture or audio
packet being assembled. A stream with no PMT or no recognized MPEG video
track produces no pictures. No service flag names Transport
Stream support: firmware without it refuses container 3 at Begin with
`ZZ9K_STATUS_UNSUPPORTED`. The flags that apply are those of a Program Stream
(`ZZ9K_SERVICE_FLAG_VIDEO_MPEG_PS`, with `ZZ9K_SERVICE_FLAG_VIDEO_MPEG2` for
MPEG-2).

**WebM sessions** use `ZZ9K_VIDEO_CONTAINER_WEBM` with `ZZ9K_VIDEO_CODEC_VP8`
or `ZZ9K_VIDEO_CODEC_VP9`, and audio `ZZ9K_MEDIA_AUDIO_NONE`,
`ZZ9K_MEDIA_AUDIO_OPUS` or `ZZ9K_MEDIA_AUDIO_VORBIS`. They need
`ZZ9K_SERVICE_FLAG_VIDEO_WEBM_VP8`, `ZZ9K_SERVICE_FLAG_VIDEO_WEBM_VP9`,
`ZZ9K_SERVICE_FLAG_VIDEO_MEDIA_OPUS` and `ZZ9K_SERVICE_FLAG_VIDEO_MEDIA_VORBIS`
respectively. The same backends decode those codecs in Matroska.

The card accepts any frame size up to a safety limit: longest side &le; 1920
and pixel count &le; 1920&times;1088 (2,088,960), in either orientation
(landscape, or portrait like phone recordings), and with odd dimensions.
Larger streams fail at `ZZ9K_OP_MEDIA_SESSION_BEGIN` with
`ZZ9K_STATUS_UNSUPPORTED`.

On the 666 MHz Cortex-A9, real-time playback reaches about 1280&times;720 for
VP8 and 854&times;480 for VP9. Above that, playback is best effort: audio
stays continuous, and when video lags audio by more than 500 ms the client
can skip to keyframes with the `ZZ9K_MEDIA_DECODE_SKIP_TO_KEYFRAME` flag in
`ZZ9KMediaSessionCommandPayload.flags`.

Opus audio decodes at 48 kHz S16BE (mono or stereo). Vorbis audio decodes at
the stream's native rate (8000..96000 Hz), and the card's audio pump converts
it. Matroska timestamps are converted to the 90 kHz media clock using
`TimestampScale`.

## Audio Decode Jobs

The audio service defines feature flags `mp3-decode`, `pcm-mix`, `resample`
and `pcm16-stereo` for `ZZ9K_OP_DECODE_MP3`, `ZZ9K_OP_MIX_AUDIO` and
`ZZ9K_OP_RESAMPLE_AUDIO`. Firmware may advertise one only after its path is
implemented and tested on hardware. Current firmware advertises `mp3-decode`;
it does not implement MIX_AUDIO or RESAMPLE_AUDIO and answers them with
`ZZ9K_STATUS_UNSUPPORTED`. `mp3-decode` means decode to PCM and says nothing
about ZZ9000AX: every ZZ9000 can decode MP3, and firmware routes the PCM to
ZZ9000AX or card-local output separately when that hardware is present.

MP3 decode jobs use shared buffers for both input and output:

```c
ZZ9KAudioDecodeDesc desc;
ZZ9KAudioDecodeResult result;

zz9k_audio_build_decode_desc(
    &desc, input.handle, 0, input.length, output.handle, 0, output.length,
    0, 0, ZZ9K_AUDIO_SAMPLE_FORMAT_S16LE, ZZ9K_AUDIO_DECODE_FLAG_EXPECT_END);

if (ZZ9KDecodeMp3(&desc, &result) == ZZ9K_STATUS_OK) {
  /* result.bytes_written bytes of PCM are in output */
}
```

`output_hz` and `output_channels` may be zero to keep the source MP3 rate
and channel count. Callers of the resident LVO should check
`ZZ9K_LIBRARY_MIN_REVISION_AUDIO_DECODE`.

`ZZ9K_AUDIO_DECODE_FLAG_EXPECT_END` says that the source range is the
complete MP3 file. With it, the firmware fails the call with
`ZZ9K_STATUS_BAD_REQUEST` when the input does not end cleanly: the last frame
is cut off, bytes that are not a tag follow the last frame, or the decoder
stopped before the end of the stream (for example when the file holds more
frames than its Xing or Info header counts). The output contents are undefined
after `BAD_REQUEST`. These tags do not count as faults: an ID3v2 tag at the
start, and an ID3v1 tag (with or without its `TAG+` block) or an APEv2 tag
(with or without a header) at the end. A Lyrics3 tag is not recognised and
counts as bytes after the last frame. The check looks at the end of the
stream only. The decoder drops a damaged frame in the middle in both modes,
and neither mode reports it.

A file cut off exactly between two frames is reported only when it starts with
a Xing or Info header, because that header declares the sample count and the
decode delivers fewer samples. Without that header the length is unknown, and
such a file looks complete.

Running out of output space is not a fault. The call succeeds with
`bytes_consumed` short of the source length and `ZZ9K_AUDIO_DECODE_RESULT_END`
clear, with or without `EXPECT_END`. A frame whose PCM fits only in part is
not counted in `bytes_consumed`.

Without `EXPECT_END`, the same damaged input decodes what it can and succeeds.

`ZZ9K_AUDIO_DECODE_RESULT_END` is set when the decoder used all the source
bytes. After a complete decode `bytes_consumed` equals the source length,
also when an ID3v1 or APEv2 tag follows the audio. Without `EXPECT_END`, a
cut-off last frame or trailing junk also leaves `END` set, because the decoder
skips what it cannot decode, and the last frame is missing from the output.
`END` alone does not show that every frame was decoded; pass `EXPECT_END` when
that matters. `zz9k-mp3` passes it on the one-shot path, so it reports a file
with a cut-off end as `BAD_REQUEST`.

`ZZ9KAudioStreamBegin(const ZZ9KAudioStreamBeginDesc *desc, ZZ9KAudioStreamResult *result)` begins an MP3-only stream. Use `ZZ9KAudioStreamBeginEx()` to select a codec. The result sets `ZZ9K_AUDIO_STREAM_RESULT_DONE` when EOF has been decoded and all PCM has been read. The sample-format constants are `ZZ9K_AUDIO_SAMPLE_FORMAT_S16LE`, `ZZ9K_AUDIO_SAMPLE_FORMAT_S16BE`, `ZZ9K_AUDIO_SAMPLE_FORMAT_S32LE` and `ZZ9K_AUDIO_SAMPLE_FORMAT_S32BE`.

### Stream playback and gain

`ZZ9KAudioStreamPlay()` binds a stream to the ZZ9000AX output; `ZZ9KAudioStreamStop()` pauses playback and keeps the session. Closing the session or resetting the mailbox unbinds it. Require `ZZ9K_LIBRARY_MIN_REVISION_AUDIO_PLAYBACK` and `ZZ9K_CAP_AUDIO_PLAYBACK`; firmware without them returns `ZZ9K_STATUS_UNSUPPORTED`. `ZZ9KAudioStreamSetGain(session, gain, flags, result)` requires `ZZ9K_LIBRARY_MIN_REVISION_AUDIO_STREAM_GAIN` and `ZZ9K_SERVICE_FLAG_AUDIO_STREAM_GAIN`. Gain is per session, under the active scene: 0 is silence, 128 keeps the scene level, and `flags` must be zero. The request is `ZZ9K_OP_AUDIO_STREAM_GAIN` (`0x0515`); the LVO is `ZZ9K_LVO_AUDIO_STREAM_SET_GAIN` (`-318`).

### Codec-aware audio streaming and PCM contract

`ZZ9KAudioStreamBeginEx()` (`ZZ9K_LVO_AUDIO_STREAM_BEGIN_EX`, `-348`) opens
the same bounded shared-memory stream as `ZZ9KAudioStreamBegin()`
(`ZZ9KAudioStreamFeed()`, `ZZ9KAudioStreamRead()`,
`ZZ9KAudioStreamClose()`) for any supported codec. Firmware without it
returns `ZZ9K_STATUS_UNSUPPORTED`; the library does not fall back to an
MP3-only Begin.

| Field | Contract |
| --- | --- |
| Codecs | `enum ZZ9KAudioCodec` defines `ZZ9K_AUDIO_CODEC_MP3` (1), `ZZ9K_AUDIO_CODEC_FLAC` (2) and `ZZ9K_AUDIO_CODEC_VORBIS` (3). `ZZ9KAudioStreamBeginExDesc.codec` selects the codec. Unknown or unavailable values return `ZZ9K_STATUS_BAD_REQUEST` or `ZZ9K_STATUS_UNSUPPORTED`. |
| Rate and channels | Set `output_hz` to 0 for the source rate and `output_channels` to 0 for the source channel count. Nonzero values ask the firmware to reduce the PCM before it reaches the ring; see [Rate and channel reduction](#rate-and-channel-reduction). `ZZ9KAudioStreamResult.sample_rate` and `channels` return the layout of the PCM in the ring. |
| PCM format | `ZZ9K_AUDIO_SAMPLE_FORMAT_S16LE` (1), `S16BE` (2), `S32LE` (3) and `S32BE` (4) select signed linear PCM containers. A 24-bit source in a 32-bit container is left-aligned: bits 31..8 hold the sample and bits 7..0 are zero. Unsupported codec and format combinations return `ZZ9K_STATUS_UNSUPPORTED`. |
| Cursors | `bytes_consumed`, `bytes_produced`, `pcm_write`, `pcm_read` and the capacities are byte counts. A read acknowledgement must cover whole PCM frames (`channels * bytes_per_sample`). |
| Format stability | Sample rate, channel count and sample format are fixed after the header is decoded. An unannounced format change faults the session. |
| Consumer | A session is either read back unbound (`ZZ9KAudioStreamRead()`) or bound to playback (`ZZ9KAudioStreamPlay()`). Binding while another session owns playback returns `ZZ9K_STATUS_BUSY`. |
| End and drain | `ZZ9K_AUDIO_STREAM_FEED_EOF` finishes the stream and returns `ZZ9K_AUDIO_STREAM_RESULT_DONE` after the PCM is consumed. `ZZ9K_AUDIO_STREAM_FEED_DRAIN` requires `ZZ9K_CAP_AUDIO_STREAM_DRAIN` (and library revision 27, `ZZ9K_LIBRARY_MIN_REVISION_AUDIO_STREAM_DRAIN`). It decodes complete frames, plays out queued PCM until `ZZ9K_AUDIO_STREAM_RESULT_DRAINED`, and keeps incomplete compressed input for a later feed. |
| Cleanup | Close frees the decoder allocations and invalidates the session handle. A mailbox reset or firmware restart invalidates every active session. |

### Rate and channel reduction

Firmware that reports `ZZ9K_SERVICE_FLAG_AUDIO_STREAM_REDUCE` (bit 27 of the
audio service flags, printed as `stream-reduce` by `zz9k-services`) honours
`output_hz` and `output_channels` in `ZZ9KAudioStreamBegin()` and
`ZZ9KAudioStreamBeginEx()`, for MP3, FLAC and Vorbis. The ARM reduces the PCM
before it enters the ring, so the 68k reads less data and needs no filter of
its own. Firmware without the flag returns `ZZ9K_STATUS_UNSUPPORTED` for a
nonzero value; the client then retries Begin with both fields zero and
converts on the 68k.

| Field | Contract |
| --- | --- |
| `output_channels` | 0 keeps the stream layout. 1 writes mono: a stereo stream is mixed down as `(L + R + 1) >> 1`, the average with halves rounded up. 2 writes stereo: a mono stream is copied to both channels. Any other value returns `ZZ9K_STATUS_UNSUPPORTED`. |
| `output_hz` | 0 keeps the stream rate. A nonzero value is a maximum rate. The firmware picks the smallest divisor d in {1, 2, 4} with `stream_rate / d <= output_hz`, or 4 when none fits, and keeps every d-th sample after a low-pass filter. The ring rate is `stream_rate / d` rounded to the nearest integer. A stream rate at or below `output_hz` is left alone. |
| Sample format | `ZZ9K_AUDIO_SAMPLE_FORMAT_S16LE` and `S16BE` only. A nonzero `output_hz` or `output_channels` with an S32 format returns `ZZ9K_STATUS_UNSUPPORTED`. The ring keeps the requested byte order. |
| Result layout | `sample_rate` and `channels` in every `ZZ9KAudioStreamResult` describe the PCM written to the ring after reduction. They stay 0 until the decoder has read the stream header, as without reduction. |
| Cursors and water marks | `bytes_produced`, `pcm_write`, `pcm_read`, `low_water_bytes` and `high_water_bytes` count ring bytes, that is reduced PCM. A read acknowledgement covers complete reduced frames. A bound stream plays the reduced rate through the ZZ9000AX converter. |
| Rate change | The divisor follows the decoder rate. When a native codec reports a different rate or channel count, it gets a new divisor and a cleared filter, and `sample_rate` and `channels` in later results follow. The MP3 stream faults on a rate change, as it does without reduction. |

Divisors for common sources:

| Stream rate | `output_hz` 48000 | `output_hz` 32000 | `output_hz` 22050 | `output_hz` 11025 |
| ---: | ---: | ---: | ---: | ---: |
| 48000 | 1 (48000) | 2 (24000) | 4 (12000) | 4 (12000) |
| 44100 | 1 (44100) | 2 (22050) | 2 (22050) | 4 (11025) |
| 32000 | 1 (32000) | 1 (32000) | 2 (16000) | 4 (8000) |
| 22050 | 1 (22050) | 1 (22050) | 1 (22050) | 2 (11025) |

Each cell is the divisor followed by the ring rate in hertz.

The decimator is a 59-tap linear-phase half-band FIR with Q30 taps and 64-bit
accumulation; a divisor of 4 runs two stages in cascade. Measured on the host
build of the firmware code with sine sweeps at 48 kHz:

| Divisor | Passband deviation, 0 to 0.40 x ring rate | 1 kHz gain | Alias rejection |
| ---: | ---: | ---: | ---: |
| 2 | 0.0003 dB | 0.0001 dB | 86.7 dB |
| 4 | 0.0003 dB | -0.0006 dB | 87.4 dB |

Alias rejection is the weakest suppression of any input frequency that would
fold into the 0 to 0.40 x ring rate band, with a 16-bit rounding floor near
-98 dB. The filter history and decimation phase persist between decode
calls, so the output does not depend on how the stream is cut into feeds and
reads. Each stage delays the PCM by 29 samples of its input rate (about 0.6
ms at 48 kHz); the last few samples of a stream stay in the filter when the
stream ends.

### FLAC sessions

`ZZ9K_AUDIO_CODEC_FLAC` needs `ZZ9K_SERVICE_FLAG_AUDIO_FLAC_STREAM` and
`ZZ9K_CAP_AUDIO_FLAC`; firmware that does not advertise them refuses FLAC.

- Feed the complete native file from byte 0 (`fLaC`). The firmware skips
  metadata other than STREAMINFO itself.
- `output_format` must be `S16BE` (sources of at most 16 bits), `S16LE` (the
  little-endian form of that 16-bit container; a deeper source is narrowed to
  the top 16 bits of the 32-bit MSB-justified sample) or `S32BE` (up to 24
  bits). `S32LE` answers `ZZ9K_STATUS_UNSUPPORTED` at Begin; any other value
  is `ZZ9K_STATUS_BAD_REQUEST`.
- Samples are MSB-justified in a big-endian container
  (`value << (container_bits - source_bits)`), interleaved, at the native rate
  and channel count; `S16LE` is the same 16-bit value stored little-endian.
  `sample_rate` and `channels` stay 0 until STREAMINFO is parsed.
- The first Feed that parses STREAMINFO returns `ZZ9K_STATUS_UNSUPPORTED` for
  more than two channels, more than 24 bits, `S16BE` with a deeper source,
  rates outside 8000..192000 Hz, Ogg-FLAC or ID3v2-prefixed input, or a
  largest frame that cannot fit `pcm_ring_capacity`.
- Corrupt, CRC-failing or truncated input faults with
  `ZZ9K_STATUS_IO_ERROR`, and allocation failure with
  `ZZ9K_STATUS_NO_MEMORY`. Later Feed and Read calls repeat the fault status.
- A frame is decoded only once it is fully buffered: the next frame header is
  present, `FEED_EOF` was given, or a CRC-verified tail arrived under
  `FEED_DRAIN`. So `input_ring_capacity` must hold at least one compressed
  frame plus a chunk; a ring that cannot accept the next chunk while the
  decoder waits for a frame faults with `ZZ9K_STATUS_IO_ERROR`.
- `ZZ9KAudioStreamPlay()` binds an `S16LE` mono or stereo session whose rate
  the AX pump can convert to 48 kHz (8000, 11025, 12000, 16000, 22050, 24000,
  32000, 44100, 48000, 88200, 96000). Any other format, channel count or rate
  answers `ZZ9K_STATUS_UNSUPPORTED` (the client falls back to AHI); Play before
  the rate is known answers `ZZ9K_STATUS_BAD_REQUEST`. 11025 Hz is converted
  in 40 ms quanta, because 20 ms is not a whole number of frames.
- Gain, Stop, Play again, Feed EOF and drain, and the result fields behave as
  for an MP3 session.

### Ogg Vorbis sessions

`ZZ9K_AUDIO_CODEC_VORBIS` needs `ZZ9K_SERVICE_FLAG_AUDIO_VORBIS_STREAM` and
`ZZ9K_CAP_AUDIO_VORBIS`; firmware that does not advertise them refuses
Vorbis.

- Feed the complete `.ogg` or `.oga` file from byte 0 (the identification BOS
  page).
- `output_format` must be `S16BE` or `S16LE`: Tremor's fixed-point output,
  narrowed to 16 bits and stored in the requested byte order. 32-bit formats
  answer `ZZ9K_STATUS_UNSUPPORTED` at Begin, and so does firmware running
  without its second core, because Vorbis decodes only on core 1.
- Samples are interleaved at the native rate and channel count; `sample_rate`
  and `channels` stay 0 until the identification header is parsed. The Feed
  that parses it returns `ZZ9K_STATUS_UNSUPPORTED` for more than two channels
  or rates outside 8000..192000 Hz. The first page answers
  `ZZ9K_STATUS_UNSUPPORTED` for a logical stream that is not Vorbis (Opus,
  Ogg-FLAC, Theora and so on).
- Only one logical stream is decoded. A second BOS page (multiplexed, or a
  chained second link) stops decoding and later input is discarded. Once
  every PCM byte of the first stream has been published and acknowledged by
  `ZZ9KAudioStreamRead()`, the next Feed or Read returns
  `ZZ9K_STATUS_UNSUPPORTED`. That can be the Read that acknowledges the last
  bytes, whose acknowledgement still applies. A player can therefore play the
  first link completely and then stop with an unsupported-stream error.
- Bytes after the stream's EOS page that are not an Ogg page (for example an
  ID3v1 tag) are ignored.
- Corrupt input (page CRC, lost or out-of-sequence page, broken packet,
  missing or out-of-order header) and truncated input (EOF before the EOS page
  or inside a packet) fault with `ZZ9K_STATUS_IO_ERROR`. Allocation failure,
  including reaching the 1 MiB per-session decoder ceiling, faults with
  `ZZ9K_STATUS_NO_MEMORY`. Later Feed and Read calls repeat the fault status.
- Comment headers are checked while streaming and never buffered, so embedded
  cover art of any size is accepted. Setup headers and audio packets larger
  than 64 KiB, and codebooks with more than 8192 used entries, answer
  `ZZ9K_STATUS_UNSUPPORTED`.
- Firmware copies input into its own page buffer, so any
  `input_ring_capacity` works, and a drained session waits for the next page.
- `ZZ9KAudioStreamPlay()` accepts an `S16LE` mono or stereo Vorbis session at
  the same pump rates as FLAC and answers `ZZ9K_STATUS_UNSUPPORTED` otherwise.
  Gain, Stop and the result fields behave as for MP3.

`ZZ9KAudioStreamClose()` of a FLAC or Vorbis session never answers
`ZZ9K_STATUS_BUSY`. The session handle is invalid as soon as Close returns
(further Feed, Read, Play or Close calls answer `ZZ9K_STATUS_BAD_HANDLE`).
When the decoder heap belongs to the second core, the firmware releases it
there in the background and keeps the session slot reserved until that is
done.

### Water marks and diagnostics

`ZZ9KAudioStreamBeginDesc.low_water_bytes` is the PCM-ring refill threshold:
while a session is bound to the AX output, the firmware tops the decoded PCM
ring up again whenever it drains to this level. It is checked against
`pcm_ring_capacity`, as is `high_water_bytes`; pass zero to refill only on
explicit feeds. `high_water_bytes` caps the PCM the firmware produces in one
mailbox call; pass zero for the firmware default, or a value below the PCM
ring capacity to keep decode work in small slices for interactive callers.

`zz9k-mp3` is a low-level decode and transport diagnostic; ZZPlay is the
player. `zz9k-mp3 --stats` prints timing counters for file reads, staging-buffer
copies, feed calls, PCM copies, output writes and read acknowledgements. Run
it without `--out` to measure decode and mailbox throughput without pulling
PCM back to DOS, then with `--out` to separate the transfer and filesystem
cost.

## Audio Control Plane and Metering

The firmware owns an audio control plane in the audio service. Named scenes
own the master DSP chain (LPF, 10-band EQ, prefactor, output volume and pan).
Stream owners submit source trims, bounded by policy, on top of an operator
baseline. Metering for each direction can be read as snapshots that do not
tear. The firmware saves scene state in `ZZ9000.CFG`. The opcodes are at the
top of the audio range:

| Opcode | Value | Purpose |
| --- | --- | --- |
| `ZZ9K_OP_AUDIO_SCENE_SELECT` | `0x0509` | Make a scene active (glitch-free commit) |
| `ZZ9K_OP_AUDIO_SCENE_WRITE` | `0x050a` | Stage one scene parameter; `ZZ9K_AUDIO_SCENE_WRITE_FLAG_COMMIT` commits the staged group atomically |
| `ZZ9K_OP_AUDIO_TRIM_SUBMIT` | `0x050b` | Submit this owner's source-trim balance; the reserved `ZZ9K_AUDIO_BALANCE_NEUTRAL` word releases the trim back to the baseline; the result reports the applied pair, the bound and `ZZ9K_AUDIO_TRIM_RESULT_BOUNDED` |
| `ZZ9K_OP_AUDIO_METER_READ` | `0x050c` | Read one direction's framed snapshot (generation-checked, read-and-clear peak hold) |
| `ZZ9K_OP_AUDIO_SCENE_SAVE` | `0x050d` | Start the non-blocking save to `ZZ9000.CFG` (write a temporary file, then replace); the result is `ZZ9K_AUDIO_SCENE_SAVE_QUEUED` (watch `save_status` in the state), `ZZ9K_AUDIO_SCENE_SAVE_BUSY` or `REJECTED`; the save never blocks mailbox dispatch |
| `ZZ9K_OP_AUDIO_CONTROL_STATE_GET` | `0x050e` | Active scene, baseline and applied pairs, the derived AX-equivalent boundary, the per-card Paula and AX clean ceilings, flags, stereo separation, and the save status in the last word |

While firmware restores a lost DSP program, scene select, write, save and
trim submit (including a neutral release) return `ZZ9K_STATUS_BUSY`. Retry
the request after recovery. Meter and control state reads remain available.

All payloads use the shared 48-byte inline layout, big-endian, mirrored as
`ZZ9KAudio*Payload` structs in `include/zz9k/abi.h`. Staged scene parameters
use the `ZZ9K_AUDIO_SCENE_PARAM_*` ids. The value ranges differ per parameter:
EQ and prefactor are 0..100 with 50 as 0 dB; scene volume is 0..100 with 100
as 0 dB (the `audio_adau_set_vol_pan` range); the pair parameters (baseline
and trim balances) pack two 0..255 mixer legs, 127 = 0 dB each, in the same
packing as the `AP_DSP_SET_VOLUMES` register.

Per-card gain calibration uses `ZZ9K_AUDIO_SCENE_PARAM_CALIBRATION` (17), a
global scene-write parameter. Its value packs the measured Paula clean ceiling
in bits 15..0 and the AX clean ceiling in bits 31..16; both are 1..4095. The
firmware derives the Paula weight as AX/Paula and the enforced AX-equivalent
boundary as the weighted sum of both ceilings, Paula × weight + AX, which is
2 × AX. State get returns both ceilings in the words at offsets
24 and 28; the save status stays the last word, at offset 44. The pair applies
live through the normal staged commit and is saved as `audio_ceiling_paula` /
`audio_ceiling_ax` on scene Save. Scene Save also keeps an existing
`audio_limiter` configuration key.

Stereo separation applies to all card output, Paula and AX alike, and is not
part of a scene. `ZZ9K_AUDIO_SCENE_PARAM_SEPARATION` (18) stages it through
`ZZ9K_OP_AUDIO_SCENE_WRITE` as a percentage from 0 to
`ZZ9K_AUDIO_SEPARATION_MAX` (100); a larger value returns
`ZZ9K_STATUS_BAD_REQUEST`. The scene index is ignored, but a write that sets
`ZZ9K_AUDIO_SCENE_WRITE_FLAG_COMMIT` still needs a valid one, like every
commit. The value takes effect at the next commit. 100, the default, is full
stereo and 0 is mono. State get returns the live value in the word at offset
32 and sets `ZZ9K_AUDIO_CONTROL_FLAG_SEPARATION` (bit 1) in `flags`. Firmware
without stereo separation leaves the word zero and the flag clear, so check
the flag before reading the word. Scene Save stores the value as
`audio_separation`, which the firmware also applies at boot. The DSP matrix is
described in [zz9000ax/README.md](../../zz9000ax/README.md).

Scene names are user labels kept beside the master-chain parameters. They
have no opcode of their own. `ZZ9K_AUDIO_SCENE_PARAM_NAME` (16) stages a name
chunk through `ZZ9K_OP_AUDIO_SCENE_WRITE`: bits 15..8 are the first character
and bits 7..0 the second, each printable ASCII or the `0x0000` terminator. A
rename stages the complete name, up to 8 chunks or 16 characters, and then
commits once; that commit makes no DSP writes. The `audio_scene<N>_nm1..8`
keys save names in `ZZ9000.CFG` with the same packing.
`ZZ9K_OP_AUDIO_CONTROL_STATE_GET` does not report names: editors read them
from the CFG file or from their own staged edits. An absent or empty name
keeps the firmware's built-in `Scene N` label.

For `ZZ9K_OP_AUDIO_TRIM_SUBMIT`, the balance word is the requested absolute
combined pair; the firmware computes the deltas from the baseline.
`ZZ9K_AUDIO_BALANCE_NEUTRAL` (`0x7f7f`) is reserved and means "no trim from
this owner": the firmware replies with the operator baseline pair as applied,
unbounded, and does not restage the mixer. An absolute 127/127 trim therefore
cannot be requested; an owner that wants the baseline submits the reserved
word.

`ZZ9K_OP_AUDIO_SCENE_SAVE` runs the temporary-file-then-replace SD sequence as
a firmware state machine, stepped by the service loop with at most one FatFs
call per pass, so normal SD traffic interleaves with Zorro service and the
save does not hold mailbox dispatch. The firmware's SDPS command, read and
write polls have a two-second deadline: a controller that never signals
completion returns an I/O error instead of spinning core 0. The reply comes at
once:

- `ZZ9K_AUDIO_SCENE_SAVE_QUEUED` (3) when the save started, or is queued
  behind an active DSP commit;
- `ZZ9K_AUDIO_SCENE_SAVE_BUSY` (4) when a previous save is still running; the
  new request is refused, so retry after the current save finishes;
- `ZZ9K_AUDIO_SCENE_SAVE_REJECTED` when boundary validation runs before the
  reply.

A save queued behind a DSP commit is validated only after that commit
finishes, so its rejection is reported later. Clients see every queued
outcome by polling `ZZ9K_OP_AUDIO_CONTROL_STATE_GET`: its `save_status` word
reports `ZZ9K_AUDIO_SCENE_SAVE_QUEUED` while the save runs and the most recent
final status afterwards.

Current firmware advertises `ZZ9K_CAP_AUDIO_CONTROL` (bit 25),
`ZZ9K_CAP_AUDIO_METERING` (bit 26) and `ZZ9K_SERVICE_FLAG_AUDIO_CONTROL`
(bit 21). The audio service descriptor reports 28 opcode slots through
`0x051b`, including the reserved `0x050f`–`0x0511` gap and the unimplemented
`0x0501` and `0x0502`; the control plane occupies `0x0509` to `0x050e`.
Firmware without the control plane leaves the bits clear, so gate on them like
any other feature:

```c
if (!zz9k_has_capabilities(caps.capability_bits, ZZ9K_CAP_AUDIO_CONTROL)) {
  /* firmware without the control plane: fall back, never corrupt playback */
}
```

Metering snapshots (`ZZ9KAudioMeterResultPayload`) frame one direction per
reply. Peaks are unsigned 16.16 (0x00010000 = digital full scale), counters
saturate instead of wrapping, `generation` must agree across the frames of one
read, and `ZZ9K_AUDIO_METER_RESULT_HOLD_RESET` marks the read-and-clear peak
hold. The enforced combined-level ceiling that the trim and scene paths clamp
against, its bench-measured value, the method, and the procedure for changing
it are in the firmware repository's `docs/audio-saturation-ceiling.md`.

## Audio Fabric Direct-Ring Plane

The audio fabric grants host-visible rings, bound to a generation, to independent producers. The firmware reserves slot 0 for the playback pump. Zorro III has two direct-ring slots; Zorro II has one compact slot and refuses a second acquisition.

Current firmware sets `ZZ9K_CAP_AUDIO_FABRIC` and reports `ZZ9K_SERVICE_FLAG_AUDIO_FABRIC` in the audio service; the hardware results are in the firmware's `docs/audio-fabric.md`. Treat a missing capability as a clean decline: older firmware advertises nothing here.

| Opcode | Value | Purpose |
| --- | --- | --- |
| `ZZ9K_OP_AUDIO_FABRIC_STATE_GET` | `0x0512` | Read a framed per-slot snapshot with generation, 64-bit cursors, heartbeat age, starvation, peak and clip state |
| `ZZ9K_OP_AUDIO_RING_ACQUIRE` | `0x0513` | Acquire a ring bound to a generation, and the negotiated control-block grant |
| `ZZ9K_OP_AUDIO_RING_RELEASE` | `0x0514` | Release the slot under its active generation |

Values `0x050f` to `0x0511` belonged to the withdrawn copy-submit transport and are never reused.

Each grant reports the board-visible ring and control offsets, the capacity, the 3,840-byte/20-ms period layout, the sample contract, the applied gain and the bus slot count. The control block has two 64-byte lines with separate owners. The producer line publishes generation, write cursor, heartbeat and flags. The firmware line publishes generation, consumed cursor and status. Both lines use big-endian 32-bit fields and even/odd seqlocks.

The steady data path makes no mailbox copy. A producer writes the data, makes
the range visible, and commits its write cursor. The firmware checks the
producer line and returns ring credits through the consumed cursor. Producers
use those credits for backpressure; `FABRIC_STATE_GET` is telemetry.

`ZZ9K_AUDIO_RING_ACQUIRE_FLAG_SOURCE_RATE` (bit 0) requests a lease at a
source rate, as the AHI driver uses. The request carries a `source_rate_hz`
word in what was reserved space, and the grant answers with sample contract
`ZZ9K_AUDIO_RING_CONTRACT_SOURCE_RATE_STEREO_S16LE` and the checked rate in
its `source_rate` result word (48000 for a bypass grant). The accepted rates
are the conversion table's rates whose 20 ms period is a whole number of
frames that fits one 48 kHz period: 8000, 12000, 16000, 22050, 24000, 32000,
44100 and 48000 Hz. The firmware converts each 20 ms source period
(`rate/50 * 4` bytes) to the 48 kHz output with the per-slot conversion
kernel; the ring layout words still describe 3,840-byte periods. Firmware with
this feature reports `ZZ9K_SERVICE_FLAG_AUDIO_FABRIC_RATE` in the audio
service. Older firmware rejects any nonzero acquire-flags word with
`ZZ9K_STATUS_BAD_REQUEST`, which tells a client to fall back. The matched AHI
driver mixes at its selected AHI rate and leases the card-side conversion.

`ZZ9K_AUDIO_RING_ACQUIRE_FLAG_IDLE_PAUSED` (bit 2, valid with PCM and codec
leases) asks the firmware not to run its 2,000 ms heartbeat timeout while the
producer line carries `PAUSED`. It is for a client that cannot publish while
the host operating system is active, such as a WHDLoad audio plugin that
pauses its lease before the host leaves it. The timeout runs again from the
next tick after the producer clears `PAUSED`. A paused lease of a client that
died holds its slot until the next Amiga reset. No service flag advertises
it: firmware without it answers `BAD_REQUEST`.

`ZZ9K_AUDIO_RING_ACQUIRE_FLAG_CODEC` (bit 3) requests card-side MP3, FLAC,
Ogg Vorbis or raw PCM playback. Use a zero `source_rate_hz` and no
`SOURCE_RATE` flag. A successful grant returns
`ZZ9K_AUDIO_RING_CONTRACT_CODEC_STREAM` and source rate zero. Older firmware
answers `BAD_REQUEST`, and the client can fall back to a PCM lease. After
acquire, the host starts, flushes or loops tracks by writing stream markers
under the producer seqlock, with no mailbox calls between tracks. The control
fields and the cursor and status rules are in
[Stream markers and codec leases](../../docs/audio-fabric.md#stream-markers-and-codec-leases).

The typed client calls in `include/zz9k/audio.h` check grants, wrap ring
writes, publish producer state, read firmware credits, refresh heartbeats and
release under the generation. The resident mailbox path accepts a bypass grant
(no rate conversion) only when no source-rate conversion was requested. It
checks that a returned grant matches the requested contract and source rate,
and releases a malformed or mismatched grant before reporting failure.
`tools/zz9k-fabriclease.c` tests acquire, direct writes, credit pacing,
heartbeat recovery, low-rate telemetry, drain, Ctrl-C cleanup and the Zorro II
single-slot refusal.

Zorro II aperture-layout generation 2 reserves one 48 KiB direct region and leaves 16 KiB in the general host-window heap. Zorro III grants two 16-period rings. Firmware or a bitstream without the matched layout declines cleanly.

## Voice Engine

The firmware mixes up to 32 wavetable voices at 48 kHz into its own audio
fabric slot. A program uploads samples into a card-side bank, then queues
timestamped command records through a shared-memory ring. The contract (the
timeline and lead, the command records, uploads, the status block, the
heartbeat and the Zorro II buffer sizes) is in [zz9k-voice.md](zz9k-voice.md).

The calls are `ZZ9KVoiceOpen()`, `ZZ9KVoiceClose()`, `ZZ9KVoiceReset()`,
`ZZ9KVoiceUpload()`, `ZZ9KVoiceWrite()` and `ZZ9KVoiceGetStatus()`, at `-354`
to `-384` (`ZZ9K_LVO_VOICE_OPEN` to `ZZ9K_LVO_VOICE_GET_STATUS`; registers in
[Library calls](#library-calls)). Require
`ZZ9K_LIBRARY_MIN_REVISION_AUDIO_VOICE` (42). The descriptors, record builders
and status helpers are in `zz9k/voice.h`, which `zz9k/sdk.h` includes. Open,
Close, Reset and Upload are mailbox calls and return a `ZZ9K_STATUS_*` code.
Write returns the number of records it queued. Write and GetStatus only touch
the session's shared buffers, so the resident library does not take its
transport lock for them. Call GetStatus at least every 500 ms: the firmware
closes a session whose heartbeat stays unchanged for 2 seconds.

Open accepts `ZZ9K_VOICE_OPEN_FLAG_LOW_LATENCY` from revision 43
(`ZZ9K_LIBRARY_MIN_REVISION_VOICE_LOW_LATENCY`). The flag adds no call. A
revision 42 library refuses it with `ZZ9K_STATUS_BAD_REQUEST` before anything
reaches the card, the same status that firmware without the mode returns, so
a client falls back by opening again without the flag. `ZZ9KVoiceGetStatus()`
fills the same `ZZ9KVoiceStatus` either way; the jitter words come from
`zz9k_voice_jitter_read()` on `session.status`.

From revision 44, every Voice API call and the buffers Open allocates carry
the calling task's client id, the id `ZZ9KCall()` sends (see
[Mailbox clients and resource ownership](#mailbox-clients-and-resource-ownership)).
The firmware ties the session to the id of the Open and refuses a Close, Reset
or Upload under any other id with `ZZ9K_STATUS_BAD_HANDLE`. Before revision
44 the Voice API sent client 0, so only a task that never opened the library
could mix it with `ZZ9KCall()` uploads on one session.

The mailbox opcodes are `ZZ9K_OP_AUDIO_VOICE_OPEN` (`0x0518`), `_CLOSE`
(`0x0519`), `_RESET` (`0x051a`) and `_UPLOAD` (`0x051b`). The firmware sets
`ZZ9K_SERVICE_FLAG_AUDIO_VOICE` (bit 28) on Zorro III and on Zorro II.
Firmware without the voice engine answers Open with
`ZZ9K_STATUS_UNSUPPORTED`. On Zorro II an open can also answer
`ZZ9K_STATUS_NO_MEMORY` when the host window has no room for the session
buffers; see the discovery section of the voice guide. The stereo sample
formats have their own flag, `ZZ9K_SERVICE_FLAG_AUDIO_VOICE_STEREO` (bit 29),
reported with the voice flag. The voice guide describes the formats and the
timing helpers in `zz9k/voice.h`.

## Decompression Jobs

The codec service decompresses from one shared buffer into another:
`ZZ9K_OP_DECOMPRESS` under `ZZ9K_SERVICE_CODEC`.

```c
#include "zz9k/compression.h"

ZZ9KDecompressDesc desc;
ZZ9KDecompressResult result;

if (zz9k_compression_build_decompress_desc(
      &desc, ZZ9K_COMPRESSION_GZIP,
      compressed.handle, 0, compressed_length,
      output.handle, 0, output_capacity,
      ZZ9K_DECOMPRESS_FLAG_EXPECT_END)) {
  zz9k_decompress(ctx, &desc, &result);
}
```

The same request shape serves `ZZ9K_COMPRESSION_LZMA_ALONE` and
`ZZ9K_COMPRESSION_LZMA2` when the firmware advertises the matching codec
service flag. An LZMA2 payload is one byte of LZMA2 properties followed by the
raw LZMA2 stream, which matches the property byte stored in simple 7z
folders.

The service decompresses payloads only and parses no ZIP, LHA or 7z
container. CLI tools and datatypes parse archive and container metadata on the
Amiga and send the raw deflate, zlib, gzip, LZMA-alone, LZMA2 and LHA payloads
to the ARM when the firmware advertises the matching `ZZ9K_SERVICE_CODEC`
flags. `ZZ9K_COMPRESSION_LZ4_BLOCK` and its flag are defined, but current
firmware does not implement LZ4. Full `.7z` support needs more tool-side
parsing for solid blocks, multi-coder folders, filters and encrypted or
unsupported methods.

Programs that call `zz9k.library` directly can submit the same job through
`ZZ9KCall()` with `zz9k_request_decompress()` and decode the completion with
`zz9k_reply_decompress_result()`. The codec service has no dedicated LVO.

Callers must require `ZZ9K_CAP_COMPRESSION`, query `ZZ9K_SERVICE_CODEC`, and
check `zz9k_compression_required_service_flags(desc.algorithm)` before
submitting work. An unsupported algorithm is a normal difference between
firmware versions, not a fatal SDK error.

### Test, stream and feed

Firmware that advertises `ZZ9K_SERVICE_FLAG_CODEC_DECOMPRESS_TEST` also
supports `ZZ9K_OP_DECOMPRESS_TEST` through `zz9k_decompress_test()`. It reads
the compressed shared buffer, decodes into an ARM-local scratch buffer, and
returns the decoded byte count and CRC32 without a decoded shared buffer.
Archive `t` commands should use it, because `ZZ9K_OP_DECOMPRESS` needs both
the packed input and the full output in the shared heap.

Firmware that advertises `ZZ9K_SERVICE_FLAG_CODEC_DECOMPRESS_STREAM` adds
streamed extraction: `ZZ9K_OP_DECOMPRESS_STREAM_BEGIN`,
`ZZ9K_OP_DECOMPRESS_STREAM_READ` and `ZZ9K_OP_DECOMPRESS_STREAM_CLOSE`. A
caller starts a session with `zz9k_decompress_stream_begin()`, has the ARM
fill a reusable shared output buffer with `zz9k_decompress_stream_read()`,
writes each chunk to disk, and closes the session. Archive and container
parsing stays on the Amiga, but the complete decoded file no longer has to fit
in the SDK shared heap. Current firmware streams `ZZ9K_COMPRESSION_LZMA_ALONE`
for LZMA-alone files and simple `.7z` LZMA entries, and
`ZZ9K_COMPRESSION_LZMA2` for simple `.7z` LZMA2 entries.

Firmware that also advertises `ZZ9K_SERVICE_FLAG_CODEC_DECOMPRESS_FEED` adds
`ZZ9K_OP_DECOMPRESS_STREAM_FEED` and `zz9k_decompress_stream_feed()`. The
caller begins the stream with `ZZ9K_DECOMPRESS_FLAG_FEED_INPUT`, feeds
compressed chunks through a reusable shared input buffer, reads decoded chunks
into a reusable shared output buffer, and feeds again whenever the read result
reports `ZZ9K_DECOMPRESS_RESULT_NEED_INPUT`. Then the packed input no longer
has to fit in the shared heap either. The generic `decompress-feed` flag means
the feed operation exists. The zlib-based algorithms advertise their feed
support separately with `deflate-feed`, `zlib-feed` and `gzip-feed`.
LZMA-alone and LZMA2 feed support is covered by their algorithm flags plus the
generic `decompress-feed` flag, for compatibility with the first firmware
that had feed.

`zz9k-archive` sizes its two CPU-visible feed buffers from the acknowledged
host window: together they get `min(48 KiB, host heap)`, split evenly between
input and output, so a generation-2 Zorro II layout (16 KiB heap) streams
with 8 KiB chunks. A pair that does not fit is retried at half the size, down
to 4 KiB. Verify-only streams use a card-only output buffer.

### LZH decode and batches

`ZZ9K_COMPRESSION_LH1`, `LH5`, `LH6` and `LH7` decode the LHA methods
`-lh1-`, `-lh5-`, `-lh6-` and `-lh7-` with `ZZ9K_OP_DECOMPRESS` when the codec
service advertises `ZZ9K_SERVICE_FLAG_CODEC_LZH` (`lzh`). LZH has no end
marker, so `dst_capacity` must equal the member's exact decoded size.
`ZZ9K_OP_DECOMPRESS_TEST` answers `ZZ9K_STATUS_UNSUPPORTED` for these
algorithms.

`ZZ9K_OP_DECOMPRESS_BATCH` (`0x0606`, flag
`ZZ9K_SERVICE_FLAG_CODEC_DECOMPRESS_BATCH`, `decompress-batch`) decodes many
LZH members in one call. The caller builds an arena in one shared buffer: a
48-byte header, up to `ZZ9K_BATCH_MEMBER_LIMIT` (1024) 32-byte member
descriptors, the concatenated compressed members, an output region in
`ZZ9K_BATCH_MODE_EXTRACT`, and 16-byte result rows that the firmware writes.
`ZZ9K_BATCH_MODE_TEST` decodes and discards. `zz9k/batch.h` lays out and
writes the arena; `zz9k_decompress_batch()` (or
`zz9k_request_decompress_batch()` and
`zz9k_reply_decompress_batch_result()`) submits it and returns
`members_total`, `members_ok` and `members_failed`. `members_ok` counts
completed decodes only: the firmware does not compare the expected CRC, so
check each result row's CRC-16 yourself. A test-mode member may expand to at
most `ZZ9K_BATCH_TEST_MAX_EXPECTED` (64 MB).

### zz9k-archive

`zz9k-archive` is the archive front end built on the codec service:

```sh
zz9k-archive l archive.zip
zz9k-archive l archive.7z
zz9k-archive l archive.lha
zz9k-archive t archive.tar.gz
zz9k-archive t payload.lzma
zz9k-archive t --capacity 1048576 stream-with-unknown-size.lzma
zz9k-archive x -o RAM:Extracted archive.zip
zz9k-archive x --overwrite -o RAM:Extracted archive.zip
zz9k-archive x --skip-existing -o RAM:Extracted archive.zip
zz9k-archive x --dry-run -o RAM:Extracted archive.zip
zz9k-archive x --match Prefs/ -o RAM:Extracted archive.lha
zz9k-archive x --strip-components 1 -o RAM:Extracted archive.tar.gz
```

Every member name that could be extracted passes the same path-safety checks
before testing or extraction. Absolute paths, parent-directory components,
backslashes and Amiga volume or device names containing `:`, such as
`SYS:Prefs`, are rejected, not rewritten into an output path.

Extraction does not replace existing output files by default and prints
`output exists, use --overwrite:` with the blocked path. Pass `--overwrite`
to allow replacement, or `--skip-existing` to leave existing files untouched
and go on with later members; skipped files are reported on an `s` line.
Existing directories may be reused for archive directory entries and parent
paths, but a file where a directory is expected, or the reverse, is refused.
If an output file path is already a directory, the tool prints
`output path is a directory:`. If an archive directory entry would be created
where an output file exists, it prints `output path is a file:`.

`--dry-run` applies the same extraction filters, stripped output paths and
overwrite or skip checks without creating directories or writing files.
Entries that would be extracted are reported on a `dry` line.

`--match text` filters members by a substring of the normalized archive path,
for list, test and extract. TAR, streamed tar.gz, ZIP, LHA and 7z use the same
filter. Parent directories that a matching file needs are still created.

`--strip-components n` removes `n` leading path components from extraction
output paths, after archive path normalization and before the output path
safety checks. Entries that become empty after stripping are skipped, as is
usual for top-level archive directory entries.

#### Formats

The tool lists, tests and extracts gzip, LZMA-alone, tar, tar.gz, ZIP (store
and deflate), LHA and 7z. The ARM codec service decompresses ZIP deflate,
gzip, known-size LZMA-alone, and simple 7z Deflate, LZMA and LZMA2 payloads.
LZMA-alone streams with an unknown unpacked size can be tested or extracted
when the caller gives `--capacity bytes`. Container metadata of TAR, LHA and
ZIP stays on the Amiga, so path handling, overwrite policy and file-system
rules stay in the CLI.

When the codec service reports `decompress-stream`, `zz9k-archive x` streams
LZMA-alone payloads and 7z LZMA and LZMA2 entries: the packed input stays in
shared memory and a small shared output buffer is reused for decoded chunks,
so a large decoded file needs no shared allocation of its size. When
`decompress-feed` is also present, the tool prefers feed mode for testing and
extraction and also reuses the shared input buffer, so a large packed file
needs no full packed shared allocation either. For LZMA-alone, the feed path
reads only the file header first and then streams the archive file from disk
into the shared input buffer.

LHA:

- Level-0 and level-1 `-lh0-` stored members are listed, tested and extracted
  on the Amiga, and `-lhd-` directory entries are created during extraction.
- Level-1 and level-2 headers are parsed far enough to list base names, apply
  the file-name and directory-name extension headers, and skip
  extension-header chains.
- `-lh1-`, `-lh5-`, `-lh6-` and `-lh7-` members decode on the card when the
  codec service advertises `lzh` and the member fits the board heap. On Zorro
  III with `decompress-batch`, `t` and `x` send many members in one batch
  arena. Zorro II skips the large batch arenas and uses the per-member path. A
  member too large for the board heap, or a card without `lzh`, decodes on the
  Amiga with the embedded LHa for UNIX decoder subset from `jca02266/lha`
  1.14i-ac20220213; the tool then prints
  `lha lhN too large for board heap, software decode:` for that member.
- Other compressed LHA methods are not supported.

ZIP:

- Listing reads only the end-of-central-directory (EOCD) tail and the central
  directory from the file. `l` does not read local headers.
- Test and extraction read each member's local header just before that
  member's data, so the first member starts without a pass over the
  archive. Stored entries are copied from the archive file by byte range.
- Deflate test sends only the compressed entry range through the codec. With
  firmware that supports raw-deflate `deflate-feed`, the tool streams the
  member from disk through reusable shared input and output buffers for `t`
  and `x`: tests check the decoded byte count without allocating the
  compressed member or the decoded output, and extraction writes decoded
  chunks straight to the output file.
- Firmware with only the generic `decompress-feed` flag falls back to the
  one-shot `decompress-test` path, which needs no decoded output allocation
  but needs the compressed member to fit in the shared heap. ZIP deflate
  extraction on such firmware reads each member completely, which works for small
  entries but not for large packed members.
- The parser accepts empty ZIP archives (zero entries, first record is the
  EOCD), a central-directory digital signature record after the entry
  records, Zip64 extra fields that resolve to 32-bit sizes and local-header
  offsets in central and local headers, and Zip64 EOCD records whose entry
  counts and central-directory ranges fit the 32-bit model. That covers small
  archives from tools that write Zip64 metadata as a precaution. Members
  larger than 2 GiB are outside the 32-bit archive model.
- For non-empty ZIPs, `t` and `x` compare each member's central-directory
  entry with its local header name, flags, method, CRC and sizes before
  trusting the payload offset; entries with a data descriptor may leave CRC
  and sizes out of the local header. A member whose local header does not
  match fails with `zip local header mismatch:`, and the remaining members are
  still processed.
- Member names with backslash separators are normalized to `/`;
  current-directory components such as a leading `./` or an embedded `/./`
  are removed, and duplicate slashes are collapsed before the common
  path-safety checks. Archive-root metadata entries such as `./` are skipped.
  Directory entries are recognized by a trailing slash in the
  central-directory name or by DOS or Unix directory bits in the external
  attributes.
- If a deflate test still fails, the tool prints the entry name, packed size,
  expected unpacked size, data offset, ZIP flags and ARM test output limit.
  Extraction failures print the same fields plus the feed output limit.

gzip and tar:

- When the firmware advertises `gzip-feed`, plain `.gz` files also use the
  file-backed path: the tool parses the gzip header from the probe buffer,
  reads only the four-byte ISIZE footer, and streams the compressed file
  through reusable shared buffers for `t` and `x`, with no full packed-input
  or decoded-output shared allocation. Gzip header file names are normalized
  with the same slash and current-directory rules as member names.
- `.tar.gz` and `.tgz` files use the same gzip feed path plus a streaming tar
  parser: decoded tar blocks are used as they arrive, so `l`, `t` and `x` keep
  tar semantics without holding the decoded tar image in memory.
- Firmware without `gzip-feed` falls back to reading the complete file.
- The tar parser normalizes current-directory components and duplicate
  slashes, skips archive-root entries such as `./` without using an output
  entry slot, applies GNU long-name records and per-file PAX `path=` records
  to the following entry, and then runs the common path-safety checks. GNU
  long-name and PAX path metadata that resolves to the archive root is
  skipped instead of rejecting the archive.
- Directory entries are recognized by the directory typeflag or a trailing
  slash. Symlinks, hard links, device nodes, FIFOs, volume headers and GNU
  long-link metadata are skipped, not extracted as regular files. Empty tar
  archives and metadata-only tar streams are accepted with zero entries. Raw
  tar detection accepts `ustar` archives, checksum-only tar headers, and empty
  tar archives with the required zero blocks.
- Streaming tar and tar.gz handling sizes PAX metadata storage from the PAX
  header size, so extended headers with extra timestamp or comment records
  still reach the following file entry. PAX `size=` records are honoured in
  full-read listing, pre-counting and streaming extraction, so archives that
  need them stay in sync after the following file header. Other tar metadata
  layers are not supported.
- Tar headers are checksum-validated in both the full-read and the streaming
  path before the entry is trusted; POSIX unsigned and old signed checksum
  sums are both accepted. Size fields accept octal and positive GNU/POSIX
  base-256 encoding within the SDK's 32-bit archive model.

7z:

- The tool lists, tests and extracts unencoded 7z headers with empty-file and
  empty-directory metadata and simple 7z Copy streams without the codec
  service. Copy folders with several substreams are split into normal file
  entries when the folder is stored contiguously, and 7z archives with no
  files stay on the metadata-only path, so a multi-file Copy archive can be
  listed, tested and extracted without reading the container into
  memory.
- For listing and Copy extraction, the tool reads only the 7z metadata header
  and copies the packed file range from the archive straight to the output
  file.
- A single-folder Deflate stream with one file and one pack stream goes
  through the raw Deflate codec, with no prefix, streamed from disk.
- A single-folder LZMA stream with one file, one pack stream and the normal
  5-byte LZMA coder properties is converted to the LZMA-alone stream form.
  With `decompress-feed`, test and extract send the synthetic 13-byte
  LZMA-alone header separately from the packed bytes instead of allocating a
  wrapped payload, and stream the packed range from disk without reading the
  container first.
- A single-folder LZMA2 stream with one file, one pack stream and the normal
  1-byte LZMA2 property goes through the LZMA2 codec, with the property byte
  prepended in the shared input buffer. If the feed or stream path reports
  `no-memory` while allocating the ARM-side dictionary, `zz9k-archive` falls
  back to a one-shot LZMA2 decode for entries whose decoded output fits in the
  SDK shared heap; that path uses the decoded output buffer as the dictionary.
  Larger entries with large dictionary properties still need enough ARM heap
  for the streaming dictionary.
- Simple compressed Deflate, LZMA and LZMA2 folders with several substreams
  are listed with their substream names and sizes. On the file-backed `t` and
  `x` path the tool decodes the folder once with `decompress-feed`, splits the
  decoded bytes across the entries, and checks CRCs for the selected
  substreams when the archive has them.
- Copy-encoded headers are decoded by reading only the encoded header stream
  range and then parsed normally; if that stream has CRC metadata, the copied
  bytes are checked before parsing. Deflate, LZMA and LZMA2 encoded headers
  are decoded through the codec service before parsing, which covers archives
  made with header compression.
- The parser checks the start-header CRC and the next-header CRC before it
  trusts the metadata. Common timestamp and attribute metadata is skipped;
  unknown file metadata properties are rejected. Member names are decoded from
  UTF-16, backslashes become `/`, current-directory components such as a
  leading `./` or an embedded `/./` are removed, and duplicate slashes are
  collapsed before the path-safety checks. Archive-root entries such as `./`
  are skipped and use no output entry slot.
- Multi-coder and filter-chain folders, encrypted streams and more complex
  solid layouts are not supported. Such folders report
  `7z unsupported layout: ...` with the reason, for example a multi-coder or
  filter-chain folder or several input or output streams.
- On a failed LZMA test or extract with `no-memory`, the tool prints the
  packed size, requested output size, parsed dictionary size and the 5-byte
  LZMA properties, then the allocator state including Shared heap free and
  Largest free block. If the shared heap is healthy but the codec reports
  `no-memory`, the ARM-side LZMA decoder workspace allocation most likely
  failed, usually because of a large dictionary setting in the archive.

CRC checks: gzip `t` and `x` and tar.gz feed operations compare the decoded
CRC32 that the ARM reports with the gzip trailer. ZIP stored entries are
checked on the Amiga, and ZIP deflate entries compare the ARM result CRC32
with the central directory before reporting success. Simple 7z Copy entries
check the file data CRC on the Amiga with a streamed file-range CRC, and
simple 7z Deflate, LZMA and LZMA2 entries compare the ARM result CRC32
whenever the unencoded 7z metadata has a per-file digest. Gzip headers that
set FHCRC are rejected if the header CRC16 does not match.

## Crypto Hash Jobs

The crypto service hashes and authenticates shared-buffer data. Current
firmware supports SHA-1, SHA-256, HMAC-SHA1, HMAC-SHA256 and Poly1305.
`zz9k/abi.h` also defines SHA-384, SHA-512 and BLAKE2s, which the firmware
refuses.

```c
ZZ9KCryptoHashDesc desc;
ZZ9KCryptoResult result;

if (zz9k_crypto_build_hash_desc(&desc, ZZ9K_CRYPTO_HASH_SHA256,
                                input.handle, 0, input_length,
                                output.handle, 0)) {
  ZZ9KCryptoHash(&desc, &result);
}
```

For HMAC, use `zz9k_crypto_build_hmac_desc()` with a key buffer handle, offset
and length. Async callers build the request with
`zz9k_request_crypto_hash()` and decode the completion with
`zz9k_reply_crypto_result()`.

For Poly1305, use `zz9k_crypto_build_poly1305_desc()` with a 32-byte one-time
key.

These are crypto primitives only, with no HTTPS stack, AmiSSL adapter or
browser integration; [the crypto guide](zz9k-crypto-acceleration.md) covers
the AmiSSL provider. Callers must check `ZZ9K_CAP_CRYPTO` and the service
before using them, and should treat an unsupported algorithm as a normal
firmware-version result.

`zz9k-hash` is a real-card smoke test for this path. Without arguments it
hashes the built-in `abc` vector and checks the returned SHA-256 digest:

```sh
zz9k-hash
zz9k-hash --alg sha1
zz9k-hash --alg sha256 --hmac key abc
zz9k-hash --alg poly1305
```

`zz9k-crypto-demo` is the public `zz9k.library` example for these crypto
services. It uses only LVO calls: one `ZZ9KCryptoHash()` SHA-256 job, one
`ZZ9KCryptoHashBatch()` with SHA-1 and SHA-256 descriptors, one
`ZZ9KCryptoStream()` ChaCha20 RFC block vector, and one `ZZ9KCryptoAead()`
ChaCha20-Poly1305 RFC record with a decrypt round trip:

```sh
zz9k-crypto-demo
```

When the firmware advertises the crypto capability, `zz9k-bench` also prints
SHA-1, SHA-256, HMAC-SHA1 and HMAC-SHA256 throughput lines. It also measures
16 KiB HMAC-SHA256 and Poly1305 records through the batch API, which is closer
to TLS workloads.

For several independent records, use `zz9k_crypto_hash_batch()` or
`ZZ9KCryptoHashBatch()` instead of repeated synchronous calls:

```c
ZZ9KCryptoHashDesc descs[16];
ZZ9KCryptoResult results[16];

/* Fill each descriptor with src/dst offsets and HMAC key fields. */
ZZ9KCryptoHashBatch(descs, results, 16, 16, ZZ9K_DEFAULT_TIMEOUT_TICKS);
```

The helper keeps up to `max_in_flight` requests submitted, maps each
completion to its result slot, and uses the normal mailbox timeout budget.
Library callers should require `ZZ9K_LIBRARY_MIN_REVISION_CRYPTO_HASH_BATCH`.

## Crypto Stream Jobs

The stream-cipher job works on shared buffers. Current firmware supports
ChaCha20 with a 32-byte key and a 12-byte nonce:

```c
ZZ9KCryptoStreamDesc desc;
ZZ9KCryptoResult result;

if (zz9k_crypto_build_chacha20_desc(&desc, input.handle, 0,
                                    input_length, output.handle, 0,
                                    key_buffer.handle, 0,
                                    nonce_buffer.handle, 0, 1)) {
  ZZ9KCryptoStream(&desc, &result);
}
```

This is a crypto primitive, not a TLS or AmiSSL integration. Callers must
check `ZZ9K_CAP_CRYPTO` and the service before using it.

`zz9k-chacha` is the real-card smoke test for this path. It runs an RFC 8439
ChaCha20 block vector through the ARM service, then decrypts the result with
the same job and checks the round trip:

```sh
zz9k-chacha
```

Library callers should require `ZZ9K_LIBRARY_MIN_REVISION_CRYPTO_STREAM`.

For several independent stream chunks, use `zz9k_crypto_stream_batch()` or
`ZZ9KCryptoStreamBatch()` instead of repeated synchronous calls:

```c
ZZ9KCryptoStreamDesc descs[16];
ZZ9KCryptoResult results[16];

/* Fill each descriptor with src/dst offsets, key, nonce, and counter. */
ZZ9KCryptoStreamBatch(descs, results, 16, 16, ZZ9K_DEFAULT_TIMEOUT_TICKS);
```

`zz9k-bench` measures ChaCha20 both as one synchronous full-buffer job and as
pipelined 16 KiB chunks. Library callers should require
`ZZ9K_LIBRARY_MIN_REVISION_CRYPTO_STREAM_BATCH` for the batch call.

## Crypto AEAD Jobs

The AEAD job encrypts or decrypts one TLS-style record with
ChaCha20-Poly1305:

```c
ZZ9KCryptoAeadDesc desc;
ZZ9KCryptoResult result;

if (zz9k_crypto_build_chacha20_poly1305_desc(
      &desc, plaintext.handle, 0, plaintext_length,
      ciphertext.handle, 0, aad.handle, 0, aad_length,
      key_buffer.handle, 0, nonce_buffer.handle, 0)) {
  ZZ9KCryptoAead(&desc, &result);
}
```

Encryption writes the ciphertext at `dst_offset` and appends the 16-byte tag
right after it. Decryption sets `ZZ9K_CRYPTO_AEAD_FLAG_DECRYPT`, reads the
ciphertext from `src_offset` and the tag right after the ciphertext, and
writes the plaintext to `dst_offset`. `src_length` is always the plaintext or
ciphertext length without the tag. The nonce buffer is read from offset 0.

The same call runs AES-128-GCM and AES-256-GCM on firmware that advertises
`ZZ9K_SERVICE_FLAG_CRYPTO_AES_GCM`. `zz9k_crypto_build_aes_gcm_desc()` takes a
16-byte or 32-byte key, encodes the AES algorithm in the AEAD flags, and uses
a 12-byte nonce and a 16-byte tag laid out as above. The descriptor rules are
in [the crypto guide](zz9k-crypto-acceleration.md).

`zz9k-aead` runs the RFC 8439 ChaCha20-Poly1305 vector through the ARM
service, checks the ciphertext and tag, then decrypts and checks the round
trip:

```sh
zz9k-aead
```

For several independent AEAD records, use `zz9k_crypto_aead_batch()` or
`ZZ9KCryptoAeadBatch()` instead of repeated synchronous calls:

```c
ZZ9KCryptoAeadDesc descs[16];
ZZ9KCryptoResult results[16];

/* Fill each descriptor with src/dst offsets, AAD, key, and nonce fields. */
ZZ9KCryptoAeadBatch(descs, results, 16, 16, ZZ9K_DEFAULT_TIMEOUT_TICKS);
```

Library callers should require `ZZ9K_LIBRARY_MIN_REVISION_CRYPTO_AEAD` for
the single call and `ZZ9K_LIBRARY_MIN_REVISION_CRYPTO_AEAD_BATCH` for the
batch call. `zz9k-bench` reports the synchronous full-buffer AEAD path as
`ARM ChaCha20-Poly` and pipelined 16 KiB records as `ARM ChaCha20-Poly pipe`.

## Crypto Key Exchange / Verify

The crypto service also runs the asymmetric handshake primitives.
`ZZ9KCryptoKeyExchange()` runs a scalar-multiply key exchange and writes the
32-byte shared secret to the output buffer. The algorithms are X25519
(`ZZ9K_CRYPTO_KX_X25519`, with a 32-byte scalar and a 32-byte peer point) and
P-256 ECDH (`ZZ9K_CRYPTO_KX_P256`, with a 65-byte uncompressed peer point
`0x04 || X || Y`):

```c
ZZ9KCryptoKxDesc desc;
ZZ9KCryptoResult result;

if (zz9k_crypto_build_x25519_desc(&desc, scalar.handle, 0,
                                  peer_point.handle, 0,
                                  shared.handle, 0)) {
  ZZ9KCryptoKeyExchange(&desc, &result);
}
```

`zz9k_crypto_build_p256_desc()` builds a P-256 ECDH descriptor with the same
arguments. `zz9k_crypto_build_p256_keygen_desc()` builds a P-256 key
generation descriptor: it takes the 32-byte private scalar and an output
buffer, needs no peer point, and sets `ZZ9K_CRYPTO_KX_FLAG_KEYGEN`. The call
then writes the 65-byte uncompressed public point. Gate key generation on
`ZZ9K_SERVICE_FLAG_CRYPTO_P256_KEYGEN`; firmware without it rejects a nonzero
flags word.

`ZZ9KCryptoVerify()` checks a signature over a SHA-256 digest, either
ECDSA-P256 (`ZZ9K_CRYPTO_VERIFY_ECDSA_P256_SHA256`) or RSA-PKCS1-2048
(`ZZ9K_CRYPTO_VERIFY_RSA_PKCS1_2048_SHA256`). The return value is the SDK
status; the verification result goes to the `int` out-parameter, which is set
nonzero only when the signature is valid:

```c
ZZ9KCryptoVerifyDesc desc;
int valid = 0;

if (zz9k_crypto_build_verify_desc(&desc, ZZ9K_CRYPTO_VERIFY_ECDSA_P256_SHA256,
                                  digest.handle, 0, digest_length,
                                  sig.handle, 0, sig_length,
                                  key.handle, 0, key_length)) {
  ZZ9KCryptoVerify(&desc, &valid);
}
```

Like the other crypto jobs, these are primitives. Callers must check
`ZZ9K_CAP_CRYPTO` and the service first, and gate each operation on its
crypto service flag: `ZZ9K_SERVICE_FLAG_CRYPTO_X25519` or
`ZZ9K_SERVICE_FLAG_CRYPTO_P256` for key exchange, and
`ZZ9K_SERVICE_FLAG_CRYPTO_ECDSA_P256` or `ZZ9K_SERVICE_FLAG_CRYPTO_RSA_2048`
for verify. Library callers should require
`ZZ9K_LIBRARY_MIN_REVISION_CRYPTO_KX` for key exchange and
`ZZ9K_LIBRARY_MIN_REVISION_CRYPTO_VERIFY` for verify.

## Crypto Modular Exponentiation

`ZZ9KCryptoModPow()` computes `dst = base^exp mod modulus` on the card in
constant time, for a modulus of up to 4096 bits
(`ZZ9K_CRYPTO_MODPOW_MAX_BYTES`, 512). The call is at `-390`
(`ZZ9K_LVO_CRYPTO_MODPOW`), takes its descriptor in a0 and the result in a1,
and returns a `ZZ9K_STATUS_*` code.

```c
ZZ9KCryptoModPowDesc desc;
ZZ9KCryptoResult result;

/* 3072-bit modulus, 1024-bit exponent. */
if (zz9k_crypto_build_modpow_desc(&desc, base.handle, 0,
                                  exp.handle, 0, 128,
                                  mod.handle, 0, 384,
                                  out.handle, 0)) {
  status = ZZ9KCryptoModPow(&desc, &result);
}
```

The value rules, the `BUSY` answer when core 1 cannot take the call, and the
timings measured on a card are in
[the crypto guide](zz9k-crypto-acceleration.md#modular-exponentiation).

Gate on `ZZ9K_CAP_CRYPTO`, on `ZZ9K_SERVICE_FLAG_CRYPTO_MODPOW` in the crypto
service flags, and on `ZZ9K_LIBRARY_MIN_REVISION_CRYPTO_MODPOW` (45) for the
library vector. `zz9k_crypto_modpow()` is the host transport equivalent.

## Async Calls

AmigaOS programs should use message-port completion. Include
`zz9k/event_wait.h` for the small header-only timer helper that the packaged
example uses:

```c
#include "zz9k/event_wait.h"

ZZ9KEventTimer timer;
struct MsgPort *port = CreateMsgPort();
ZZ9KAsyncRequest async;
ZZ9KRequest request;
ULONG signals;
int status;

/* Fill request. */
ZZ9KCallAsyncMsg(&async, &request, port);

zz9k_event_timer_open(&timer);
status = zz9k_event_wait_msg(&timer, port, &async, 2,
                             SIGBREAKF_CTRL_C, &signals);
if (status == ZZ9K_STATUS_OK) {
  /* async.reply is valid here */
}
zz9k_event_timer_close(&timer);
```

Open the timer in the task that waits on it. Reuse it for successive waits,
one at a time. Each wait that arms the timer clears its private signal first,
so an earlier abort cannot shorten the new timeout. Rebuild clients that
use `zz9k/event_wait.h` to pick up this change. Replacing `zz9k.library`
alone does not update the inline helpers.

A timeout or a break signal ends the wait, not the queued requests. Before
deleting the reply port or reusing the request storage, cancel any outstanding
requests with `ZZ9KCancelAsync()` and drain the port. A request that finished
before cancellation may already have its normal reply on the port.

`ZZ9KCallAsyncBatchMsg()` queues several requests to the same port. Use it
for datatypes, archive workers, crypto batches, and scaler or decode pipelines
that keep several jobs in flight. `zz9k_event_wait_async_port()` waits for one
or more async replies that the dispatcher posts to a dedicated SDK reply port,
and `zz9k_event_drain_async_port()` collects replies that were already queued
before the caller reached the wait:

```c
ZZ9KAsyncRequest *completed[8];
uint32_t drained;
ULONG signals;

status = zz9k_event_wait_async_port(&timer, port, 2,
                                    SIGBREAKF_CTRL_C,
                                    completed, 8, &drained, &signals);
if (status == ZZ9K_STATUS_OK) {
  /* completed[0..drained-1] point at finished ZZ9KAsyncRequest objects. */
}
```

A program with several SDK reply ports can use the plural helpers instead of
building an Exec wait mask by hand. `zz9k_event_wait_async_ports()` waits on
every port given plus the timeout and cancel signals, and
`zz9k_event_drain_async_ports()` collects replies already posted to the same
ports:

```c
struct MsgPort *ports[2];
ZZ9KAsyncRequest *completed[8];
uint32_t drained;
ULONG signals;

status = zz9k_event_wait_async_ports(&timer, ports, 2, 2,
                                     SIGBREAKF_CTRL_C,
                                     completed, 8, &drained, &signals);
```

### Async submission and wait helpers

| Function | Contract |
| --- | --- |
| `ZZ9KCallAsync(async, request, callback, user_data)` | Queues one request with an optional callback. The callback runs in the dispatcher process, so it must not call `zz9k.library` again. |
| `ZZ9KCallAsyncBatch(asyncs, requests, count, callback, user_data, queued)` | Queues a batch and reports the accepted count through `queued`. |
| `ZZ9KWaitAsync()` | Waits for one queued request while unrelated completions can still be dispatched. |
| `ZZ9KWaitAsyncBatch()` | Waits for every entry of an async array or until the poll budget runs out. Unfinished requests stay queued. |
| `ZZ9KCancelAsync()` | See [Async Cancellation](#async-cancellation). |
| `ZZ9KPoll(max_completions, completed)` | Drains up to `max_completions` completions from the ring and reports how many it handled. |
| `zz9k_event_wait_signal(timer, signal_mask, timeout_secs, cancel_mask, signals_out)` | Waits for a callback-style task signal. It returns `ZZ9K_STATUS_OK`, `ZZ9K_STATUS_CANCELLED`, `ZZ9K_STATUS_TIMEOUT`, `ZZ9K_STATUS_BAD_REQUEST` for bad arguments, or `ZZ9K_STATUS_INTERNAL_ERROR` for an unexpected wakeup. |

The library revision each call needs is in [Library calls](#library-calls).

## Selecting a card

`OpenLibrary("zz9k.library", 2)` still selects the default for existing SDK
calls: the first ZZ9000 Zorro III entry, or the first Zorro II entry if
there is no Zorro III entry. For a different card, get its AutoConfig address
with `zz9k-info --boards` or `zz9k_visit_boards()`. The address is valid for
this boot. Check the public library's `lib_Revision` against
`ZZ9K_LIBRARY_MIN_REVISION_BOARD_CONTEXT` before calling either new vector.

Use `ZZ9KOpenBoardAtBase(public_base, address, &card)` to open that specific
mailbox. The call clears `card` on failure and does not fall back to another
board. `ZZ9K_STATUS_NOT_FOUND` means there is no matching AutoConfig entry;
`ZZ9K_STATUS_UNSUPPORTED` means its aperture or SDK transport cannot be
used. On success, use `card` as the base for SDK calls, for example
`ZZ9KCallAtBase`, `ZZ9KCallAsyncAtBase`, `ZZ9KPollAtBase`,
`ZZ9KCancelAsyncAtBase` and `ZZ9KAllocSharedAtBase`. The calling task must
keep its `OpenLibrary()` reference to the public base while it has any
board references. Close each reference with
`ZZ9KCloseBoardAtBase(public_base, card)` before calling `CloseLibrary()`.
`ZZ9KCloseBoard()` returns `ZZ9K_STATUS_NOT_FOUND` if the task has no
matching open. If a close fails, for example with `ZZ9K_STATUS_NO_MEMORY`
when no signal is available, the reference stays open so the task can
retry the close. Do not pass an explicit card base to Exec's
`CloseLibrary()`.

Selecting the default reuses the public base, and repeated opens of a card
share one mailbox transport. Requests, callbacks, allocated handles, and
mapped pointers belong to that board. Request IDs and shared allocation
handles can have the same numeric value on two cards. Closing the last
reference to a nondefault card stops its dispatcher and detaches its
mailbox without stopping another card's dispatcher. If a task exits
without closing its board references, the library reclaims those
references independently of any Exec library opens. The firmware and
ring format do not change.

## Library compatibility history

Use the named minimum-revision constant whenever a program needs a call or a behaviour added after the oldest library revision it supports. [Library calls](#library-calls) lists the constant of every call. Firmware support is separate: also check the capability and service flag.

This table lists the revisions that changed behaviour, and the constants that guard something other than a new call.

| Revision | Minimum-revision constant | Change |
| ---: | --- | --- |
| 12 | `ZZ9K_LIBRARY_MIN_REVISION_DIAG_SURFACES` | `ZZ9KDiagInfo` gains `surfaces_used` and `allocator_invalid_slots` |
| 16 | `ZZ9K_LIBRARY_MIN_REVISION_IRQ_WAIT` | Waits use the completion interrupt |
| 17 | `ZZ9K_LIBRARY_MIN_REVISION_EVENT_DISPATCHER` | The dispatcher delivers callbacks and message-port completions |
| 20 | None | INT6 stays the default interrupt. `ENV:ZZ9K_INT2`, when present, selects INT2 before the library installs its interrupt server. Without it, firmware ABI 2.3 or later can select INT2 with `int2 = on` in `ZZ9000.CFG`. |
| 26 | `ZZ9K_LIBRARY_MIN_REVISION_ALLOC_FLAGS` | `ZZ9KAllocShared()` honours `ZZ9K_ALLOC_HOST_WINDOW` and `ZZ9K_ALLOC_CARD_ONLY` |
| 27 | `ZZ9K_LIBRARY_MIN_REVISION_AUDIO_STREAM_DRAIN` | Request validation accepts `ZZ9K_AUDIO_STREAM_FEED_DRAIN` |
| 29 | None | Stricter checks of direct-ring lease grants |
| 36 | `ZZ9K_LIBRARY_MIN_REVISION_STATIC_PROXY` | Synchronous completion waits poll for up to 250 microseconds before the event or DOS-tick wait. A synchronous call also routes completions that are not its own to the resident pending-request registry; the static host client requires this revision. |
| 37 | `ZZ9K_LIBRARY_MIN_REVISION_SYNC_CONCURRENT` | A synchronous caller holds the transport lock only to submit, drain, route or cancel. Its pending record has an owner signal, so another task that drains its completion wakes it. |
| 38 | `ZZ9K_LIBRARY_MIN_REVISION_CLIENT_RECLAIM` | Per-opener client ids and `ZZ9K_OP_CLIENT_RELEASE`. The final `CloseLibrary()` resends the release while the firmware answers `BUSY`, then the firmware frees that opener's SDK resources once its work has finished. |
| 40 | None | The service task releases the opener record and client id of a task that ended without `CloseLibrary()` |
| 43 | `ZZ9K_LIBRARY_MIN_REVISION_VOICE_LOW_LATENCY` | `ZZ9KVoiceOpen()` accepts `ZZ9K_VOICE_OPEN_FLAG_LOW_LATENCY`; no new calls. See [the voice engine guide](zz9k-voice.md) |
| 44 | `ZZ9K_LIBRARY_MIN_REVISION_VOICE_CLIENT_ID` | Every request an opener's task makes carries its client id, including the Voice API calls and their buffer allocations; before, only `ZZ9KCall()` and `ZZ9KCallAsync()` did. A voice session is owned by its opener, and the opener's release closes it. No new calls. See [the voice engine guide](zz9k-voice.md) |
| 46 | None | No call changes. The library's interrupt server returns through an entry frame that sets the Z flag from its result, as Exec's server chain expects. |
| 47 | `ZZ9K_LIBRARY_MIN_REVISION_BOARD_CONTEXT` | Explicit card contexts keep their mailboxes, IRQ handling, and client leases separate. |

## Async Cancellation

`ZZ9KCancelAsync()` (revision 2) removes a queued request from the local
pending list, completes it locally with `ZZ9K_STATUS_CANCELLED`, and posts its
normal callback or message-port completion. If the firmware later returns the
cancelled request, `ZZ9KPoll()` drains that stale completion without
reporting an internal error.

Programs that need cancellation should check:

```c
if (ZZ9KBase->lib_Revision < ZZ9K_LIBRARY_MIN_REVISION_CANCEL_ASYNC) {
  /* fallback or refuse to run */
}
```

## Register Clobbers

The inline caller header treats `d1`, `a0` and `a1` as scratch registers
across every LVO call. Do not rely on local variables staying in those
registers after a `ZZ9K*()` call. `amiga/include/proto/zz9k.h` already
handles this.

## Example

`examples/amiga-library/zz9k-library-demo.c` is a complete synchronous and
message-port async example.
