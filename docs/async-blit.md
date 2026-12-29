# Drawing after the acknowledge

A blit written to `REG_ZZ_BLITTER_DMA_OP` is normally drawn before the card
acknowledges the register write, so the 68k waits while the ARM draws. With
`REG_ZZ_BLITTER_ASYNC` on, the card acknowledges fills, copies, inverts and
lines first and draws them afterwards, and the 68k prepares its next call in
the meantime. A driver that turns this on has to wait for the card before the
68k touches a bitmap; see [What a driver must do](#what-a-driver-must-do).

## Register

Board offset `0x144`, on Zorro II and Zorro III.

| Access | Effect |
|---|---|
| write 16-bit `1` | On. |
| write 16-bit `0` | Off. |
| write 16-bit, other values | The setting stays. |
| read 32-bit | Returns `0x42410000` plus `1` (on) or `0` (off). |

Every access draws whatever is queued before the card answers it.

The upper word, `0x4241`, tells a driver that the firmware has the register.
Firmware without it reads 0 there and ignores the writes. Zorro II reads the
value as two words, `0x4241` at `0x144` and the state at `0x146`.

The setting is off after power-up and after an Amiga reset.

## Queued operations

These operations of the GFXData mailbox are queued:

- `OP_FILLRECT`
- `OP_COPYRECT`
- `OP_COPYRECT_NOMASK`
- `OP_INVERTRECT`
- `OP_DRAWLINE`

The firmware copies the head of `struct GFXData`, everything before `clut1`,
before it acknowledges the write, so the driver may fill in the next
descriptor at once. The queue holds eight operations. A queued operation that
arrives while it is full is acknowledged after the oldest one has been drawn.
Every other operation, the older register blits such as `REG_ZZ_FILLRECT`
included, is drawn before its acknowledge.

## Zorro III command batches

A driver can send the five queued operations through eight slots in card
memory. The ARM checks the slots on each pass through its service loop,
including when the host is idle. A single draw needs no further call.
After every eighth command the driver writes one register to make sure
the ARM has taken the commands before the driver reuses the slots.

`REG_ZZ_BLITTER_BATCH` is at board offset `0x148`. Use it only after
turning on `REG_ZZ_BLITTER_ASYNC` and reading back `0x42410001`.

| Access | Effect |
|---|---|
| Read 32 bits | `0x5A420100` if available, `0x5A420101` if active. Any other value means use the ordinary mailbox. |
| Write 16-bit `0xB101` | Start or restart a batch session. The card finishes previous draws, clears the slots and expects sequence 1. Read back the active value before using the slots. |
| Write 16-bit `0` | Wait until the card has taken the published commands. Drawing may still be in progress. |

The slots start `0x1000` bytes past the Zorro III `GFXData` address in
the reserved scratch area. Slot `((sequence - 1) & 7)` starts at that
index times 64 bytes. Increment the sequence modulo 256 after each
command, including the step from 255 to 0.

### Slot format

Use one aligned big-endian 32-bit store per word. A Zorro III store can
finish on the bus before the data reaches memory. The card can therefore
see the tag before some of the data. To avoid a read back on every command,
set bit 31 of each payload word to mark it ready. Move the original bit
into the tag, even for signed coordinates and pen values.

The table gives the payload **before** moving bit 31. Pairs are high half
first. Field names refer to the ordinary `GFXData` mailbox.

| Word | Used by | Value |
|---|---|---|
| 0, 1 | All | `x[0]:x[1]`, `y[0]:y[1]` |
| 2 | Fill, line | `rgb[0]` |
| 2, 3 | Both copies | `x[2]:y[2]`, source offset |
| 3 | Line | `rgb[1]` |
| 4, 5 | Line | `user[0]:user[1]`, `user[2]:user[3]` |
| 6 | Line | Four bytes: zero, draw mode, pattern offset, padding |
| 7, 8 | New target | Destination offset, destination pitch and source pitch in longwords |

The first command in each slot must supply words 7 and 8. The card
remembers those values separately for each slot. Omit both words when
the same slot already has the destination offset and pitches you need.
Only `OP_COPYRECT_NOMASK` needs the source pitch.

Write the tag last, at byte offset 60:

| Bits | Value |
|---|---|
| 31:24 | Sequence number |
| 23 | 1 if words 7 and 8 are present |
| 22:20 | Original bit 31 of words 8, 7 and 6 respectively |
| 19:16 | Opcode |
| 15:10 | Original bit 31 of words 5 through 0 respectively |
| 9:8 | Colour mode |
| 7:0 | Minterm for `OP_COPYRECT_NOMASK`, plane mask otherwise |

Write each required word exactly once. The card stops at the first missing
sequence or payload word. Once it has a whole command it copies it into
the queue and clears the ready bits. The write of `0` to `0x148` waits
for those clears before returning the slots to the driver. Never reuse
a slot before that write returns.

A read of `0x144` still waits for drawing to finish, including a partial
batch. It does not restart the sequence. To stop using batches, finish
outstanding work and return to the mailbox. An Amiga reset ends the
session. Zorro II and older firmware use the ordinary mailbox or
register path.

## Order

Operations are drawn in the order they were written. The queue is empty before
the firmware handles a register read, a write other than a queued operation
or batch kick, an SDK mailbox request or doorbell, or an Amiga reset. A
reset therefore draws into the bitmaps of the session that queued the
operations, then turns the setting off.

The SDK can pick up a framebuffer request between two checks of the
Zorro bus. After reading the request tail, it checks the batch slots
again and finishes the published draws before serving those requests.

The firmware's own periodic work follows the same rule where it touches a
bitmap. Before it hands the desktop to the video overlay compositor, and before
it copies a finished animation frame into the overlay's source bitmap, it draws
everything queued, even when the Amiga is already asking for the next thing.

A register read is answered with the state after the drawing. When something
had to be drawn first, the firmware samples the vertical blank bit again, so
`REG_ZZ_VBLANK_STATUS` and `REG_ZZ_AAR_SCANOUT_BLANK` describe the moment of
the answer.

Core 1 can take MiniGL command packets from card memory without a register
write. The firmware does not order those against the queue.

## What a driver must do

Count a batched operation as outstanding when publishing its tag, even
when it needs no register write. A completed batch write only permits
slot reuse. It does not grant CPU access to the pixels.

The 68k reaches card memory without the ARM, so the queue cannot order its
accesses. While the setting is on, read `0x144` before the 68k reads or writes
bitmap memory itself, or gives that memory another use. In a Picasso96 driver
this read belongs in `WaitBlitter`. The same holds for anything else that
accesses a bitmap without asking the firmware.

## Check and measure

`test/bus_probe/zz9k-gfxbench.c` is the Amiga tool for both:

```sh
m68k-amigaos-gcc -O2 -m68020 -noixemul -o zz9k-gfxbench test/bus_probe/zz9k-gfxbench.c
```

`zz9k-gfxbench check [rounds]` opens a 640x480 screen in 8 bit and draws
fills, inverts, copies, lines and templates in random bursts (400 rounds
without the argument). The moment a large call returns it reads the corners of
what the call drew, or writes them with the bitmap locked, and it compares the
whole screen with what the calls must have drawn every few rounds. A pixel
read before the card has drawn it, or a pixel the 68k wrote that a late fill
then covers, is a difference; the tool prints it and returns 5.

A check like this has to be seen failing once on the machine it runs on. Turn
the setting on under a driver that does not wait, and the first round reports
differences:

```text
zz9k-busprobe poke 144 1
zz9k-gfxbench check
zz9k-busprobe poke 144 0
```

`zz9k-gfxbench [depth] [test...]` prints the time of single calls in
microseconds, at 8 (the default), 16 or 32 bit. The tests are `rect1`,
`rectn`, `rect100`, `rect400`, `hline`, `text1`, `text`, `text60`, `tmpl`,
`blt64`, `scroll` and `chunky`; without a name it runs all of them.

The firmware can report how much of that time the ARM spent drawing. A 16-bit
write of `0x5354` to board offset `0xFE` (`REG_ZZ_DEBUG_TIMER`) clears and
starts counters for every blitter operation, and `0x5355` stops them and
prints one line per operation on the serial console: the calls, the mean and
the longest time in microseconds, and the mean rectangle size.

```text
zz9k-busprobe poke fe 5354
zz9k-gfxbench rect100
zz9k-busprobe poke fe 5355
```

With batching active (`0x148` reads `0x5A420101`), run `zz9k-gfxbench check 32`
to check for drawing errors, then `zz9k-gfxbench 8 rectn` to time a burst.
Compare with a driver that supports the queue but not batching. The counters
above count operations drawn, not writes to the batch register.

Text recorders and other programs that patch graphics.library add their own
time to every call. Measure without them.
