# Zorro III bus probe

The bus probe is an optional part of the Zorro III fabric that times the bus
cycles the card answers. It shows how much of a cycle the card takes and how
much the Amiga takes, without a logic analyser. Release bitstreams do not
contain it.

## Build a bitstream with the probe

Set `ZZ9000_BUS_PROBE=1` in the environment of `build_bitstream.ps1`,
`build_bitstream.sh` or `build_timing_sweep.ps1`. `zz9000_project.tcl` then
defines `ZORRO_BUS_PROBE` for `mntzorro.v` and prints
`INFO: ZORRO_BUS_PROBE set`. The define has no effect in a Zorro II build.

```powershell
$env:ZZ9000_BUS_PROBE = '1'
.\build_timing_sweep.ps1 -Variant zorro3-aga
```

A passing sweep updates `bootimage_work/variants/timing-qualification.json`.
Do not commit that record or the bitstream of a probe build.

## Registers

The registers are in the fabric's register window, which starts 0x1000 into
the board. All are 32 bits wide and read-only, except the control word.

| Offset | Name | Contents |
|---|---|---|
| 0x500 | capability | `0x5a425001` when the probe is present |
| 0x504 | control | Bits 15 to 0 are the control word. Bit 16 is set while a clear is running. |
| 0x508 | cycles | Cycles counted. Counting stops at 16,777,216. |
| 0x50c | gaps | Counted cycles that had the next cycle start less than 255 clocks after them |
| 0x510 | strobe sum | Clocks from /FCS to the first data strobe, summed over the counted cycles |
| 0x514 | DTACK sum | Clocks from /FCS to DTACK |
| 0x518 | low sum | Clocks /FCS was low |
| 0x51c | gap sum | Clocks from the end of a cycle to the next /FCS, over the cycles counted in `gaps` |
| 0x520 | minima | One byte each, from the top: strobe, DTACK, low, gap. 0xff before the first cycle. |
| 0x524 | maxima | The same four bytes |
| 0x800 to 0xbfc | histograms | Four histograms of 64 longwords |

A clock is 10 ns. The histograms are, in this order: /FCS low, /FCS to DTACK,
DTACK to the end of the cycle, and the gap. Bin `n` counts the cycles that
took `n` clocks, and bin 63 also takes every longer one.

Write the control word as 16 bits at offset 0x504:

| Bits | Name | Meaning |
|---|---|---|
| 0 | run | Count cycles |
| 1 | clear | Zero the counters and histograms. Reads back as 0. |
| 3 to 2 | class | 0 counts memory writes, 1 memory reads, 2 every cycle the card answers |
| 4 | gate | Write path: DTACK from the strobe pins |
| 6 | early | Write path: DTACK before the strobes |
| 11 to 8 | delay | Write path: DTACK later by this many clocks |

Memory means the board from offset 0x10000 up, and the Fast RAM board. The
registers and the Ethernet, USB and boot ROM windows below that are only
counted in class 2.

A cycle is counted when the next cycle starts, because its gap is part of the
record. The write that stops the probe therefore counts the last cycle of a
run. A clear takes 256 clocks, and the write that clears the probe is never
counted. Cycles that end while a clear is running are not counted either.

## How the times relate to the pins

The probe uses the signals as the bus state machine sees them. /FCS, the data
strobes and DOE pass two synchroniser stages, so they arrive two clocks after
the pin. DTACK is taken from the register that drives the pin, one clock
after it changes, and only while DOE is high, because DOE gates DTACK at the
pin.

Times between two bus inputs are therefore exact to one clock: the strobe
time, /FCS low and the gap. /FCS to DTACK reads about 15 ns shorter than at
the pins, and DTACK to the end of the cycle about 15 ns longer.

The `gate` and `early` write paths are the exception. Their DTACK at the pin
follows a bus input: the strobes on `gate`, DOE on `early`, because the DTACK
register is set before DOE rises. The probe sees both two clocks late like
/FCS, so both DTACK figures are then exact to one clock.

## Experimental write paths

