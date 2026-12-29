# Zorro II service support

On Zorro II the 68k reaches the card's memory only through the aperture. The
current generation-2 layout gives the 2 MiB and 4 MiB apertures a 16 KiB
CPU-visible host window. `zz9k-archive`, the accelerated AmiSSL provider and
the voice engine fit in it. Several other clients ask for larger buffers and
cannot run their accelerated path on these layouts.

Keep the FPGA bitstream, firmware, RTG driver and SDK from one release. The
FPGA reports the aperture layout and its generation. The RTG driver checks
that layout against the AutoConfig aperture and acknowledges it. Only then
does the firmware publish the generation-2 host window and mailbox. An invalid
or unacknowledged layout leaves both unavailable.

## Layout profiles

| Aperture | Generation-2 host window | PIP source pool | Firmware layout |
| --- | ---: | ---: | --- |
| 2 MiB | 16 KiB | none | Audio direct-ring reservation and host window |
| 4 MiB | 16 KiB | 224 KiB | Audio direct-ring reservation, host window and PIP source pool |
| 8 MiB | 80 KiB | 256 KiB | Audio direct-ring reservation, host window and PIP source pool |

All CPU-visible SDK allocations share the host window. Close idle clients
before you retry an allocation. `zz9k-info` reports the aperture state, raw
layout, host-window total and free space, largest free block, allocation count
and invalid-slot count.

Generation 2 takes 48 KiB from the top of each profile's former host window
(64 KiB on 2 MiB and 4 MiB, 128 KiB on 8 MiB) for one Zorro II audio
direct-ring grant. Clients get the grant geometry from
`SDK_OP_AUDIO_RING_ACQUIRE`. The shared allocator cannot use the reservation.

## Client matrix

| Client or operation | 2 MiB | 4 MiB | Behaviour |
| --- | --- | --- | --- |
| `mpega.library` | No | No | Its compact PCM ring is 32 KiB, followed by 16 KiB feed staging, and neither layout has a 32 KiB host window. When the compact allocation fails, `MPEGA_open` passes the stream to `LIBS:mpega-software.library` if that file exists, and returns `NULL` otherwise. |
| ZZPlay with AHI | No | No | The compact AHI path allocates a 32 KiB PCM ring and a 16 KiB staging buffer. |
| ZZPlay card-local streaming | Limited | Limited | The card-local pass keeps PCM and compressed rings in card memory and uses up to 16 KiB of host-window staging. It needs an otherwise free host window. |
| Accelerated `amissl.library` | Yes | Yes | The provider advertises hardware algorithms only after it has allocated its 192-byte host-window buffer. Each AmiSSL task keeps that buffer for key exchange and ECDSA P-256 verification. AEAD records and RSA verification allocate a buffer of their own and free it before they return. Once advertised, X25519 runs on the card or fails. P-256 and AEAD operations can use the default provider after an offload miss. RSA PKCS#1 v1.5/SHA-256 verification uses the default provider unless `ENV:ZZ9K_RSA_VERIFY_OFFLOAD` is set; set it only to test the board path. |
| `zz9k-view` direct JPEG, PNG and WebP decoding | No | No | The direct decoders need a 32 KiB host-window buffer. The viewer tries installed picture DataTypes instead. |
| `zz9k-picture.datatype` | Limited | Limited | Input staging is capped at 24 KiB and output tiles at 32 KiB. The accelerated path runs only when its input and tile allocations fit the free host window. |
| `zz9k-archive` streamed decode, test and extract | Yes | Yes | Decode and extract share a CPU-visible budget of `min(48 KiB, host window)`, split between input and output. Verify-only output can stay in card memory. On the 16 KiB window the tool therefore starts with 8 KiB chunks. A failed pair allocation retries at half size, down to 4 KiB. |
| ZZ9000AX voice engine (`ZZ9KVoice*`, [zz9k-voice.md](zz9k-voice.md)) | Yes | Yes | A session needs three host-window buffers: a command ring (2 KiB by default), a 64-byte status block and an upload staging buffer (4 KiB by default). The defaults take 6,208 bytes of the 16 KiB window, plus alignment. The open answers `ZZ9K_STATUS_NO_MEMORY` when the window cannot supply them. The sample bank, up to 32 MiB, is card memory. The firmware refuses an open whose buffers are not host-window buffers. It advertises `ZZ9K_SERVICE_FLAG_AUDIO_VOICE` and `ZZ9K_SERVICE_FLAG_AUDIO_VOICE_STEREO` on Zorro II as on Zorro III. On two 4 MiB Zorro II machines the engine ran through `zz9k-voiceplay` (clicks, a four-voice module, eight voices). The AHI hardware-mixing modes have not been run on a Zorro II machine. The results are in the voice guide. |
| Media session shared-buffer output ([zz9k-media-output.md](zz9k-media-output.md)) | Limited | Limited | The picture slots must be a host-window buffer, so one picture has to fit the 16 KiB window (160x100 in 5 planes is 10,000 bytes). Not run on a Zorro II machine. |
| Media session subpicture layer ([zz9k-media-subpicture.md](zz9k-media-subpicture.md)) | Yes | Yes | The host writes each unit through a host-window buffer, so a unit larger than the free window crosses it in fragments: a 40 KiB unit through the 16 KiB window goes out at offsets 0, 16384 and 32768. The card copies each fragment during the call, so one buffer serves them all. `zz9k-subpic` uses one such buffer for fragments, palettes and compressed input. It allocates the buffer after the shared-buffer pictures, halves it until it fits, and keeps input the card has not taken in its own memory. On the 16 KiB window a shared-buffer run needs a small `-s` (for example `-s 64x48`); an overlay run (`-O -S fragments -W 16384`) uses the full 16 KiB. The layer's own memory is card memory. Host tests cover fragments of 16 KiB and the tool's loop on a 16 KiB mock heap. Not run on a Zorro II machine. |
| ZZPlay MPEG Program Stream and Transport Stream video/PIP | No | No | ZZPlay accepts video on Zorro II only with an acknowledged generation-1 PIP layout. On that legacy 4 MiB layout, the 224 KiB pool fits a 352x288 YUY2 frame (202,752 bytes) and rejects 640x360 (460,800 bytes). |
| `zz9k-palette` and `ZZ9KQueryPalette()` | No | No | Not available on Zorro II. The firmware shadows the CLUT only from the Zorro III upload path, so it does not advertise `ZZ9K_SERVICE_FLAG_SURFACE_PALETTE_QUERY` there and `ZZ9K_OP_QUERY_PALETTE` returns `ZZ9K_STATUS_UNSUPPORTED`. |
| One-shot PNG decode (`ZZ9KDecodePng()`) | Limited | Limited | The complete PNG file has to sit in one shared buffer the Amiga can write. On Zorro II that is a host-window buffer, so a file larger than the free window cannot be decoded in one shot. Image sessions feed the file in chunks and have no such limit; `zz9k-png` and `zz9k-picture.datatype` use them. |

