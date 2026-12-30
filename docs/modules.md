# Firmware modules: runtime v2

MPEG-2, WebM and WebP are fixed-address `.ZZM` modules loaded on demand from
`ZZ9K/` on the SD card. A boot scan reads their headers; an installed file
does not make its image resident. MiniGL uses the v3 module format and
core-1 host described in [minigl-module.md](minigl-module.md).

The slot manifest in `ZZ9000_proto.sdk/ZZ9000OS/src/zzm_manifest.c` is shared
by the packer and loader. It assigns module ids, names, addresses and sizes.
Modules use runtime service tables rather than importing firmware ELF symbols,
so a module works with any firmware that accepts its ABI and module version.
This runtime is separate from the public mailbox service catalog and the
[SDK manifest helpers](../sdk/docs/zz9k-modules.md).

## Image and link recipe

A v2 image has a 256-byte `ZZM2` header containing:

- format and module-ABI versions, module id/version, name and fixed address;
- image and BSS sizes, init/fini entries and image SHA-256;
- up to four required services and four provided services;
- load policy, idle-unload timeout, memory class and one memory quota.

`zzm_format.h` defines the layout. A v2 header has one memory quota; the v3
header has separate resident and per-context quotas. The loader checks
header shape, ABI, the slot's minimum module version, exact file size, manifest
slot, required services and available quota, then verifies the image hash. A failure leaves the module
unavailable.

WebM needs module version 2 or later. Version 1 called fixed addresses in the
firmware build it was linked with, and with any other build it crashed core 1.
The firmware now reports such a file as `[ZZM] WEBM incompatible: ABI` on the
UART and does not run it: install the `WEBM.ZZM` from the firmware package. A
version 2 module also runs on earlier firmware with module ABI 2.

The packer reads little-endian ELF32 input. It rejects `SHT_REL`, `SHT_RELA`
and `SHT_RELR` sections and allocated sections outside the assigned slot.
The linker script is `util/zzm_module.ld`. The shared link recipe in
`ZZ9000_proto.sdk/ZZ9000OS/modules/module.mk` links `libzzm_rt.a` with
`-nostdlib`, fixed `ZZM_SLOT` and `ZZM_SLOT_SIZE` symbols and the module's
static dependencies.

The packer interface for v2 is:

```text
zzm_pack MODULE_ID MODULE_VERSION INPUT.elf OUTPUT.ZZM
```

The MPEG-2, WebM and WebP make fragments under `modules/` supply the slot and
module arguments. Build them from the firmware source tree with:

```bash
make -C ZZ9000_proto.sdk/ZZ9000OS modules
```

`util/check_zzm_conformance.sh` checks a linked module's entry, slot,
relocations and runtime symbols, and rejects any symbol taken from the
firmware ELF. See [BUILD.md](../BUILD.md) for the toolchain
and dependencies.

## Allocation and C runtime

`modules/libzzm_rt/zzm_rt.c` provides allocation, aligned allocation and C++
`new`/`delete` through the firmware memory service. Each allocation carries
the active owner, memory class and quota. Use `zzm_rt_set_context` to select
the session owner before allocating session resources. A module must not
substitute an untracked private heap or call the card pool directly.

Use `zzm_rt_log` for diagnostics. File and process syscall stubs such as
`_open`, `_read`, `_close`, `_lseek` and `_kill` return -1 with `errno` set
to `ENOSYS`; `_write` discards output and returns its length.
`_gettimeofday` and `clock` use the core service's monotonic clock, not an
Amiga wall clock.

Build C++ modules without exceptions or RTTI. The entry wrapper runs the
preinit and init arrays before module init; the exit wrapper calls module
fini and then the fini array in reverse. `__cxa_guard_*` is single-threaded.
`__cxa_atexit` does not register destructors, so code must not rely on it
for cleanup. Resource teardown belongs in the module's explicit fini and
session-close paths.

## Runtime services

`zzm_services_t` supplies `get_service`, `register_ops` and
`register_service`. Service tables start with `version` and `size`; check
the size before reading an appended callback.

