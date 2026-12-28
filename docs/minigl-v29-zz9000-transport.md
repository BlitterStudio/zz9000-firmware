<!--
SPDX-FileCopyrightText: 2026 Dimitris Panokostas <midwan@gmail.com>
SPDX-License-Identifier: GPL-3.0-or-later
-->

# ZZ9000 MiniGL transport (wire protocol v9)

## 1. Architecture

### 1.1 Scope

The 68k `minigl.library` selects an Amiberry trap transport or the ZZ9000
transport. The ZZ9000 service speaks wire protocol version 9
(`MW_VERSION = 9`), using OpenGL tokens and packed draws. Its parser,
renderers and transport run in `MINIGL.ZZM`; the firmware supplies the
module host and resource services. See [minigl-module.md](minigl-module.md)
for module admission, memory ownership and reset.

### 1.2 System architecture

```
+-------------------------------------------------------------------------+
| AmigaOS 68k Application (e.g. GLQuake v29)                             |
+-------------------------------------------------------------------------+
                                    |
                                    v
+-------------------------------------------------------------------------+
| minigl.library (Standard GL Tokens)                                   |
| - Query mirror & state cache                                            |
| - Packed vertex encoder (MW_DRAW_PACKED: 24-32 bytes/vertex)            |
| - Transport Abstraction VTable                                          |
+-------------------------------------------------------------------------+
         |                                                 |
         | (Precedence 1: UAE Trap 120)                    | (Precedence 2: ConfigDev)
         v                                                 v
+---------------------------+             +-------------------------------+
| Amiberry Trap Transport   |             | ZZ9000 Hardware Transport     |
| (uae.resource, host GPU)  |             | - Card-side double-buffer ring|
|                           |             | - 68k CacheClearE maintenance |
|                           |             | - MNTZorro doorbell (no ARM)  |
+---------------------------+             +-------------------------------+
                                                           |
====================== Zorro III Bus ======================|===============
                                                           v
                                          +-------------------------------+
                                          | FPGA / MNTZorro Logic         |
                                          | - DTACK after DDR writes done |
                                          | - Direct register aperture    |
                                          +-------------------------------+
                                                           |
                                                           v
                                          +-------------------------------+
                                          | ARM Core 0: Housekeeping/Zorro|
                                          | - ConfigDev registers         |
                                          | - Passes doorbell to Core 1   |
                                          +-------------------------------+
                                                           |
                                                           v
                                          +-------------------------------+
                                          | ARM Core 1: MiniGL Service    |
                                          | - Wire-v9 packet parser       |
                                          | - Lighting, clipping, setup   |
                                          | - Direct P96 VRAM blit        |
                                          +-------------------------------+
                                             /                         \
                                            v                           v
                             +------------------------+  +-----------------------+
                             | PL: RasterIX 3D Engine |  | ARM Software Raster   |
                             | (RGB565 / Z16, TMU0)   |  | (Fallback / Reference)|
                             +------------------------+  +-----------------------+
```

## 2. Discovery and precedence

### 2.1 Precedence rule

When `minigl.library` initializes (`MGLInit()` or library open), it selects
the backend in this fixed order:

1. Amiberry trap 120. The library calls `OpenResource("uae.resource")`. If
   the resource is present and its `rom_base` is non-NULL, it calls trap
   selector 120 with opcode 0 (`BRIDGE_QUERY`). If that call returns
   `MW_VERSION` (9), the library binds the Amiberry transport and stops
   probing. Amiberry is probed first because an emulated Amiga can have an
   emulated ZZ9000 RTG board without the card's ARM Cortex-A9 cores or
   firmware; probing the ZZ9000 first would find the board and then hang or
   fail when it signals the missing ARM. Trap 120 also connects directly to
   host OpenGL/Vulkan.
2. ZZ9000 hardware transport. The library probes for a ZZ9000 card only when
   trap 120 is absent, not configured (`native_code=false`), or returns 0 or
   another version.

### 2.2 ZZ9000 board probing

The module transport probes only Zorro III with `expansion.library`:

```c
struct ConfigDev *cd = FindConfigDev(NULL, 0x6d6e, 4);
```

Manufacturer `0x6d6e` and product 4 identify the Z3 ZZ9000.
`cd->cd_BoardAddr` is the board base and `cd->cd_BoardSize` is its aperture.
Zorro II is not a fallback for this transport.

### 2.3 Discovery sequence

Probe the SDK registers before acquiring the module:

1. SDK magic: the 16-bit register at board offset `0x0100`
   (`ZZ9K_REG_SDK_MAGIC`) must read `0x5a39` (`ZZ9K_REG_SDK_MAGIC_VALUE`).
2. SDK ABI version: at board offset `0x0102` (`ZZ9K_REG_SDK_VERSION`) the
   major version (high byte) must be at least 2.
3. SDK mailbox location: the 16-bit register pair at board offsets
   `0x0104`/`0x0106` (`REG_ZZ_SDK_MAILBOX_HI/LO`) holds the 32-bit ARM
   address of the SDK mailbox reservation. Its board offset is
   `arm − 0x001F0000`. A zero or out-of-aperture value means the firmware
   has no mailbox (Zorro II, or a generation-2 aperture that has not been
   acknowledged). The MiniGL service is then unavailable and the transport
   fails its probe.