## External integrations

These facts belong to the RTG and audio integrations, which live outside this
source tree:

| Integration | 2 MiB | 4 MiB | Constraint |
| --- | --- | --- | --- |
| `mhizz9000.library` | Yes | Yes | Uses the host window for feed staging and needs ZZ9000AX hardware. |
| ZZPlay MP3 with MHI | Yes | Yes | The external MHI path owns the audio separately from AHI. |
| General P96 offscreen bitmaps | No | No | The fixed PIP pool holds one bounded source allocation; general offscreen allocation stays disabled. |
| Zorro III Fast RAM or a Z3-sized shared heap | No | No | The Zorro II aperture provides neither. |

## Checking a board

1. Run `zz9k-info` after the matched stack has started.
2. Check that the aperture state is `active` and that the reported layout
   generation, aperture size, host window and PIP pool match the board.
3. Run one host-window client at a time first. Use the memory counters in
   `zz9k-info` when you combine clients.

Generation 1 used a 64 KiB host window on the 2 MiB and 4 MiB layouts.
Legacy 4 MiB stacks without a layout descriptor keep that fixed window.
Legacy 2 MiB stacks and unknown aperture sizes do not use it. Generation 2 is
the current layout and needs the acknowledgement described above.

## Diagnostic scope

`zz9k-smoke`, `zz9k-inflate`, `zz9k-mp3`, `zz9k-hash`, `zz9k-chacha`,
`zz9k-aead` and `zz9k-cryptobench` allocate their accelerated buffers from
the default shared heap. That heap is not CPU-visible on Zorro II, so these
tools do not qualify the Zorro II clients. `zz9k-jpeg <file>` also writes its
output tiles to the default heap.

To qualify the generation-2 Zorro II paths, use the accelerated AmiSSL provider
for TLS and `zz9k-archive` for archives. Test MHI and RTG integration against
their own components.

## Hardware results

On a 4 MiB Zorro II A2000TX, ZZPlay MP3 with MHI played normally, and AmigaAMP
worked after its MHI settings were reset. AHI and MHI cannot own the ZZ9000AX
at the same time.

The rest of the hardware matrix has not been run. It still needs 4 MiB PIP
allocation and close cycles, interleaved overlay and RTG operations, a warm
reset, and the image, DataType, archive, AmiSSL and audio host-window clients
run alone and under contention while `zz9k-info` reports the memory counters.