A bitstream has two paths for a write to card memory, and the firmware
selects one of them; see
[Zorro III write path](configuration.md#zorro-iii-write-path). The `fastest`
level there adds the early write and the read-ahead line of a release build to
the fast path. The fast path
waits for a data strobe and one more clock, hands the write to the AXI port,
and asserts DTACK in that same clock. The safe path waits one clock more
before it reads the strobes, and asserts DTACK when the AXI port has taken
the write. A longword's two strobe pairs may therefore arrive up to one
clock apart on the fast path and up to two on the safe path; further apart,
the later pair's bytes are not written. The bench
`test/zorro_order/write_path_tb.sv` measures a mean of
89 ns from /FCS to DTACK at the pins on the fast path and 109 ns on the safe
path, with a master that asserts DOE 40 ns and its strobes 45 ns after /FCS
and an AXI port that takes a write at once.

The control word can change the path for measurements:

- `gate` drives DTACK at the pin straight from the data strobe pins, without
  a clock, once the address is decoded and the AXI port can take a write. In
  the bench DTACK comes with the strobes.
- `early` asserts DTACK as soon as the address is decoded, when the AXI port
  can take a write. DOE gates it at the pin, so the master has it before its
  strobes.
- `delay` holds DTACK back on the fast path. A sweep over it shows the step
  at which the Amiga samples DTACK. It does nothing on the safe path.

On `gate` and `early` the master can end the cycle before the card has seen
the strobes. The card then takes the data at the first strobe and posts it
one clock later, even if /FCS is high again by then.

`gate` and `early` replace whichever path the firmware selected. These paths
are for measurement on one machine. They have not been tested against other
bus controllers. An Amiga reset clears the control word, which puts the
firmware's path back.

## Use it from the Amiga

`test/bus_probe/zz9k-busprobe.c` controls the probe and prints its figures:

```sh
m68k-amigaos-gcc -O2 -m68020 -noixemul -o zz9k-busprobe test/bus_probe/zz9k-busprobe.c
```

```text
zz9k-busprobe arm w            ; clear, then count memory writes
GLBench TEST=mem.card.write    ; or any other program that writes to the card
zz9k-busprobe report           ; stop counting and print
```

`arm` takes `w`, `r` or `a` for the class, followed by any of the path words
`gate`, `early` and `delay=N`. `path` sets the write path without
counting, and `zz9k-busprobe path` alone puts the firmware's path back. `report`
prints the mean, minimum and maximum of each time in nanoseconds, the mean
cycle with the transfer rate it gives at four bytes a cycle, and the bins of
each histogram that are not empty.

`zz9k-busprobe verify` checks a write path for lost or misplaced data. It
allocates an off-screen Picasso96 bitmap on the card, writes 64 KB as
longwords, as bytes in both directions, as words at even and odd addresses,
as longwords at every address modulo 4 and as a byte, a word and a longword
in turn, and reads every byte back after each pass. Set the path first, with
`arm` or `path`. It needs a Picasso96 Workbench. It needs no probe: on a
release bitstream it checks the path the firmware selected, and prints which
one that is. On a probe bitstream it also prints a `gate`, `early` or `delay`
setting that is in effect, because those replace or delay the firmware's
path; clear them with `zz9k-busprobe path` before comparing safe and fast.

`zz9k-busprobe mode` prints the firmware's level, and `zz9k-busprobe mode
safe`, `mode fast` or `mode fastest` sets it until the next cold boot. It
needs no probe either. With both, the levels can be compared on one machine
without a restart:

```text
zz9k-busprobe mode safe
zz9k-busprobe verify
zz9k-busprobe mode fast
zz9k-busprobe verify
```

## Set the parts of a level one by one

For measurements, a 16-bit write of `0x8000` plus the bits below to board
offset `0x140` (`REG_ZZ_Z3_WRITE`) sets the three switches of the fabric as
given. It needs no probe, but a bitstream with the early write; other
bitstreams ignore it, as they ignore a value with any other bit set.

| Bit | Switches on |
|---|---|
| 1 | the fast write path |
| 2 | the early write: DTACK before the data strobes for card memory |
| 4 | the read-ahead line for card memory |

The level query (`ZZ_CONFIG_KEY_Z3_WRITE`) then reports 1 when bit 1 is set
and 0 otherwise. A write of a level, or a cold boot, replaces the setting.

`zz9k-busprobe poke offset value` writes a 16-bit word to a board register,
both numbers in hexadecimal. The fast path with the read-ahead line and
without the early write:

```text
zz9k-busprobe poke 140 8005
```

## Time a register access

`zz9k-busprobe latency [n [max_gap_us [r]]]` times how long the firmware takes
to answer a register access, which is part of every accelerated Picasso96
call. It makes `n` accesses (2000 without the argument) under `Forbid()`, each
after a random pause of up to `max_gap_us` microseconds (300), and prints the
mean, the shortest and the longest time and a histogram, in microseconds. An
access is a 16-bit write of 0 to board offset `0xFC`, or with `r` a 16-bit
read of offset `0xC0`. It needs no probe.

`test/bus_probe/zz9k-gfxbench.c` times whole graphics.library calls; see
[Check and measure](async-blit.md#check-and-measure).

## Bench

`test/zorro_order/run_verilator.sh` builds `bus_probe_tb` with the define. It
compares every counter and histogram with the times it takes at the pins,
checks that each write path delivers every write once with its address, data
and strobes, also when the master ends the cycle after the shortest strobe,
and that an Amiga reset clears the control word. It also checks the fast
path's fabric reset rule: a write that the reset takes after its DTACK and
before its AXI handshake is posted again when the reset ends.

`bus_speed_tb` covers the early write and the read-ahead line of a release
build. Every write must reach DDR once and in order, the early DTACK must come
only while the write port is free, the shortest data strobes it takes are
30 ns, and no read may be answered with data older than the read-ahead line
allows. At the pins, with DOE 10 to 100 ns after /FCS, read data must be driven
for 10 ns or more before DTACK and DTACK must then last 60 ns or more; the
bench also records that an Amiga reset which acts after an early DTACK and
before that write is posted drops the whole write, never a part of it.

`write_path_tb` covers the two paths of a release build, without the define.
On either path every write must reach DDR once and in order. A safe write
must not get its DTACK before the AXI port has taken it, and a fast write
must not wait for that. The bench also stalls the two AXI write channels,
together and one at a time, resets the fabric with a write pending or half
taken, drives the strobe pairs apart, changes the path around a cycle, and
changes all of it at random under a stream of writes. With `REFERENCE_RTL`
set to a copy of `mntzorro.v` from before the fast path, the script runs the
safe part against that copy as well and compares when each write got its
DTACK and when DDR took it.

`write_path_tb` and `bus_speed_tb` run their cases a second time on the Zorro
III Fast RAM board, with both boards configured through autoconfig on the
pins. They also alternate between the two boards, reach the ends of both
windows, and run Fast RAM traffic made of 68040/68060 cache line fills, single
writes and byte and word accesses.