| ID | Service | V2 request version | Operations |
| ---: | --- | --- | --- |
| 1 | core | 1 | log, monotonic time and fault reporting |
| 2 | memory | 1 | owner-tagged allocation, free and reallocation |
| 3 | cache | 1 | data-cache clean and instruction-cache invalidate |
| 4 | reclaim | 1 | release an owner's resources |
| 5 | jobs | reserved | no callable implementation |

The firmware accepts the v2 request version `1` for these service tables.
Versioned v3 requests use a packed `major.minor` value and require equal
major and a provider minor at least as large. The module-provided service
registry uses the registered service version as a minimum numeric version;
it is separate from the runtime's built-in service lookup.

MiniGL's additional service ids and table versions are in
[minigl-module.md](minigl-module.md#image-and-services). Modules have no
general-purpose job or thread service.

## Lifecycle, references and faults

The boot scan records each manifest slot as available, missing or rejected.
First use loads dependencies, verifies and copies the image, zeroes BSS,
synchronizes caches and calls init. Codec init binds `libzzm_rt` and
registers its typed operation table. MPEG-2 and WebM expose decoder glue;
WebP exposes its image operations. Their adapters select the current owner
before work is allocated.

Each load runs on core 1 as a series of short steps (open, one read-and-hash
chunk, BSS clear, cache maintenance, module init). Core 1 holds the
session-begin guard for the length of a step, with its interrupts masked. Core
0 serves the Zorro registers, RTG operations and the audio poll, so it never
waits for that guard. A session begin, a module lookup or a module acquire
that core 0 makes while the guard is held returns `SDK_TASK_IN_PROGRESS`
(65534) at once, before it touches any module state, and the Amiga side
retries as it does for any load in progress. A reference release that core 0
makes while the guard is held stays counted and is applied by the next
main-loop poll that gets the guard. It is applied only if the module is still
in the loaded lifetime it was made in: a release for a module that is not
loaded is dropped, and one still pending when the lifetime ends (unload,
fault, failed load, cancel, core-1 restart) is discarded, so it never takes a
reference from the next load of that module. Retries of an in-progress begin
are not logged; failures still are.

Defining `ZZM_LOAD_BENCH` enables a firmware-only load instrument that times
each load step on core 1 and keeps the longest step per module and phase. The
core-0 main loop prints it at most once a second, only when a maximum changed
and no voice session is open:

```
make -C ZZ9000_proto.sdk/ZZ9000OS EXTRA_CFLAGS='-DZZM_LOAD_BENCH'
```

```
ZZM-BENCH mod=MPEG2 open=12us read=1480us bss=210us dflush=380us iflush=95us init=251340us fail=0us steps=57 t=123456ms
```

`open` is the first step (storage check, quota, file open, and for v2 images
the dependency loads), `read` one 12 KiB read-and-hash chunk, `bss`, `dflush`
and `iflush` one 64 KiB clear, data-cache flush or instruction-cache
invalidate chunk, `init` the module's init call and `fail` the cleanup after a
failed load. `steps` counts every step recorded for the module and `t` is
milliseconds since boot.

`zzm_loader_acquire` increments the use count only after load succeeds.
`zzm_loader_release` decrements it. A v2 module with no references stays
loaded until its header's idle timeout expires; the packer writes a default
of 30 seconds. A new acquire cancels that idle interval. Unload unregisters
interfaces, calls fini, reclaims module allocations, poisons the slot with
ARM undefined instructions and releases dependency references.

Load and fault status is available through `zzm_loader_status` and
`SDK_OP_MODULE_STATUS`. States distinguish missing, available, loading, loaded,
load failure, fault, and rejection for ABI, hash, slot, service or capability.
Reasons distinguish file open/read, invalid image, init, storage contention,
dependency, cycle, quota and fault failures.

V3 release and reset ordering differ from the v2 idle path; see
[the MiniGL host contract](minigl-module.md#worker-unload-and-reset).

## Checking an update's data

`ZZFwUpdate` stages each chunk in the shared I/O buffer at board offset
0xA000. The USB proxy and `zzsd` use the same buffer for their own payloads,
so a chunk can be damaged before the firmware copies it. The firmware can
check each chunk, and at `CLOSE` every byte of the file, against a CRC-32
that the client sends. The protocol is described at the top of
[`fw_update.h`](../ZZ9000_proto.sdk/ZZ9000OS/src/fw_update.h).

To check support, write key 38 (`ZZ_CONFIG_KEY_FWUP_CRC`) as a 16-bit word to
`REG_ZZ_CONFIG_KEY` (0xE8). Read the value at 0xE8 and the presence flag at
0xEA. Both must be 1. Older firmware reports the key as absent and does not
check data, so a client sends no CRC to it.

The CRC is CRC-32/ISO-HDLC, the same as zlib's `crc32()` (the CRC of
`123456789` is `0xCBF43926`). Write it as two 16-bit writes before the
command it belongs to: the high word to `REG_ZZ_FWUP_CRC_HI` (0xAE), then the
low word to `REG_ZZ_FWUP_CRC_LO` (0xBE). The low write arms the value. Both
registers are write-only. The next `REG_ZZ_FWUP_CMD` write takes the armed
value; a later command never uses it, and an Amiga reset disarms it.

| Command | The armed CRC covers | On a mismatch |
| --- | --- | --- |
| `WRITE` | the `REG_ZZ_FWUP_LEN` bytes of the chunk, as the firmware copied them | Nothing is appended and the status is `FWUP_ERR_CRC` (0x0C). The transfer stays open: stage the chunk again and repeat the command. |
| `CLOSE` | every byte appended since `OPEN` | The temporary file is discarded as `ABORT` does, the target file is untouched, the status is `FWUP_ERR_CRC` and the transfer is closed. |
| `OPEN`, `ABORT`, `RESTORE` | nothing; the value is dropped | Not applicable. |

A command with no armed CRC runs unchecked, as on firmware without the key.
The check covers the bytes the firmware appended, not a read-back from the
SD card.

## Restarting the card after an update

`ZZFwUpdate` can replace `BOOT.bin` while the card runs. The new image takes
effect when the card restarts. If `ZZCardReboot` is available, run
`ZZCardReboot CHECK` to check the firmware currently running. If it reports
support, finish the update and wait for disk activity to stop before running
`ZZCardReboot`. It restarts the card, then cold-reboots the Amiga. If the
running firmware does not support the request, power-cycle the Amiga once
to activate the new image.

To check support, write key 37 (`ZZ_CONFIG_KEY_HOST_REBOOT`) as a 16-bit
word to `REG_ZZ_CONFIG_KEY` (0xE8). Read the value at 0xE8 and the presence
flag at 0xEA. Both must be 1. The key reports whether reboot is available
on the running card. Older firmware reports it as absent.

Software reboot is unavailable if the FPGA has advertised the card's
Zorro III Fast RAM since power-on, or the firmware cannot confirm that
the bitstream withheld it. Resetting the card would take that memory away
from the Amiga. In these cases the query returns 0 for both words, and
the card ignores reboot writes. Turning `fast_ram` off and doing an Amiga
warm reset does not clear this restriction. Power-cycle the Amiga after
the update instead.

Send two 16-bit writes to `REG_ZZ_HOST_REBOOT` (0xAC): `0xC0DE` to arm,
then `0xB007` to request the reset. A GO word alone has no effect. An
intervening value other than ARM or an Amiga reset clears a partial
sequence. The write handler only queues the reset; the main loop prints
`[boot] reboot requested by host`, gives pending SD work up to three
seconds to finish, and aborts any unfinished file push if storage is idle.
If the wait expires with work pending, the firmware logs the timeout and
continues with the reset. It allows 100 ms for the UART to drain, then
resets the Zynq PS. The BootROM and FSBL reload `BOOT.bin` and the bitstream.

Disable Amiga interrupts before sending the request and keep the waiting
code and stack in Amiga memory. Do not access the card after the request:
the FPGA does not answer Zorro until the Amiga resets and autoconfigures
the card again. `ZZCardReboot` waits using the native video beam counter,
then cold-reboots the Amiga.

After a restart the card waits for autoconfig while the Amiga still runs,
so the service loop normally prints `[reset] Amiga reset` when the Amiga's
reset follows. That pulse is short and can fall inside a long service
pass, such as the video mode change the Amiga's own reset causes. The card
was never configured before it, so the loop cannot infer it either. The
UART then shows `[reset] Amiga configured the card N ms into this session,
no reset sampled (longest watch gap M us)` instead. The boot already reset
the card's services, so nothing else happens. If no video mode is set in
the 90 s after a session starts (at boot, at a reset, or at that line),
the UART shows `[reset] no RTG mode set 90 s into this Amiga session` with
the number of register writes in that session and the last one, so a
missing RTG screen can be told apart from an Amiga that stopped talking
to the card.

## Reading the firmware build id

Two images of one firmware version can differ. The build id tells them
apart. `build_firmware.sh` takes it from `git rev-parse --short=12 HEAD`
and also records whether the tree had local changes. The firmware prints
both at boot in the line that starts
`[boot] build git=<id> dirty=<clean, dirty or unknown>`.

Four query-only keys report the same values to the Amiga. For each one,
write the key as a 16-bit word to `REG_ZZ_CONFIG_KEY` (0xE8), then read the
value at 0xE8 and the presence flag at 0xEA.

| Key | Name | Value |
| --- | --- | --- |
| 42 | `ZZ_CONFIG_KEY_BUILD_ID_HI` | Bits 47..32 of the build id |
| 43 | `ZZ_CONFIG_KEY_BUILD_ID_MID` | Bits 31..16 |
| 44 | `ZZ_CONFIG_KEY_BUILD_ID_LO` | Bits 15..0 |
| 45 | `ZZ_CONFIG_KEY_BUILD_DIRTY` | 0 = built from a clean tree, 1 = the tree had local changes |

The three id words are the 12 hex digits read as one 48-bit number: build
`e584154ba767` reads `0xe584`, `0x154b` and `0xa767`. Keys 42 to 44 are
present when the image was built with an id of exactly 12 hex digits. An
image built outside a git checkout, or with `make` run directly, has the id
`unknown`, and all three keys read value 0 with flag 0. Key 45 is present
when the build recorded `clean` or `dirty`, and reads value 0 with flag 0
otherwise. Older firmware reports all four keys as absent.

`zz9k-info` reads keys 42 to 45 and prints
`Firmware build:       e584154ba767`, with ` (modified)` appended when key
45 is present and reads 1. It prints no build line when any of keys 42 to
44 is absent.

## Detecting the burst scroll copy

An RTG driver can ask whether the firmware moves overlapping blits, such as
window scrolls, in 64-byte NEON bursts. Git build ids have no order, so they
cannot answer this. Write key 46 (`ZZ_CONFIG_KEY_SCROLL_COPY_PROFILE`) as a
16-bit word to `REG_ZZ_CONFIG_KEY` (0xE8), then read the value at 0xE8 and the
presence flag at 0xEA.

A present key with value 1 (`ZZ_SCROLL_COPY_PROFILE`) means that overlapping
`BlitRect` and `BlitRectNoMaskComplete` operations with the plain source
minterm use the burst copy, including the faster row ends and short rows of
[PR #511](https://github.com/BlitterStudio/ZZ9000-firmware/pull/511). The key
says nothing about 8-bit blits with a partial write mask or about other
minterms. It carries no timing data. Older firmware reports it as absent
(value 0, flag 0), including builds that have the burst copy but predate the
key.

## Reading and changing the RasterIX clock

Write key 47 (`ZZ9K_CFG_KEY_RASTERIX_CLOCK`) to 0xE8, then read the value
at 0xE8 and the presence flag at 0xEA. Use 16-bit accesses and keep the
three accesses together under `Forbid()` and `Permit()`. A zero flag means
the firmware or FPGA lacks clock control. Do not write the clock register
in that case.

Bit 0 of the value is 1 for Always on and 0 for Auto. Bit 1 is 1 while
the renderer sleeps. Bits 15:2 count wakes modulo 16384 since FPGA reset.
Reading status does not wake the renderer.

Write a 16-bit 0 (Auto) or 1 (Always on) at board offset 0x138
(`ZZ9K_REG_RASTERIX_CLOCK`) to switch modes without interrupting rendering.
This does not change the [saved setting](configuration.md).

## Reading and changing the ARM CPU clock

The card's ARM CPU uses Auto unless `ZZ9000.CFG` selects a fixed speed.
Write key 48 (`ZZ9K_CFG_KEY_CPU_CLOCK`) to 0xE8, then read the value at
0xE8 and the presence flag at 0xEA. Use 16-bit accesses and keep the three
accesses together under `Forbid()` and `Permit()`. A zero flag means the
firmware or platform lacks CPU clock control. Do not write the clock
register in that case.

The key reports the running card, with or without a `cpu_clock` line in
`ZZ9000.CFG`. Read it at every status refresh. Status polling does not count
as activity, so it does not keep Auto at the higher speed.

Read key 52 (`ZZ9K_CFG_KEY_CPU_OVERCLOCK`) the same way. Its flag is set on
firmware that reads [`cpu_overclock`](configuration.md#arm-cpu-overclock)
at cold boot. A non-zero value gives the working clock in MHz, even while
the CPU runs at a lower speed. If the key is absent or zero, the working
clock defaults to 667 MHz. Key 52 does not change with temperature.
Use key 48 to check the policy and low-speed states:

| Bits | Meaning |
|---|---|
| 1:0 | Policy: 0 Auto, 1 Performance, 2 Power saving |
| 2 | 1 while the CPU runs at 500 or 400 MHz, 0 at 667 MHz or above |
| 3 | 1 while the CPU runs at 400 MHz |
| 15:4 | Reserved; ignore them |

Read key 53 (`ZZ9K_CFG_KEY_CPU_THERMAL`) for the actual CPU speed and
[temperature limit](configuration.md#arm-cpu-temperature-limit) in one
sample. Bits 10:0 give MHz, including idle and the 500 MHz interval during
a PLL change. Ignore bits 13:11. Bits 15:14 give the ceiling if it reduces
the working clock: 0 none, 1 900 MHz, 2 667 MHz, 3 500 MHz. Auto keeps
this code while idle. Power saving reports zero. If key 53 is absent but
key 48 is present, use the low-speed bits and the working clock as before.

Auto uses the working clock up to the thermal ceiling while busy. It drops
to 500 MHz after 500 ms without work and to 400 MHz after 5 seconds in
total. It passes through 500 MHz when waking from 400 MHz. Performance
honours the same ceiling without the idle steps. Power saving keeps the
CPU at 500 MHz even under load.

The 400 MHz step needs a compatible clock setup on the board. Without one,
Auto uses 667 and 500 MHz only. If the PLL fails to lock while the firmware
is changing its frequency, the CPU stays at 500 MHz from the I/O PLL and
clock control is unavailable until the card restarts.

Graphics commands and SDK doorbells wake the CPU after the bus
acknowledgement. In Auto the firmware also checks the worker queue,
MiniGL progress, app allocations, audio, storage and USB activity
at millisecond intervals. A MiniGL packet counts as work until it ends,
however long the ARM draws it. An open ARM app keeps the CPU at full speed.
A burst of eight Ethernet frames sent or consumed in a 50 ms window
counts as work. Occasional packets can pass at the idle speed.
A change of the CPU clock source waits for both I²C buses to be idle.

Write a 16-bit 0 (`ZZ9K_CPU_CLOCK_AUTO`), 1 (`ZZ9K_CPU_CLOCK_PERFORMANCE`)
or 2 (`ZZ9K_CPU_CLOCK_POWERSAVE`) at board offset 0x13c
(`ZZ9K_REG_CPU_CLOCK`). The speed can take a moment to settle after a
write, so compare only bits 1:0 to confirm the change. A write does not
change the [saved setting](configuration.md) or the RasterIX clock.

The firmware's logical timer stays continuous through speed changes, so
elapsed times and timeouts do not depend on the current CPU speed.

## Fixed arena and codec slots

The [memory map](memory-map.md) reserves the module image arena separately
from card-pool working memory. Slots contain code, read-only data, data and
BSS. Decoded frames, reference pictures, bitstream windows and audio buffers
are owner-tagged allocations outside those slots.

The manifest assigns MPEG-2, WebM, WebP and MiniGL slots and reserves slots
for H.264, H.265, MP4 and AAC. A reserved slot does not imply an installed
codec implementation or a measured playback rate. The firmware build
includes module recipes for MPEG-2, WebM and WebP; MiniGL is built separately.

Codec source licences and notices do not clear patent obligations.
Distribution of H.264/H.265 support requires a release-specific legal and
patent review; this document makes no patent-clearance assertion.

