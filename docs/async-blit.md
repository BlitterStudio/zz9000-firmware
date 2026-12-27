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

## Order

Operations are drawn in the order they were written. The queue is empty before
the firmware handles anything else from the Amiga: a register read, any other
register write, an SDK mailbox request or doorbell, and an Amiga reset. A
reset therefore draws into the bitmaps of the session that queued the
operations, then turns the setting off.

Core 1 can take MiniGL command packets from card memory without a register
write. The firmware does not order those against the queue.

## What a driver must do

The 68k reaches card memory without the ARM, so the queue cannot order its
accesses. While the setting is on, read `0x144` before the 68k reads or writes
bitmap memory itself, or gives that memory another use. In a Picasso96 driver
this read belongs in `WaitBlitter`. The same holds for anything else that
accesses a bitmap without asking the firmware.