4. Send `MINIGL_MODULE_ACQUIRE` through the SDK mailbox (the library calls
   `zz9k.library` for this) and wait for its completion before requiring a
   MiniGL descriptor. See the
   [module acquire contract](minigl-module.md#transport-memory).
5. Transport allocation descriptor: at mailbox board offset + `0x8000` the
   firmware publishes a versioned big-endian descriptor (magic `'MGTD'`,
   `descriptor_version` 1). It holds the transport window address and size,
   `address_adjust`, the control, status, slot and reply offsets and
   capacities, the required alignment, the cache rules, the BLIT/CAPTURE
   VRAM limit and an allocation generation. The library must reject an
   absent, invalid or newer-version descriptor and fall back. It must never
   compute addresses from a fixed base. The live control block may narrow
   the descriptor geometry (a constrained session) but never widen it.
6. MiniGL wire-v9 capability bits: the firmware advertises wire-v9 support
   and optional transport extensions in `ZZ9KMiniGLStatus.capabilities`:
   - `#define ZZ9K_CAP_MINIGL_WIRE_V9 (1U << 18)`
   - `#define ZZ9K_CAP_MINIGL_LATEST_READBACK_ROWS (1U << 19)`
     makes Op 3 use `op_arg1 = first_row`, `op_arg2 = row_count` and return
     top-row-first RGBA8 rows through the bounded reply window. Without
     bit 19 the library uses the compatible `MW_READ_PIXELS` path.
   - `#define ZZ9K_CAP_MINIGL_ASYNC_PRESENT (1U << 20)` permits the additive
     `MW_PRESENT_SPAN` packet command. A library MUST emit it only when it
     observes this bit; otherwise it uses the synchronous Op 6 path. An old
     library ignores the bit and keeps using Op 6, and a new library paired
     with old firmware sees no bit and does the same.
   - Bit 21 (`MW_CAP_DRAW_PACKED_INDEXED`) enables indexed packed draws.
   - Bit 22 (`MW_CAP_DRAW_CACHE_INDEXED`) enables the indexed geometry cache
     below. A 68k library must observe both bits to emit cache commands.
   - Bit 24 (`MW_CAP_DRAW_RESIDENT_INDEXED`) enables resident vertices with
     fresh indices. A 68k library must observe bits 21 and 24 together.
   - Bit 25 (`MW_CAP_DRAW_RESIDENT_BOTH`) enables independent resident
     U16 indices. The library must observe bits 21, 24 and 25 together.
   - Bit 26 (`MW_CAP_DRAW_RESIDENT_NORMALS`) enables the two normal-bearing
     layouts below. The library must observe bits 21 and 24 as well,
     and bit 25 when using opcode 55. The wire version stays at 9.
   - Bit 27 (`MW_CAP_SLOT_HANDLES`) allows each queued packet to name its
     own context and physical slot. This bit belongs to MiniGL status,
     not the global SDK capabilities. See sections 4.2 and 6.3.
   - Bit 28 (`MW_CAP_PRESENT_SYNC`) allows `MW_PRESENT_SPAN_SYNC` in
     `MW_PRESENT_SPAN`, see [Vertical sync](#vertical-sync).
   - Bit 29 (`MW_CAP_DRAW_RESIDENT_COLORS`) enables the layout with a float
     colour per vertex below. The library must observe bits 21, 24 and 25
     as well.
   - Bit 30 (`MW_CAP_LIVENESS`): the card advances the liveness value and
     claims Op 6 as [section 8.4](#84-busy-or-stopped) says.
   - Bit 31 (`MW_CAP_PRESENT_DEFER`) allows `MW_PRESENT_SPAN_DEFER` in
     `MW_PRESENT_SPAN`, see [Deferred present](#deferred-present). The card
     publishes it only with RasterIX.
7. Transport handshake (`BRIDGE_QUERY`): the library reads the MiniGL
   control block at the descriptor's address. `magic` must equal
   `0x4D474C39UL` (ASCII `'MGL9'`) and `wire_version` must equal 9
   (`MW_VERSION`). If `wire_version` is not 9, initialization fails with
   `GL_FALSE`.

### 2.4 Module availability

MiniGL loads on demand from `ZZ9K/MINIGL.ZZM`. Installing the file alone does
not publish a usable transport. A successful acquire loads the module,
binds its host window and publishes `MGTD`. Missing, incompatible or failed
modules leave the transport unavailable. The client releases its module
lease after forgetting the window pointers, not at each context close; see
[minigl-module.md](minigl-module.md#transport-memory).

## 3. Shared memory (Zorro III)

### 3.1 Address mapping

Card DDR appears on the Zorro bus at a fixed offset:

- ARM DDR framebuffer base: `0x00200000` (`FRAMEBUFFER_ADDRESS`)
- Board aperture offset: `0x00010000` (`MNT_FB_BASE`, 64 KiB register headroom)
- Address adjustment: `ADDR_ADJ = (0x00200000 - 0x00010000) = 0x001F0000`
- `Board_Offset = ARM_Address - 0x001F0000`
- `ARM_Address = Board_Offset + 0x001F0000`

### 3.2 Transport window layout

The module obtains one dynamic, 4 KiB-aligned host-window allocation of
0x91000 bytes. The [host-window service](minigl-module.md#transport-memory)
owns its placement and lifetime. The transport descriptor publishes the
window address; clients use its offsets and capacities rather than a fixed
base. Offsets inside a full Z3 window:

| Region | Window offset | Size | Ownership | Purpose |
|---|---|---|---|---|
| Control block | `0x0000` | 128 B | FW (0..63) / Host (64..127) | Ring cursors, fences, sequence numbers |
| Status block | `0x0080` | 128 B | FW (0..63) / Host (64..127) | Heartbeat, caps, error state, telemetry |
| Packet slot 0 | `0x1000` | 256 KiB | Host producer, FW consumer | Wire-v9 command packet submission buffer 0 |
| Packet slot 1 | `0x41000` | 256 KiB | Host producer, FW consumer | Wire-v9 command packet submission buffer 1 |
| Reply buffer | `0x81000` | 64 KiB | FW producer, Host consumer | Staging buffer for bounded REQUEST / READ_PIXELS |

Render targets, depth buffers, textures and draw scratch use context-owned
card-pool allocations, separate from the transport window. CPU texture
backing starts at 16 MiB when needed, grows in 16 MiB steps and is capped at
128 MiB. The RasterIX texture pool has the same initial size, growth step
and maximum (`minigl_pool.h`). Closing a context releases its owned memory;
failed hardware teardown can quarantine memory until recovery.

### 3.3 Zorro II: service unavailable

The module host-window service refuses Zorro II. The 68k module transport
probes Z3 only, so no Z2 window or descriptor is negotiated.

### 3.4 Ownership blocks and alignment

Every multi-byte field in the control and status blocks is a big-endian wire
value, like the transport descriptor and the wire packet framing. The
little-endian ARM firmware writes them with byte-order-explicit stores; the
68k library reads and writes them natively.

The 68k (16-byte cache lines on 68040/060; 64 bytes for bursting) and the ARM
Cortex-A9 (32-byte L1 and L2 lines) could otherwise share a cache line and
overwrite each other's fields. Each shared control structure is therefore
divided into two 64-byte blocks:

- Firmware block (bytes 0..63): written only by the ARM; read-only to the 68k.
- Host block (bytes 64..127): written only by the 68k; read-only to the ARM.

Flushing a dirty line on one side never overwrites progress fields of the
other.

```c
/* Control Block: Exactly 128 bytes, 64-byte ownership partition */
typedef struct ZZ9KMiniGLControlBlock {
    /* Bytes 0..63: Firmware Ownership (Firmware writes, host reads) */
    uint32_t magic;              /* 0x4D474C39 ('MGL9') */
    uint16_t transport_version;  /* Transport revision (1) */
    uint16_t wire_version;       /* Wire protocol version (9) */
    uint32_t consumer_seq;       /* Released packets: slot free, status valid */
    uint32_t completion_fence;   /* Packets whose work is done */
    uint32_t slot_capacity;      /* Maximum packet size from descriptor */
    uint32_t slot_count;         /* Number of packet slots from descriptor */
    uint32_t firmware_heartbeat; /* Incremented by Core 1 service loop */
    uint32_t op_status;          /* Return status for synchronous ops */
    uint32_t op_reply_bytes;     /* Actual reply bytes written */
    uint32_t op_done_seq;        /* Echoed op_seq indicating completion */
    uint32_t op_reply_handle;    /* Context handle returned by CREATE */
    uint32_t work_progress;      /* Liveness value (section 8.4) */
    uint32_t slot_status[2];    /* Bit 27: result for each logical entry */
    uint32_t op_claim;          /* Bit 30: op_seq of the running Op 6, */
    uint32_t op_claim_check;    /* with ~op_seq; zero between ops */

    /* Bytes 64..127: Host 68k Ownership (Host writes, firmware reads only) */
    uint32_t producer_seq;       /* Submitted packet sequence */
    uint32_t active_slot;        /* Last physical slot, bit 31 selects mapped entries */
    uint32_t host_generation;    /* Current host session generation */
    uint32_t op_code;            /* 0=none/submit, 1=create, 3=latest rows, 4=destroy, 5=request, 6=request with card span */
    uint32_t op_handle;          /* Context handle */
    uint32_t op_arg1;            /* Width / request bytes / Op 3 first row */
    uint32_t op_arg2;            /* Height / card offset / Op 3 row count */
    uint32_t op_arg3;            /* Reply capacity / span total */
    uint32_t op_seq;             /* Sequence counter incremented on each synchronous op */
    uint32_t slot_handle[2];    /* Bit 27: context per logical entry */
    uint32_t slot_index[2];     /* Bit 27: physical slot per logical entry */
    uint32_t op_withdraw;       /* Bit 30: op_seq of a withdrawn Op 6, */
    uint32_t op_withdraw_check; /* and its complement */
    uint8_t  host_reserved[4];
} __attribute__((packed, aligned(64))) ZZ9KMiniGLControlBlock;
```

#### Synchronous operation handshake

1. The host sets `op_code`, `op_handle` and `op_arg1..3`, and increments
   `op_seq`, in the host block (bytes 64..127).
2. The host flushes bytes 64..127 (`CacheClearE`) and pulses the doorbell
   register.
3. The firmware sees `op_seq != op_done_seq`, runs the operation, and
   publishes the results (`op_status`, `op_reply_bytes`, `op_reply_handle`,
   and `op_done_seq = op_seq`) only in the firmware block (bytes 0..63).
   It reads `op_seq` before `producer_seq` in each poll, so every packet the
   host published before the operation runs first.
4. The host polls until `op_done_seq == op_seq`, invalidating only the
   64-byte firmware block on each retry.
5. During operation the firmware writes only its own block. Initial binding
   zeroes both halves before publishing the window.

```c
/* Status Block: Exactly 128 bytes, 64-byte ownership partition */
typedef struct ZZ9KMiniGLStatus {
    /* Bytes 0..63: Firmware Ownership */
    uint32_t generation;                  /* Session generation counter */
    uint32_t error;                       /* Last rejected ring packet's bridge status */
    uint32_t error_sequence_hi;           /* Reserved, zero */
    uint32_t error_sequence_lo;           /* Ring rejection counter (bit 22 or 24) */
    uint32_t firmware_epoch;              /* Epoch sequence counter */
    uint32_t heartbeat;                   /* Incremented by Core 1 service loop */
    uint32_t capabilities;                /* Capability bitmask (bit 18: Wire v9) */
    uint32_t trace_frame;
    uint32_t trace_transform_clip_ticks;
    uint32_t trace_raster_ticks;
    uint32_t trace_present_ticks;
    uint32_t trace_idle_ticks;
    uint32_t trace_clock_hz;
    uint32_t trace_draws_hardware;
    uint32_t trace_draws_software;
    uint32_t trace_fallback_reason;

    /* Bytes 64..127: Host 68k Ownership */
    uint32_t host_generation;             /* Acknowledged host generation */
    uint32_t producer_epoch;              /* Host producer epoch */
    uint32_t trace_enabled;               /* Host trace enable flag */
    uint8_t  host_reserved[52];
} __attribute__((packed, aligned(64))) ZZ9KMiniGLStatus;
```

### 3.5 Cache rules and coherence

#### Amiga 68k side

- 68020/68030 processors have no copyback data cache; stores go straight to
  the bus.
- 68040 and 68060 processors have copyback data caches. Stores to card memory
  can stay in CPU cache lines until flushed.
- Before ringing the doorbell, the 68k library MUST push dirty cache lines to
  DDR:
  ```c
  CacheClearE((APTR)packet_address, packet_bytes, CACRF_ClearD);
  ```
- Before reading status or a reply, the 68k library MUST invalidate its cache
  to discard stale lines:
  ```c
  CacheClearE((APTR)status_address, sizeof(status), CACRF_ClearD);
  ```
- A compiler barrier (`__asm__ volatile ("" ::: "memory")`) follows every
  cache operation.

#### ARM Cortex-A9 side

The full transport window, including control/status, packet slots and reply
buffer, is Normal non-cacheable. The descriptor reports
`MW_TRANSPORT_CACHE_ARM_NONCACHEABLE`; the ARM publishes cursor changes with
memory barriers. The host-window service invalidates old PL310 lines when
allocating the window.

The source of `MW_TEXTURE_SPAN` and `MW_CAPTURE` is cacheable card memory that
the module does not own: a P96 bitmap, a shared buffer from `ZZ9KAllocShared`
(a media session's output, for example) or a bound application display. Before
core 1 reads it, it cleans and invalidates the rows of the rectangle by
address, in both L1 caches and in the shared L2, so each request reads memory,
also the second one from the same address. Cleaning first means no line that
another writer left dirty is lost, including a line that the rectangle only
partly covers.

The firmware cache service does this through `dcache_flush` (version 3.1). The
other operations of that service cannot: `dcache_clean` only writes P96 lines
back and leaves them valid, and `dcache_invalidate_owned` rejects memory the
module does not own, apart from bound displays. A `MINIGL.ZZM` with this change
still loads on a `BOOT.bin` without `dcache_flush`. There, shared buffers are
refreshed through `dcache_clean`, which also invalidates them; an
`MW_TEXTURE_SPAN` with a source in P96 memory returns `UNAVAILABLE`, so the
library sends the pixels instead; and `MW_CAPTURE` behaves as before. An older
`MINIGL.ZZM` loads on a newer `BOOT.bin` and does not use `dcache_flush`.

Render targets and texture/command buffers outside that window can be
cacheable. Module code requests cache work through `libzzm_rt` and the
firmware cache service. Present paths clean written VRAM spans before
publishing completion so video scanout sees them.

## 4. Submission and flow control

### 4.1 Wire-v9 packet framing

Command packets use the wire-v9 format:

- Packet header (16 bytes):
  - `0x00`: magic `0x414D3344` (`MW_MAGIC`, big-endian ASCII `'AM3D'`).
  - `0x04`: wire version `9` (`MW_VERSION`).
  - `0x08`: total packet length in bytes, including the 16-byte header.
  - `0x0C`: command count ($1 \le N \le 4096$).
- Commands: consecutive 8-byte command headers (`uint32_t opcode`,
  `uint32_t payload_bytes`), each followed by 4-byte-aligned payload data.
- Limits: 256 KiB per packet on Z3, 4096 commands per packet, 8192 vertices
  per draw.

### 4.2 Packet slot ring and flow control

The transport has two packet slots (slot 0 and slot 1) on Z3, so the 68k can
fill one while the ARM consumes the other:

1. Producer (68k):
   - Starts at `producer_seq`.
   - Selects logical entry `i = producer_seq % slot_count`. Without slot
     mapping, the physical slot `slot_idx` is `i`. With mapping, the host
     picks a free physical slot, excluding any unpublished direct claim.
   - Checks flow control:
     $$\text{producer\_seq} - \text{consumer\_seq} < \text{slot\_count}$$
   - If both slots are occupied, polls `consumer_seq` for a bounded time
     (see section 4.4).
   - Writes the packet into slot `slot_idx`.
   - Clears the 68k data cache for that slot.
   - For mapped packets, writes `slot_handle[i]` and `slot_index[i]` and
     sets `active_slot = 0x80000000 | slot_idx`. Keeps bit 31 set across
     synchronous operations. The mapping mode may change only on an empty ring.
   - Increments `producer_seq` and flushes the host block.
   - Pulses the doorbell register.
2. Consumer (ARM core 1):
   - Reads `g_ctrl->producer_seq` in its worker loop (woken by the doorbell
     flag).
   - While `consumer_seq != producer_seq`:
     - Computes `i = consumer_seq % slot_count`. With bit 31 set, reads
       `slot_index[i]` and `slot_handle[i]`. Otherwise reads slot `i` and
       uses the legacy `op_handle`.
     - Validates framing (see section 4.4).
     - Executes the commands (transform, RasterIX rendering, state updates).
     - Writes `slot_status[i]` before incrementing `consumer_seq`. The
       host collects the result for that handle before reusing the entry.
     - Updates `g_ctrl->completion_fence`, at once unless the packet left a
       [deferred present](#deferred-present) pending.

   The window is a raw host-visible heap allocation, so its control memory
   can hold stale data. Stale memory that reads as
   `producer_seq = 0xffffffff` would make the worker drain one rejected
   packet at a time with a diagnostic line for each, flooding the polled UART
   that core 0 shares while the Amiga waits on the bus. The consumer
   prevents that with four rules:
   - Quiescent binding: `mw_service_bind_region` zeroes both ownership
     halves of the control and status blocks before publishing, so a fresh
     window shows `producer_seq = op_seq = 0` (no host has opened the
     transport yet) whatever the DDR held before.
   - Absorbing re-init: `mw_service_init` (core-1 start or restart,
     transport reset) sets `consumer_seq = producer_seq` and completes a
     pending synchronous op with `CONTEXT_LOST`, so retired slots are never
     replayed as a backlog. It forgets a pending deferred present without
     writing card memory.
   - Bounded drain: one `mw_service_poll` call drains at most 64 ring
     packets. A gap larger than 1024 packets is treated as destroyed control
     memory and resynchronized (`consumer_seq = producer_seq`) in one step;
     a compliant host is at most `slot_count` packets ahead.
   - Throttled rejects: reject diagnostics log the first rejection and then
     one line per 1024 rejections with the suppressed count, so a bad
     transport cannot fill the UART FIFO shared with core 0.

### 4.3 Doorbell signaling through MNTZorro

- The 68k signals the card by writing the 16-bit doorbell register at
  `cd_BoardAddr + 0x1108` (`ZZ9K_REG_SDK_DOORBELL` in the Zorro III direct
  register window).
- The FPGA waits for AXI write responses for earlier host DDR stores before
  publishing the doorbell and acknowledging the register write.
- With no outstanding writes, acknowledgement is immediate. It never waits
  for ARM polling, service or acknowledgement.
- The FPGA sets `MNTZORRO_STATUS_SDK_DOORBELL` when it acknowledges the write.
- Core 0 calls the module host doorbell and publishes work to core 1. It then
  sends an event, so a worker waiting in WFE looks at the ring at once.
- Core 1 runs the registered worker; packet parsing stays on core 1. An idle
  worker polls the ring without sleeping. It waits in WFE only after a step
  that had to wait for RasterIX, and a doorbell for work it has already taken
  does not count as such a step.

### 4.4 Accepted and retired packets

`BRIDGE_SUBMIT` returns after publishing a valid packet into a free slot;
it does not wait for that packet's rendering fence.

```
68k Library (amiberry_flush):
    [ Assemble Packet ]
    [ Write Slot ]
    [ Cache Flush ]
    [ Ring Doorbell ] -----> (MNTZorro DTACK after DDR writes complete)
    [ Check Accept ] <----- Fast handshake: Framing valid? Slot queued?
    RETURN SUCCESS (0)
           |
    (68k immediately continues preparing next draw calls)
           |
           +---------------------> ARM Core 1:
                                   [ Parse & Validate ]
                                   [ Vertex Transform & Setup ]
                                   [ RasterIX Draw ]
                                   [ Advance completion_fence ]
```

1. Accepted (synchronous return from `BRIDGE_SUBMIT`). The transport checks
   that the hardware is initialized and the generation matches, that the
   packet header (magic, version, size) is valid, and that a slot is free.
   - If all three hold, it returns `0` (`SUCCESS`) to `amiberry_flush()`.
   - On a framing error it returns `0xfffffffe` (`INVALID`).
   - If the ring stays full and the card counts as stopped
     ([section 8.4](#84-busy-or-stopped)), it returns `0xfffffffd`
     (`CAPACITY`).
   - After a card reset it returns `0xfffffffc` (`CONTEXT_LOST`).
2. Retired (the fence advances later). Core 1 and RasterIX render
   asynchronously.
   - `consumer_seq` says that a slot is free and its `slot_status` is valid;
     `completion_fence` says that the packet's work is done. The two move
     together, except for a [deferred present](#deferred-present), where the
     fence follows the present.
   - With the `MW_PRESENT_SPAN` capability negotiated, the 68k returns after
     the packet is accepted, not after the RasterIX fence or the P96 write.
     One packet-owned presentation is in flight by default. The library
     allows two only for a context that owns its screen, presents to that
     screen rather than to a bitmap, has three or more buffers, and has a
     two-slot ring; otherwise it retires the oldest presentation fence
     before queuing another. `glFinish`, readback, `MGLLockBack`, context
     destruction, target or mode changes, and synchronous fallback
     presentation all retire outstanding fences before they read or reuse
     the result.
   - Reset and fault recovery must stop the worker and protect GPU-visible
     buffers before reclaiming them. The
     [module reset contract](minigl-module.md#worker-unload-and-reset)
     describes that ordering.

Wire framing is validated before execution. A valid command that meets a
GL-level condition (for example an incomplete texture, an allocation failure,
or an unavailable raster upload) records the context's first GL error and
skips that command. It does not reject the packet or stop its later commands
from retiring. Only malformed wire framing rejects a packet.

### 4.5 Drop on failure

If a packet fails submission or execution (non-zero status):

- The 68k library MUST reset the packet buffer at once
  (`packet_reset(context)`), setting `packet_bytes = 16` and
  `command_count = 0`.
- The library sets `context->state_resync_needed = GL_TRUE`.
- On the next valid command, the library resends all state keys from its
  local shadow state. Texture image data from the dropped packet is
  discarded and not re-sent.

A rejected packet is never re-submitted. Retrying it would resubmit the same
packet forever and hang the application.

## 5. Bridge operations

### 5.1 Transport operation table

The ZZ9000 transport implements the seven bridge operations of Amiberry
trap 120:

| Opcode | Bridge operation | Parameters | Description |
|---|---|---|---|
| `0` | `BRIDGE_QUERY` | None | Returns wire version (must be 9) |
| `1` | `BRIDGE_CREATE` | `width`, `height` | Allocates renderer context; returns handle |
| `2` | `BRIDGE_SUBMIT` | `handle`, `packet`, `bytes` | Submits wire-v9 command packet |
| `3` | `BRIDGE_READBACK` | `handle`, `first_row`, `row_count` | Capability-gated latest-frame RGBA8 row slices |
| `4` | `BRIDGE_DESTROY` | `handle` | Destroys context and releases card memory |
| `5` | `BRIDGE_REQUEST` | `handle`, `req`, `req_b`, `desc` | Synchronous request with bounded reply |
| `6` | `BRIDGE_BLIT` | `handle`, `req`, `req_b`, `desc` | Request with a span of card memory: `MW_BLIT`, `MW_CAPTURE`, `MW_TEXTURE_SPAN` |

A context whose `MW_TARGET` asks for one buffer has a single colour target.
`MW_PRESENT` leaves front, back and latest on that target, so a
`glReadPixels` from `GL_FRONT` or `GL_BACK` answers the frame just drawn,
including the second frame after the first present.

### 5.2 Packet-owned asynchronous presentation (`MW_PRESENT_SPAN`)

When capability bit 20 is negotiated, `MGLSwitchDisplay` places
`MW_PRESENT_SPAN` immediately after `MW_PRESENT` in the submitted ring packet.
Its payload is the complete `MW_BLIT` request (format, pitch, origin and
clip rects), followed by the board-relative P96 destination offset and its
validated span length. The worker executes it in packet order. Without
[deferred present](#deferred-present) the slot, and the destination
description in it, stay the card's until the packet is retired. The present
writes directly to card VRAM; no reply buffer or Op 6 handshake is involved.
The worker flushes the completed span before publishing its fence.
Unsupported, clipped, non-card, or unaligned targets retain the synchronous
Op 6/readback fallbacks. A present that fails sets the context's GL error;
the packet's status does not report it.

#### Deferred present

With capability bit 31 (`MW_CAP_PRESENT_DEFER`) a library may set bit 30
(`MW_PRESENT_SPAN_DEFER`) in the first payload word of `MW_PRESENT_SPAN`,
beside `MW_PRESENT_SPAN_SYNC`. It means: the slot of this packet may be
released before its fence, and the library waits on the fence for the
present. A library must not set it without the capability, since older
firmware rejects the packet.

For a flagged present the card copies the request out of the slot, finishes
the rest of the packet and writes `slot_status` and `consumer_seq`. It does
not wait for RasterIX: it goes on to the next packets and runs the present
once the frame is finished, looking about every 0.2 ms between commands,
after each packet and in every idle poll. Then it writes `completion_fence`.
While a present is pending, `completion_fence` stays before its packet,
however many packets are released after it. At most one present is pending,
and the destination description no longer belongs to the slot. The worker
keeps polling and does not park while one is pending.

The present runs inside its packet as if unflagged, with both counters moving
together, when it sets `MW_PRESENT_SPAN_SYNC`, when the context has one
buffer, draws to the front buffer or has a framebuffer object bound, when the
frame is not a RasterIX RGB565 buffer that `MW_PRESENT` has just swapped out,
or when the request or its span is invalid.

Later commands run while the present is pending only if they can't change
what it shows or where it goes: state other than a change of draw buffer,
texture and colour table updates, and draws and clears, which go to the back
buffer. A texture change that a pending frame samples goes to a copy of the
texture, or waits for the engine when there is no page for one. Any other
command waits for the frame and runs the present first, as do a synchronous
op, another context taking the rasterizer and the destruction of the context.
A ring packet of another context stays queued until the present has run, and
so does a wire `CREATE`. A rejected packet runs nothing and is released with
its status while the present stays pending. When the other context is an ARM
app, its wait can park, and a forced stop can end the app there: the present
then stays pending and the worker runs it.

A card reset, a transport reset or unbind, a ring resynchronization, a stopped
engine and a module unload drop the pending present without writing card
memory. A failed engine, and a frame still unfinished 3 s after the packet,
end in a wait that fails: the context gets a GL error, nothing is written and
the fence advances.

`glFinish`, readback, capture and destruction wait on `completion_fence` or
on a synchronous op, so they see the present done.

#### Page flipping on a Picasso96 screen

The destination is the visible bitmap of the program's own screen, so
writing to it directly tears. When frames arrive less than 0.5 s apart, the
firmware (`native_present.c`) gives the module a page that the display is
not scanning, and points the VDMA at the newest finished page in the
vertical blank. There are three pages: the Picasso96 bitmap and two the
firmware allocates. A frame that is replaced before the next blank is never
shown. Rendering is not limited to the refresh rate, unless the program asks
for [vertical sync](#vertical-sync).

This needs a context with two or more buffers and a present that writes every
byte of the visible bitmap, so a narrower frame or a bitmap with padded rows
does not flip. A split screen or video capture turns it off. Picasso96's
pan state is not changed. The pages are shown only while the display would
scan that bitmap, so another screen appears as usual, and the game draws
into its own bitmap until it is in front again.

While pages are flipping, the bitmap can be a few frames old. The newest
frame is copied into it, and the display returns to it, after 40 blanks
without a present, before an `MW_BLIT` or `MW_CAPTURE` that touches it, and
when a context closes. A page is reused or freed only after a blank has
confirmed that the VDMA reads another address. If the two pages can't be
allocated, frames are written to the visible bitmap.

#### Vertical sync

With `MGLEnableSync`, the library sets bit 31 (`MW_PRESENT_SPAN_SYNC`) in the
first payload word of `MW_PRESENT_SPAN`. While pages are flipping, core 1
then waits before it submits a finished frame until the previous one is on
display. Every frame is shown for at least one refresh, so a program that
renders faster runs at the refresh rate, and a slower one isn't held back.
The 68k waits only for its usual limit on presents in flight. The wait ends
after 50 ms if the display has stopped showing the pages.

The library sets the flag only for a context with two or more buffers and
when capability bit 28 is present, because older firmware rejects it.
Otherwise, and for windows and bitmaps, `MGLEnableSync` makes
`MGLSwitchDisplay` call `glFinish`, as before.

#### Indexed geometry cache (`MW_DRAW_CACHE_INDEXED`, opcode 52)

The payload starts with three big-endian u32 words: the current context
handle, a slot in 0..127 and a nonzero incarnation. Next come the 16-byte
indexed draw header (mode, vertex count, index count and layout) and the
normal per-draw constants. A store includes the packed vertices and padded
U16 index array, exactly as in `MW_DRAW_PACKED_INDEXED`. A replay ends just
after the constants. The reconstructed indexed draw may be at most 16 KiB.

A store replaces the selected slot and draws in order. Store incarnations
must increase within the context, including after a rejected packet. A
replay checks the context handle, slot, incarnation, counts and layout
before drawing. It uses this draw's mode, constants and current GL state.
The card retains up to 128 geometry slots per context, allocating about
2 MiB at the first store. The rasterizer consumes geometry before returning
from each command. Its queued work does not borrow the cache.

A rejected packet retires the affected context's cache entries. The ring
publishes the failure's bridge status in `error` and bumps
`error_sequence_lo` before retiring the packet. Later successful packets
do not clear this information. A library observing a changed rejection
sequence drops its pending packet, invalidates its shadow and resends state
on the next emission. References already in the ring cannot select
geometry with a retired or mismatched incarnation. Closing a context
releases its entries, and reopening returns a fresh opaque handle.
Transport generation changes invalidate the previous session. In-process ARM
draws and peers without the capability keep the original command formats.

With wire profiling enabled, `[MGLC]` gives the window's presents, cache
stores, cache hits and replayed geometry bytes. The net reduction relative
to opcode 21 is `geometry_bytes - 12 * (stores + hits)`.

#### Resident vertices (`MW_DRAW_RESIDENT_INDEXED`, opcode 54)

This native v9 command has its own slots, independent of opcode 52. Six
big-endian u32 words precede the normal indexed draw: context handle, slot
(0 through 63), nonzero incarnation, action (`1` STORE or `2` REUSE), U16
index base, and an incarnation retirement watermark below this incarnation.
The packed draw header and constants follow on both actions. STORE then
carries the packed vertices; REUSE omits them. Both carry this draw's
rebased U16 indices and a zero U16 pad when the count is odd.

These commands accept triangle lists and packed layouts `0x011` (XYZ/ST0),
`0x051` (XYZ/ST0/ST1) and `0x015` (XYZ/RGBA8/ST0). With bit 26 they also
accept `0x101` (XYZ/normal, 64-byte packed prefix, 24-byte vertex) and
`0x111` (XYZ/ST0/normal, 48-byte packed prefix, 32-byte vertex). The vertices
use the ordinary packed order: XYZ, ST0 if present, then the three normal
components. With bit 29 they also accept `0x009` (XYZ, then RGBA as four
floats, 60-byte packed prefix, 28-byte vertex). The reconstructed draw,
including the packed prefix and padded index tail, may not exceed 32,496 bytes
for the first three layouts or 196,592 bytes for the layouts of bits 26 and 29.

Counts and indices obey the ordinary indexed draw limits. The lock span must
fit the U16 source index range. Before running the packet, the card checks its
byte lengths, every live index and all resident references in order, including
references to stores in the same packet. Stores must increase the incarnation
across the context. Reuse must match the slot's incarnation, base, vertex
count and layout. Constants and live indices come from the current draw.

The card sizes each stored vertex slot to its packed prefix and geometry,
plus room for the largest live index tail, up to 16,384 bytes and clipped by
the layout's draw limit. A reuse can carry more live indices than the store
without growing the slot. Packed decoding and triangle setup consume geometry
before returning; RasterIX keeps its own recorded triangles and state.

Legacy slots charge at most 2 MiB per context, or 2 MiB plus 32 KiB while a
replacement and its old slot coexist. With the layouts of bits 26 and 29 the upper
bound is 16 MiB plus 257 KiB, including a replacement. These bounds cover
live vertex slot allocations and allocator overhead. Large allocations
round up to 64 KiB card pages. The separate index cache has its own limit
below.

With bits 21 and 24, the 68k library reports `GL_RGL_static_arrays`,
`GL_RGL_dynamic_arrays` and `GL_RGL_arrays_tag`. Bit 26 adds no OpenGL
extension string. `GLHint(0x52474c01, GL_NICEST)` promises immutable client
vertices, including across locks.
`GL_DONT_CARE` suspends reuse without ending the promise. Call
`GL_FASTEST` on this target before freeing or modifying the promised data;
the next resident draw carries the retirement watermark. Changing the
static-arrays hint clears the current tag. `GLHint(0x52474c04, tag)` selects
an opaque data identity within the promise (zero means no tag).
`GLHint(0x52474c03, GL_NICEST)` overrides static caching until that hint is
cleared. Without bit 25 the library accepts the static-indices target
`0x52474c02` but always sends live indices. `GL_FASTEST` on either static
target retires both sets of guest keys.

The library uses residency only for a successful nonempty array lock, U16
indices inside that lock and matching raw interleaved vertex arrays for the
selected layout. For `0x015` it also requires a nonzero tag and interleaved
`MGL_UBYTE_ARGB` at offset 20 of the 24-byte client record. A store converts
these colors to the usual packed RGBA8 wire order. Unsupported or oversized
draws keep the existing draw paths. Rejections retire affected card slots
and guest keys. Context closure or transport loss drops residency. In-process
ARM producers cannot submit resident commands.

#### Independent indices (`MW_DRAW_RESIDENT_BOTH`, opcode 55)

The six opcode 54 words are followed by four big-endian words for the
index slot (0 through 63), incarnation, STORE/REUSE action and retirement
watermark. The current packed header and constants follow. Vertices and
indices are present only for their respective STORE actions, in that
order. Vertex slots are shared with opcode 54. Index slots have their own
serial space and key: index count, locked span and original index base.
An index slot can be reused with a different vertex incarnation or layout
if that key still matches. Each index STORE checks all rebased indices
and the odd-count pad. Both roots are preflighted in packet order before
executing any draw or GL state command.

The 68k library uses opcode 55 only with both RGL static promises active and
raw, aligned U16 indices. It can omit reading the list only if the client
pointer, count, base and locked span exactly match a proof acquired on
STORE. `GL_DONT_CARE` suspends reuse, preserving the promise and keys until
`GL_FASTEST`, context loss or rejection. Use `GL_FASTEST` before changing
or freeing promised indices, including when reusing their address.

The limit is 2,048 U16 indices per draw (2,046 with triangle-list alignment),
with at most 256 KiB of index payload per context and a 280 KiB cap including
slot metadata and allocator charges. Oversize draws use the existing live
index path. An old peer sees no opcode 55. The renderer still consumes an
ordinary packed indexed draw; on REUSE, its index tail is copied from the
index slot into the vertex slot's temporary draw view.

### 5.3 Synchronous requests (`BRIDGE_REQUEST` / Op 5)

`BRIDGE_REQUEST` runs synchronous queries through the reply buffer.
The client stages the request there and supplies its length in `op_arg1`
and reply capacity in `op_arg3`. The firmware calls `mw_host_request` with
that same staging buffer for input and output, then publishes
`op_reply_bytes` and `op_status`. Op 5 does not use `op_arg2` to select a
direct card-memory destination.

The descriptor names the staging buffer as `window + reply_offset`
(`0x81000` within a full Z3 window). The client must obtain the result from
that buffer after completion; there is no fixed reply address.

#### GL 1.3 texturing words

`MW_FEATURES` (request id 5, the id word alone) returns five big-endian words:
the feature bits, the maximum texture units, the maximum cube-map size, the
maximum anisotropy as an f32 and the maximum LOD bias as an f32. This firmware
sets `MW_FEATURE_GL13` (bit 0) and the feature bits listed below, and reports
6 units, 256, 16.0 and 8.0. A reply
shorter than 20 bytes of capacity returns `MW_STATUS_CAPACITY`. A client that
never asks, or a peer that does not know id 5, stays on the two-unit protocol:
every word below is emitted only after the peer has granted the bit, and the
bytes of every older command are unchanged.

New state keys, all validated like the older ones:

| Key | Name | Words |
| --- | --- | --- |
| 51 | `MW_TEXTURE_COMBINE` | unit, RGB mode, alpha mode, three RGB sources, three alpha sources, three RGB operands, three alpha operands, RGB scale (f32), alpha scale (f32) |
| 52 | `MW_TEXTURE_LOD_BIAS` | unit, bias (f32, within 16.0) |
| 53 | `MW_TEXTURE_MATRIX_UNIT` | unit 0..5, 16 f32 column-major |
| 54 | `MW_TEXGEN_UNIT` | unit, S/T/R/Q enables, S/T/R/Q modes, 8 planes of 4 f32 (object S,T,R,Q then eye S,T,R,Q) |
| 55 | `MW_LIGHT_MODEL_COLOR_CONTROL` | `GL_SINGLE_COLOR` or `GL_SEPARATE_SPECULAR_COLOR` |
| 56 | `MW_TEXCOORD_CURRENT` | unit, S,T,R,Q (f32) |

Existing words change as follows. `MW_TEXTURE_STAGE` and
`MW_TEXTURE_ENV_COLOR` accept units 0..5; the stage `enabled` word is the
target: 0 off, 1 `GL_TEXTURE_2D`, 2 `GL_TEXTURE_CUBE_MAP`, and the environment
may be `GL_COMBINE`. Texgen modes per coordinate are: S and T eye, object,
sphere, normal map, reflection map; R eye, object, normal map, reflection
map; Q eye or object. `MW_TEXTURE_PARAM` adds wrap modes `GL_CLAMP_TO_EDGE`,
`GL_CLAMP_TO_BORDER` and `GL_MIRRORED_REPEAT`, `GL_TEXTURE_WRAP_R`, base and
max level (up to 1000), and f32 bit patterns for min LOD, max LOD and max
anisotropy. Min and max LOD accept any finite value. Max anisotropy is 1.0 to
16.0, and the firmware samples with up to that many taps along the major
axis (on the CPU, as RasterIX has no anisotropic filter). The default border
colour is (0, 0, 0, 0).
[MiniGL 31 texture borders](minigl-module.md#minigl-31-texture-borders-vertex-blending-and-framebuffers)
describes how the samplers use it.

Opcodes 56, 57 and 58 (`MW_TEXTURE_CUBE_IMAGE_RAW`, `_SUB_RAW`, `_COPY`) are
the 2D records with a face word (0..5: +X, -X, +Y, -Y, +Z, -Z) after the
name. Faces are square and at most the reported size. At every sampled mip
level, all six faces must agree on size and internal format, including sized
formats such as `GL_RGB5_A1`. Image formats gain `GL_BGR`, `GL_BGRA` and the
packed types of GL 1.2 (3_3_2, 5_6_5, 4_4_4_4, 5_5_5_1, 8_8_8_8, 10_10_10_2
and their `_REV` forms). The three-component packed types accept RGB or
BGR. Sized internal formats 0x803b to 0x805b are accepted except 0x804e.

Packed draws carry units 2..5 in format bits 11 to 18, two bits per unit with
the values absent (the unit takes `MW_TEXCOORD_CURRENT`), S,T, S,T,R,Q and
constant. Vertex words and constants keep the order position, colour, unit 0,
unit 1, normal; units 2, 3, 4 and 5 follow in unit order. Bits 19 and up stay
reserved. `MW_DRAW_LOWERED` flag 4 (`MW_LOWERED_UNITS`) appends S,T,R,Q of
units 2..5 to each vertex (35 words). `MW_DRAW_OBJECT`, `MW_DRAW_ARRAY_RAW`,
the cached draw (52) and the resident draws (54, 55) carry units 0 and 1
only; the cached draw rejects units 2..5 in its format. The firmware uses
perspective-correct interpolation for the additional units.

Classic environments follow table 3.22 of GL 1.x on the stored texel. An
`ALPHA` texture is stored as (1, 1, 1, A) and keeps the fragment's colour in
`GL_REPLACE`, `GL_MODULATE`, `GL_BLEND` and `GL_ADD`; `GL_DECAL` is undefined
for it in GL and mixes the stored white. `GL_REPLACE` of an `RGB` or
`LUMINANCE` texture keeps the fragment's alpha. `GL_COMBINE` reads an `ALPHA`
texel as (0, 0, 0, A). The store takes the class of the internal format, not of the
external one: luminance and luminance-alpha textures replicate the red of
the converted texel into RGB (luminance reads alpha 1), and intensity
textures replicate it into RGBA, so `GL_INTENSITY` data sent as
`GL_LUMINANCE` or `GL_RGBA` reads (I, I, I, I) in the classic environments
too. ARB dot3 applies the RGB
scale to the dot product; `DOT3_RGBA` also writes that value to alpha. EXT
dot3 ignores both the RGB and alpha scales. Cube lookups use
the face table of GL 1.3 with clamp-to-edge inside a face (`WRAP_R` is
stored and has no effect). Anisotropic filtering takes up to
`ceil(rho_max / rho_min)` samples along the major axis, capped by the texture
limit, and picks the level from `rho_max` divided by the sample count. A
ratio less than 1/4096 of itself above a whole number counts as that number:
the two axes of a footprint the texture covers evenly come out of the planes
a rounding error apart, and one sample more would read a level finer.
Mirrored repeat mirrors the coordinate and then clamps the texel index to the
edge. Lines and points use a one texel footprint.

A `GL_COMBINE` stage that reads `GL_TEXTUREn` of a unit with no usable texture
(disabled, or its texture is not complete) is skipped and passes the previous
colour on. Only the arguments the combine functions read count, and the alpha
arguments do not when `DOT3_RGBA` writes the alpha. The texture of a skipped
stage stays readable by the other stages. `GL_NORMAL_MAP` generates the
transformed normal, normalised only while `GL_NORMALIZE` is enabled;
`GL_REFLECTION_MAP` always starts from the unit normal. Flat shading takes the
specular colour of the provoking vertex for the face that is drawn.

With `GL_GENERATE_MIPMAP`, a write to the base level (an image, sub-image or
copy) regenerates the levels above it, and so does a change of the flag, the
base level or the max level. The chain runs from the base level to the smaller
of the max level and the 1x1 level; levels below the base keep their data and
levels past the chain are freed. Each face of a cube map is regenerated from the
name's base level. With the default base level and max level the chain is the
same as before.

A unit that asks for a cube target or a sampler state the classic path lacks
(mirrored repeat, clamp to border, a base or max level, LOD limits,
anisotropy) and cannot be honoured, for example because the base level is not
defined, renders untextured. It never samples level 0 instead, and the draw
stays on the CPU. A complete unit-0 cube with no texgen is the exception: it
is drawn on RasterIX as one 2D texture per face, as the module documentation
describes. The default texture (name 0) is sampled like any other.

The [MiniGL module documentation](minigl-module.md#gl-13-texturing) lists
which `GL_COMBINE` draws RasterIX can run in one pass, which draws whose only
extended sampler state is a mirrored repeat or clamp to border wrap RasterIX
runs when its image reports the WRAP texture capability, which base
level, max level, LOD limit and LOD bias draws it runs when its image reports
the LOD texture capability, and which lit draws with
`GL_SEPARATE_SPECULAR_COLOR` it runs in two passes.

#### 30.6 feature words

Bits 1 to 8 of `MW_FEATURES` are user clip planes, stencil, logic op, polygon
stipple, accumulation buffer, 3D textures, raster images and per-texture
palettes. `MW_LIMITS` (request id 6, the id word alone) returns four
big-endian words: stencil bits (8), user clip planes (6), the largest 3D
texture size (128) and accumulation bits per channel (32). A reply capacity
under 16 bytes returns `MW_STATUS_CAPACITY`.

State keys 57 to 66 carry user clip planes (`MW_CLIP_PLANE`: index, enable and
an eye-space plane), the stencil test, function, operations, write mask and
clear value, the logic op, the polygon stipple (enable and 32 row words), the
accumulation clear colour and `GL_SHARED_TEXTURE_PALETTE_EXT`. The
`MW_TEXTURE_STAGE` target word adds 3 for `GL_TEXTURE_3D`, and the
`MW_CLEAR` mask adds bit 2 (stencil) and bit 3 (accumulation).

Opcode 60 (`MW_ACCUM`) takes the GL operation and an f32 value. Opcodes 61
and 62 upload a 3D image and sub-image with 36 and 44 byte headers (the 2D
header with a depth, and a z offset for the sub-image); the data is big-endian
with no swap word. Opcode 63 (`MW_DRAW_IMAGE`) has a 48 byte header: kind
(0 RGBA8, 1 bitmap, 2 depth), window x, y and z, the x and y zoom, width,
height and the bitmap RGBA, then the rows. `MW_TEXTURE_COLOR_TABLE` accepts
`GL_TEXTURE_2D` as its target with a texture name, giving that texture its own
palette, which it uses unless the shared palette is enabled. `MW_READ_PIXELS`
accepts `GL_STENCIL_INDEX`.

The [MiniGL module documentation](minigl-module.md#wire-features-drawn-on-the-cpu)
describes which of these draws RasterIX takes.

#### 31.0 feature words

Bits 9 to 11 of `MW_FEATURES` are texture border colour, vertex blending and
framebuffers. Bit 12 (`MW_FEATURE_RGB_RENDERBUFFER`) adds `GL_RGB8` to the
renderbuffer formats. Send this format only if the peer reports both
framebuffer bits.

`MW_RENDERBUFFER` (opcode 65) takes four words: a nonzero name, the internal
format, width and height. Internal format 0 deletes the renderbuffer. The base
framebuffer feature accepts `GL_RGBA8` (`0x8058`), `GL_DEPTH_COMPONENT16`
(`0x81A5`) and `GL_DEPTH_COMPONENT24` (`0x81A6`). With bit 12 it also accepts
`GL_RGB8` (`0x8051`). Width and height for new storage are 1 to
`MW_MAX_DIMENSION`. RGB8 has undefined colour contents on allocation, but
in-bounds reads and destination-alpha blending see alpha as one.

`MW_FRAMEBUFFER` (opcode 66) uses the same attachment layout with either
colour format. See the [MiniGL module documentation](minigl-module.md#minigl-31-texture-borders-vertex-blending-and-framebuffers)
for attachment limits.

#### Card texture source

Bit 13 of `MW_FEATURES` (`MW_FEATURE_CARD_TEXTURE`) means the card can read
texture pixels from card memory, so the client may send
[`MW_TEXTURE_SPAN`](#57-texture-sub-image-from-card-memory-mw_texture_span).
The card grants it when the transport has a card memory limit to check a span
against, which is what `MW_CAPTURE` needs. A client that did not see the bit
never sends the request.

### 5.4 Latest-frame readback (`BRIDGE_READBACK` / Op 3)

With capability bit 19, Op 3 reads `row_count` rows starting at `first_row`
from `target.latest`, writes them top-row-first as RGBA8 into the reply
buffer, and returns the exact byte count in `op_reply_bytes`. Each request
must fit the bounded reply buffer. Presentation and screenshots can then read
the latest rendered frame without depending on GL read-buffer state.

Without bit 19, the library uses bounded `MW_READ_PIXELS` requests and
selects and restores the read buffer itself.

### 5.5 In-place presentation (`BRIDGE_BLIT` / Op 6)

Frame presentation (`MGLSwitchDisplay()`) issues `BRIDGE_BLIT` with request
opcode `MW_BLIT`. The request carries:

- Destination RGB format (`RGBFTYPE` 2..13)
- Destination byte pitch
- Origin offset $(X, Y)$ where frame pixel $(0,0)$ lands
- Array of active, unobscured ClipRects ($x_0, y_0, x_1, y_1$)
- Reply descriptor pointing to the locked Picasso96 bitmap memory span.

#### Direct VRAM blit (default)

When the target window is on a Picasso96 screen displayed by the ZZ9000:

1. Address check: the 68k transport checks whether `bitmap_base` is inside
   the ZZ9000 board range:
   $$\text{cd\_BoardAddr} + 0x00010000 \le \text{bitmap\_base} < \text{cd\_BoardAddr} + \text{VRAM\_END}$$
2. Card offset translation:
   $$\text{card\_offset} = \text{bitmap\_base} - \text{cd\_BoardAddr}$$
   $$\text{arm\_vram\_addr} = \text{FRAMEBUFFER\_ADDRESS} + (\text{card\_offset} - \text{MNT\_FB\_BASE}) = \text{card\_offset} + 0x001F0000$$
3. Execution on core 1:
   - Core 1 converts the rendered frame (RasterIX RGB565 or software RGBA8)
     to the target screen format (`RGBFB_R5G6B5`, `RGBFB_R5G6B5PC`,
     `RGBFB_B8G8R8A8`, etc.).
   - Core 1 copies the pixels directly into VRAM, limited to the supplied
     ClipRects.
   - No pixel data crosses the Zorro bus during presentation.
4. Cache clean: core 1 cleans the written VRAM rows out of L1 and L2
   (`l2_maint_dcache_clean_written_range()`) before the operation retires,
   so the FPGA video scanout reads the new frame from DDR. Core 0's vblank
   L2 way flush comes too late for that: the refresh in progress would show
   lines still dirty in L2 as stripes of the previous frame. For a frame of
   128 KiB or more, core 1 cleans all of its L1 by set/way and then the L2
   one way at a time. That costs the same for any frame size: 0.28 ms on the
   A4000, where cleaning a 600 KiB frame line by line took 1.6 ms.
5. Return: Op 6 returns `0` (`SUCCESS`).

#### Fallback (window not in card memory)

If the destination is outside the supported card VRAM range or its format
cannot be presented directly, Op 6 returns `UNAVAILABLE`. The 68k library
can then read RGBA8 rows through `BRIDGE_READBACK` and copy them to the
destination with `p96WritePixelArray()`. Indexed presentation uses the
firmware palette service when the present path supports it.

### 5.6 Window capture (`MW_CAPTURE`)

`MW_CAPTURE` is the reverse of `MW_BLIT`: it copies the current background of
a window into the MiniGL draw buffer. A window context uses it when it starts
rendering without a full colour clear.

- If the bitmap is in ZZ9000 VRAM, core 1 copies from VRAM into the render
  buffer.
- Otherwise the library reads the background with `p96ReadPixelArray()` and
  sends it with `MW_UPLOAD`.

### 5.7 Texture sub-image from card memory (`MW_TEXTURE_SPAN`)

`MW_TEXTURE_SPAN` (request id 7) is `glTexSubImage2D` with `GL_RGB` /
`GL_UNSIGNED_SHORT_5_6_5` pixels that are already in card memory, for example
a video picture that a media session wrote to a shared buffer. The pixels do
not cross the Zorro bus. It is sent with Op 6 like `MW_CAPTURE`: `op_arg1` is
the request size, `op_arg2` the board offset of the source span and `op_arg3`
the span length in bytes. Op 6 is the only way in: it checks the span, and the
card refuses the id on Op 5. The request is 11 big-endian words (44 bytes):

| Word | Field | Value |
|---|---|---|
| 0 | `id` | 7 |
| 1 | `format` | 10 (`RGBFB_R5G6B5`: big-endian words) |
| 2 | `pitch` | Source bytes per row |
| 3 | `src_x` | First source pixel within a row |
| 4 | `src_y` | First source row |
| 5 | `name` | Wire texture name |
| 6 | `level` | 0 |
| 7, 8 | `xoffset`, `yoffset` | Destination in the level |
| 9, 10 | `width`, `height` | Rectangle size |

The request is ordered after every command sent before it and has finished when
it returns. The card updates level 0 of the named 2D texture of the calling
context through the same path as `MW_TEXTURE_SUB_RAW`: the same class
conversion for the internal format, mipmap regeneration when the texture asks
for it, the same copies for the CPU renderer and RasterIX, and a texture that a
recorded draw still samples is copied before it is written. For a `GL_RGB`
texture with power-of-two sides up to 256, level 0 alone, no mipmap generation
and no framebuffer attachment, the card writes RasterIX's pages alone (the
source words, byte swapped) and rebuilds its other copies from those pages
before anything reads them: a later command on the texture, a draw on the CPU,
or the pages being given to another texture. The card reads the
source only during the request and keeps no reference to it, so the client
MUST leave the pixels unchanged until the request returns, and MUST push them
out of the 68k data cache before sending it if the 68k wrote them. An empty
rectangle (width or height 0) changes nothing.

The library sends the request only for `glTexSubImage2D` on a level that is
already defined. `glTexImage2D` always copies the pixels in packets: defining
and then updating by reference would not be one step.

The card checks the request before it writes anything. A request that fails a
check (`UNAVAILABLE` or `INVALID`) leaves the texture unchanged. `FAILED` comes
after the checks, from an allocation or upload during the update, and as with
`MW_TEXTURE_SUB_RAW` some copies may then hold the new texels:

| `op_status` | Cause |
|---|---|
| `UNAVAILABLE` | Unknown context, the span is not inside the card memory the transport may read (the `MW_CAPTURE` check), or the source is in P96 memory and `BOOT.bin` has no `dcache_flush` service ([cache rules](#35-cache-rules-and-coherence)), or the host had withdrawn the op ([section 8.4](#memory-lent-to-op-6)) |
| `INVALID` | Request size, format or level; `pitch < 2 * (src_x + width)`; the source rectangle does not lie inside the span |
| `INVALID` | No 2D texture of that name with a level 0, or the rectangle lies outside the level. The context also records `GL_INVALID_OPERATION`, as the wire command does |
| `FAILED` | A copy could not be updated (allocation or RasterIX upload); the texture may be partly updated, and a redefinition or another update of it is needed |

## 6. Context lifecycle and resource ownership

### 6.1 Context creation (`BRIDGE_CREATE`)

`bridge_call(BRIDGE_TRAP, BRIDGE_CREATE, width, height)`:

1. Core 1 checks the size against what RasterIX can draw into
   (`minigl_target_size_valid()` in `minigl_renderer.h`):
   - Width and height are 1 to 2047, from the 11-bit resolution registers.
   - (width+4) x (height+4) is at most 2097152, so the 32-bit edge
     functions of a triangle descriptor cannot overflow.
   - A target of more than 1048575 (`0xfffff`) pixels, the 20-bit
     framebuffer index, is drawn in horizontal bands of at most that many
     pixels. Every band starts on a 2 KiB boundary of the colour, depth and
     one-byte stencil buffers, so the width must allow such a split. The
     bands have the same height except the last: 1280x1024 draws as
     2 x 512 rows, 1920x1080 as 544 and 536 rows.

   640x480 to 1280x800 draw in one band, 1024x1024, 1280x1024, 1600x1200
   and 1920x1080 in two, 1680x1050 in three. 1920x1200 and 2047x2047 are
   refused for the edge functions. 1281x1000 and 1366x768 are refused
   because no band split keeps the 2 KiB alignment. A refused size returns
   `MINIGL_BRIDGE_ERROR_INVALID`, the firmware logs
   `[MGL9] context WxH refused`, and `mglCreateContext()` returns NULL for
   screen and window contexts alike.

   The renderer records a frame's commands once for the whole target. For a
   banded target it sends them once per band, with the band's resolution
   and buffer addresses, and moves each triangle into every band its
   bounding box reaches. A triangle that crosses a band edge is sent to both
   bands, so a banded frame costs more command words and RasterIX setup
   than the same scene in one band.
2. Core 1 takes one of eight wire-context entries.
3. It builds a 32-bit handle from a context serial number, which starts at 1
   and increases with every created context, and the entry index:
   $$\text{handle} = (\text{context\_serial} \ll 4) \mid (\text{entry\_index} + 1)$$
4. It creates a typed `MINIGL_CONTEXT` owner through the reclaim service and
   allocates the context's render targets, texture storage and command
   buffers under that owner. Section 3.2 gives the texture budgets.
5. It sets the rasterizer dimensions and the GL state defaults.
6. It returns the handle.

### 6.2 Context destruction (`BRIDGE_DESTROY`)

`bridge_call(BRIDGE_TRAP, BRIDGE_DESTROY, handle)`:

1. Core 1 destroys the renderer context and stops its outstanding work.
2. It closes the context's typed owner through the reclaim service.
3. It clears the wire-context entry. A failed hardware stop can quarantine
   allocations instead of returning memory the GPU still uses.

### 6.3 Multiple contexts

The 68k library keeps one context per Exec task. When several clients are
drawing, each builds packets in its own buffer, preferably in Fast RAM.
A semaphore protects the shared ring and synchronous reply window. It does
not cover GL calls that only build a packet. With one client and two mapped
slots the library can build directly in a card slot. A second client can
use the other slot even if the first task stopped midway through a packet.

With bit 27, two successive packets can target different contexts. A zero
or stale mapped handle returns `CONTEXT_LOST` without drawing. An older
library leaves bit 31 of `active_slot` clear. Its packets use `op_handle`,
or the most recently created context if the handle is zero and that context
is still open. On older modules the new library builds in RAM and drains
the ring before changing `op_handle`. Older modules do not bind the target
on Op 3, so the library sends `MW_SYNC` before reading a target that might
no longer be current, for example after another program closes.

Up to eight wire contexts can be open, subject to card memory. Each keeps
its GL state, targets, command buffers, CPU textures and RasterIX texture
pages. If the previous context has work in flight, the worker leaves the
next client's packet in the ring and checks the fences on subsequent passes.
Before switching, the module submits any remaining recorded commands and
waits for their device fences. It restores the incoming state
from the context, without uploading textures again. Consecutive packets
from the same context can still overlap RasterIX execution. Closing either
context leaves the other's resources intact.

### 6.4 Reset and `CONTEXT_LOST`

The [module reset contract](minigl-module.md#worker-unload-and-reset)
defines the order of app, transport, worker and hardware teardown. The
module's wire reset advances its generation and publishes `CONTEXT_LOST` for
pending operations. Before teardown, reset diagnostics report the producer
and consumer sequences, recent packets, fence state and the last synchronous
operation.

A guest that sees a changed generation discards its cached context handles
and returns `MINIGL_BRIDGE_ERROR_CONTEXT_LOST`. It must not reuse them after
a reset.

### 6.5 Library expunge

The client destroys abandoned contexts and forgets the cached control,
status, slot and reply pointers before `MINIGL_MODULE_RELEASE`. That release
lets the firmware free the window and drop the module reference.

## 7. Status and error codes

The ZZ9000 transport returns the wire-v9 bridge status values, so the rest of
`minigl.library` handles errors the same way for every transport:

| Status code | Value | Wire protocol name | Meaning on ZZ9000 | Library action |
|---|---|---|---|---|
| `0x00000000` | `0` | `SUCCESS` | Operation accepted or completed | Continues |
| `0xffffffff` | `-1` | `MINIGL_BRIDGE_ERROR_UNAVAILABLE` | Direct VRAM blit not possible (window off-card) | Falls back to readback and P96 copy |
| `0xfffffffe` | `-2` | `MINIGL_BRIDGE_ERROR_INVALID` | Malformed packet, illegal opcode, size overflow | Drops packet, flags resync, sets `GL_INVALID_OPERATION` |
| `0xfffffffdu` | `-3` | `MINIGL_BRIDGE_ERROR_CAPACITY` | A free packet slot or a synchronous answer did not come and the card counts as stopped | The call fails; [what the program sees](#what-a-give-up-reports) depends on the wait. A wait for a fence returns `FAILED` |
| `0xfffffffcu` | `-4` | `MINIGL_BRIDGE_ERROR_CONTEXT_LOST` | Firmware reset, generation change | Drops packet, flags resync, sets `GL_OUT_OF_MEMORY` |
| `0xfffffffbu` | `-5` | `MINIGL_BRIDGE_ERROR_FAILED` | Internal rendering or allocation failure | Drops packet, flags resync, sets `GL_INVALID_OPERATION` |

## 8. Performance and bus use

### 8.1 Submission traffic

The client rings one doorbell after publishing a packet instead of a
handshake for each GL command. The FPGA acknowledges the doorbell after
earlier host DDR writes complete, without waiting for ARM service.
Ring-space and rendering-fence waits are separate from that acknowledgement.

### 8.2 Bus traffic compared with MGL5 (GLQuake)

Approximate figures for one GLQuake frame (640x480, `timedemo demo1`, about
2,000 visible vertices per frame), for the earlier ZZ9000 MGL5 protocol and
for wire v9:

| Metric | MGL5 | Wire v9 (`MW_DRAW_PACKED`) | Change |
|---|---|---|---|
| Vertex record size | 64 bytes (fixed big-endian) | 24 bytes (XYZ float + RGBA8 + ST float) | 62.5% less |
| Multitexture vertex | 64 bytes + second-pass upload | 32 bytes (XYZ + RGBA8 + ST0 + ST1) | 50% less |
| State updates | 124-byte snapshot per change | 8-byte key/value pair (changes only) | over 90% less |
| Frame geometry traffic | ~140 KiB per frame | ~48 KiB per frame | 65.7% less |
| Total Zorro bytes per frame | ~180 KiB | ~55 KiB | 69.4% less |
| Z3 bus transfer time | ~22 ms (at 8.25 MB/s) | ~7 ms (at 8.25 MB/s) | ~15 ms less per frame |
| Presentation bus copy | ~600 KiB (with a CPU blit) | 0 bytes (direct ARM VRAM blit) | ~600 KiB less |

The transfer times use 8.25 MB/s. That is what GLBench 1.1 measures with
`mem.card.copy`, a longword copy from Fast RAM into card memory, on an A4000
with a 50 MHz 68060.

### 8.3 Where the 68k waits

Draw calls append commands to the current packet. When that packet fills,
submission can wait for a free slot. With two packet slots the host can
prepare one packet while core 1 renders the one before it. The 68k also
waits in these places:

- `MGLSwitchDisplay`: without `MW_PRESENT_SPAN`, the 68k waits for
  `completion_fence` before unlocking the Picasso96 bitmap. With the
  capability negotiated, it returns after the packet is accepted, and
  retires the oldest presentation fence when one presentation (two in the
  case described in section 4.4) is already in flight.
- `glFinish`, `glReadPixels` and a back-buffer lock: the 68k waits for the
  core 1 fence, including any presentation still in flight.

Every wait polls for 20 ms and then sleeps to the next vertical blank. It
ends when the card answers, when the session generation changes, or when
the card counts as stopped.

### 8.4 Busy or stopped

`work_progress` in the firmware half of the control block is the liveness
value. The 68k reads it directly. It only has to change; the size of a step
means nothing.

With capability bit 30 the card advances it as the service works:

- before each command of a packet, and after each packet;
- before each synchronous operation;
- about every 16384 texels that texture conversion, palette expansion and
  mipmap generation write;
- in the RasterIX backend, with every texture page it writes (1024 texels),
  every row of a reduced image or a tile it builds, every 16384 texels of a
  level it scans, and every rectangle it cuts a tiled triangle into;
- every 16384 pixels of CPU triangles (estimated per row), lines and points
  (counted per row or column);
- with every command list or envelope that RasterIX has taken (for DMA, when
  the transfer retires), so one large draw advances it many times.

No step comes while the service has nothing to do or waits for a fence, so
polling alone does not count. I know of no command that runs for 10 s
between two steps, but that is not proven for every command. CPU image draws
and accumulation operations have no steps inside them; each is one pass over
a surface. The longest stretch I know of is a RasterIX wait, which its 3 s
watchdog ends. In the RasterIX backend's texture work it is one row of a
4096 x 4096 level reduced to 256 x 256, which reads 65,536 texels (a few
milliseconds by estimate). PL330 transfers and some RasterIX waits are
bounded by poll counts, not by time.

The library gives the card up when the value has not changed for 10 s by the
E clock, judged on a sample of the value taken after those 10 s, once it has
looked at the card again. Later waits then give up after 100 vertical blanks
without a change (2 s at 50 Hz, 1.7 s at 60 Hz) until the value moves, so a
program on a dead card can still finish. The same holds for a card that was
quiet for longer than 10 s and is alive: a core 1 task other than MiniGL
that runs that long looks like a stopped card. Without an E clock the library
counts 600 vertical blanks instead.

#### Memory lent to Op 6

`MW_BLIT` writes a Picasso96 bitmap, `MW_CAPTURE` reads one and
`MW_TEXTURE_SPAN` reads the program's texels. The call must not return while
the card may still use that memory:

1. Publishing an Op 6, the library writes 0 to `op_withdraw` and
   `op_withdraw_check`.
2. The service, about to run the op, writes `op_claim = op_seq` and
   `op_claim_check = ~op_seq`, issues a full-system `dsb`, and then reads the
   withdrawal. It skips the op, with `UNAVAILABLE`, when
   `op_withdraw == op_seq` and `op_withdraw_check == ~op_seq`. A host that
   writes neither leaves zeros, which match no sequence. After publishing the
   completion the service writes both claim words back to zero.
3. A library that finds the card stopped writes the withdrawal words, rings
   the doorbell (its acknowledgement follows the writes into memory), and
   then reads the claim. Unless both claim words match `op_seq`, or
   `op_done_seq` is `op_seq`, the card has not taken the op and will skip it:
   the call fails and the memory is the program's again.
4. Otherwise the card has the memory. The library waits until the op is done
   or the session generation changes. A card that died between its claim and
   the completion keeps the program in that call, because nothing can show
   that it will never touch the memory.

#### What a give-up reports

| Wait | The program sees |
|---|---|
| Free slot, or a fence before a queued present | The packet is dropped, `GL_INVALID_OPERATION`, and `bridge submit failed` once on the serial debug output |
| `glFinish` | `GL_INVALID_OPERATION`. It also reports a packet the card rejected, including its `MW_SYNC` when the engine did not finish in time |
| Readback, request, texture span | `GL_INVALID_OPERATION` (a readback for `MGLLockBack` also returns `GL_FALSE`) |
| Blit, capture | The library falls back to copying, which raises its own error if it fails |
| Context creation | `mglCreateContext` returns NULL |
| Context destruction | Nothing; the context is reclaimed by a later call |
| Version, feature and limit requests while a context is set up | Nothing; the library goes on without what it could not ask about |

A session generation change reports `GL_OUT_OF_MEMORY` where the table says
`GL_INVALID_OPERATION`, at every wait. `glFinish`, a readback and a request
wait for the packets of every program on the card, so another program's stall
can fail one of these calls although its own work is done. A dropped packet or
a failed readback leaves the card
answering only into the transport's own window, and the next operation waits
for the late one before it reuses it. A queued `MW_PRESENT_SPAN` cannot be
withdrawn and can still present after a give-up, as any queued packet can
still run. Waits consume no signals: a Ctrl-C sent meanwhile is still pending
when the GL call returns, and no wait can be interrupted. With two programs,
one that waits holds the transport's semaphore and the other's calls queue
behind it.

#### Versions

Without bit 30 the library keeps the older bound of 100 vertical blanks
without a change. Each sleep is followed by a burst of polls, whose time adds
to the bound, so it lasts longer than the blanks alone. Such firmware counts
only after each packet and while it draws on the CPU.

| `minigl.library` | `MINIGL.ZZM` | Behaviour |
|---|---|---|
| with bit 30 support | with bit 30 | As above |
| with bit 30 support | older | 100 blanks without a change. A blit, a capture and a texture span wait until the op is done or the session changes, because there is no claim to ask |
| older | with bit 30 | 100 blanks without a change, which the extra steps keep extending. A texture span waits as above; `glFinish` can return early without an error |
| older | older | As the previous row without the extra steps |

A core 1 fault writes nothing into the window, so a waiting library sees a
stopped card rather than `CONTEXT_LOST`.

### 8.5 Pipeline profiling (`[MGLP]`)

The firmware keeps exclusive per-stage timers (Cortex-A9 global timer) on
the core that runs `mw_service_poll`. They are off until the host writes a
non-zero `trace_enabled` in the status block. The profiling `minigl.library`
build does that when `MGL_PROFILE=1` and clears it when the last context
goes away, and every transport bind (Amiga reset) zeroes it. While the
timers are on, the firmware prints a summary every 5 s or more, and only
when packets or synchronous ops were processed in that window. The `[MGLP]`
line has this layout (values omitted):

```
[MGLP] <window>s fr= pk= op= ap= kB= cmd= tri= cull= hw= sw= fb= fw= sub= fp= tx= up= ub= pin= ev= cow=<n>/<kB> dp= dfc=<a>/<b>/<c>/<d> dfw= dlag= fbk=<reason>:<draws>/<triangles>,... | parse= geom= g_conv= g_clip= g_setup= g_rec= cpu= emit= fifo= stall= fence= tgt= tex= pres= sdr= scpy= sfli= srest= op= front= idle= | max= | feed svc= deadline= park= swap= empty= full= retry= tse= tpoe= dma= qhi= dwake= steps= step-rd= step-inv= wait-ring=<n>/<ms>ms wait-drain= wait-target= wait-tex= busy= | hw st= pgw= ar= aw= sbusy=<%> stall=<%> rd= vac= n=
```

- Window counters: `MW_PRESENT` frames (`fr`), ring packets (`pk`),
  synchronous ops (`op`), packet-owned direct presentations (`ap`), packet
  kilobytes (`kB`), wire commands (`cmd`), triangles queued for RasterIX
  (`tri`), triangles RasterIX setup found empty and dropped (`cull`), draws
  on RasterIX (`hw`) and on the CPU rasterizer (`sw`), and the first
  fallback reason (`fb`, `ZZ9K_MGL_FALLBACK_*`; `8` is a texture the card
  pool could not hold, `11` is an otherwise unmapped draw rejection, `13` is
  a bound texture with no level 0 image). Then FIFO command words (`fw`),
  command-buffer submissions (`sub`), FIFO packets pushed to RasterIX by MMIO
  or DMA (`fp`), texture upload commands (`tx`), texture levels or
  sub-rectangles written to RasterIX memory (`up`, including re-uploads
  after eviction), kilobytes written to those pages (`ub`), uploads that had
  to drain RasterIX because the texture was still queued for drawing
  (`pin`), textures evicted from the RasterIX pool (`ev`), textures copied
  because a queued draw still sampled them and their kilobytes (`cow`), and
  the per-reason CPU fallback histogram (`fbk=reason:draws/triangles,...`).
- [Deferred presents](#deferred-present): `dp` presents left pending, `dfc`
  those that were then waited for, by cause (the next present; `glFinish` or a
  synchronous op; another command; another context, create or destroy), `dfw`
  the milliseconds per frame blocked in those waits, and `dlag` the average
  milliseconds from leaving a present pending to the start of its copy, over
  the copies that started in the window.
- Stage columns are milliseconds per frame. Without `MW_PRESENT` frames in
  the window they are per ring packet, and window totals when no packet
  arrived either. Each region charges only its own time: `parse` (validate,
  command walk, decode, state), `geom` (vertex convert, clip, RasterIX
  setup; split into `g_conv` convert and transform, `g_clip` clip, project
  and screen setup, `g_setup` RasterIX triangle setup, `g_rec` descriptor
  record and buffer copy), `cpu` (software-rasterized draws), `emit`
  (command buffer build), `fifo` (buffer clean and FIFO push), `stall` (TDFV
  vacancy waits), `fence` (RasterIX fence and idle waits), `tgt`
  (RGB565/Z16 to RGBA8/Z24 target conversions), `tex` (texture uploads),
  `pres` (synchronous BLIT/CAPTURE op), `sdr` (waiting for a queued RasterIX
  frame), `scpy` (colour target copy or conversion into a P96 bitmap),
  `sfli` (waiting for or publishing a P96 flip), `srest` (the rest of a wire
  `MW_PRESENT_SPAN`), `op` (other ops), `front` (inside an ARM app's GL call,
  outside the other stages) and `idle` (worker outside MiniGL work).
- A wire `MW_PRESENT_SPAN` is split over four columns. `sdr` is the wait for
  RasterIX to finish the presented frame (FIFO feeding done meanwhile stays in
  `fifo` and `stall`). `scpy` is the cache invalidate of the frame, the copy or
  conversion into the flip page or bitmap, and the cache clean of a bitmap.
  `sfli` is choosing a flip page or settling the bitmap, the wait of a
  synchronised present and the flip submit, which includes the cache clean of
  the page. `srest` is what is left, so those four (with any feeding) are the
  present's whole time. A deferred present has the same columns, and `sdr`
  holds only what it still had to wait.
- `max` is the longest single packet.
- The `feed` group counts RasterIX feed chunks by source (`svc` service,
  `deadline` scheduler, `park` parked app call, `swap`), feeds that found the
  FIFO empty (`empty`) or full (`full`), retries, `TSE` and `TPOE` errors,
  completed DMA transfers (`dma`), the highest queued count (`qhi`),
  deadline wake-ups (`dwake`), feed steps with their device reads and cache
  invalidates per frame (`steps`, `step-rd`, `step-inv`), and waits for ring
  space, drain, target and texture with their milliseconds per frame.
  `busy` is the renderer's share of busy time from `DBG_BUSY_CYCLES`, or
  `n/a`.
- The `hw` group, per frame: RasterIX state blocks (`st`), texture page-list
  words in them (`pgw`), and AXI read and write bursts (`ar`, `aw`). From
  samples taken when the next FIFO packet was ready: the share of samples
  with the renderer busy (`sbusy`) or stalled (`stall`), the average
  outstanding reads (`rd`), the average free FIFO words (`vac`), and the
  sample count (`n`).

Each summary is followed by an `[MGLO]` line with commands and bytes per
frame for each opcode, and draws, vertices and bytes per frame for each
vertex layout. When the indexed geometry cache was used in the window, an
`[MGLC]` line follows (see section 5.2).

## 9. Transport versioning and compatibility

### 9.1 Version separation

- `wire_version` (protocol level):
  - Set by the MiniGL wire protocol (currently 9).
  - Determines packet format, opcodes, packed vertex encodings and state key
    IDs.
  - Checked by `BRIDGE_QUERY`.
- `transport_version` (hardware level):
  - Covers control block layout, ring geometry, register offsets and memory
    aperture.
  - Published in `ZZ9KMiniGLControlBlock.transport_version` (version 1).
  - Lets the firmware revise the transport without changing the wire
    protocol.

### 9.2 Append-only extension rules

1. New fields in `ZZ9KMiniGLControlBlock` and `ZZ9KMiniGLStatus` go into the
   reserved padding. Existing field offsets never move.
2. New features (for example DMA-assisted submission or PL rasterizer
   features) are advertised as bit flags in `capabilities`.
3. Either side ignores a capability bit it does not recognize.
