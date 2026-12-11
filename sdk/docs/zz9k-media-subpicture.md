# Subpictures in a media session

A media session can draw DVD subtitles and menu highlights into the pictures it
presents. The player sends the card the subpicture units it reads from the
disc, a colour table and the highlight rectangle of the current menu button.
The card decodes each unit once, scales it to the output, and blends it into
every picture it presents, on the overlay and in the shared-buffer output
([zz9k-media-output.md](zz9k-media-output.md)). The player sends one command
whenever something changes and nothing per picture. A session that never
sends a subpicture command presents its pictures as it would without the
layer, and its replies carry none of the subpicture flags.

In issue 348, luvwagn asked for the layer for Ambiance. Such a player walks
the Program Stream itself for the NAV packs and the subpicture packets. The
card takes subpictures from the host only.

Timing, audio and the decode loop are the ones of the media session described
in [zz9k-library.md](zz9k-library.md#streaming-video-sessions).

## Discovery

The video service flags word has no free bit. Firmware that has the layer lists
17 opcodes: `opcode_count >= ZZ9K_VIDEO_OPCODE_COUNT_SUBPICTURE` means
`ZZ9K_OP_MEDIA_SESSION_SUBPICTURE` (`0x0b0f`) and
`ZZ9K_OP_MEDIA_SESSION_REFRESH` (`0x0b10`) exist.
`zz9k_video_subpicture_available()` in `zz9k/host.h` tests it. Firmware
without them answers both opcodes with `ZZ9K_STATUS_UNSUPPORTED`.

Status page 7 (`ZZ9K_MEDIA_STATUS_SUBPICTURE`) reports in `value[3]` the
sources, formats and flags the firmware accepts. The page reads all zero,
mask included, until a CONFIG has turned the layer on, so the mask is
available after CONFIG. `ZZ9KMediaSubpictureSupport` names the bits:

| Bit | Meaning | This firmware |
| --- | --- | --- |
| 0 | `SOURCE_STREAM` | Clear |
| 1 | `SOURCE_HOST` | Set |
| 8 | `FORMAT_DVD_SPU` | Set |
| 9 | `FORMAT_INDEX8` | Set |
| 16 | `FORCED_ONLY` | Set |
| 17 | `HOLD_LAST` | Set |
| 18 | `FILTER` | Set |

With the bits set above, `value[3]` reads `0x70302`. A CONFIG that asks for a
clear bit answers `ZZ9K_STATUS_UNSUPPORTED`; on this firmware that is source
`STREAM` only.

## Calls

All calls take the session id of `zz9k_media_session_begin()`. The session may
use either output. The layer belongs to the session: it is gone when the
session closes.

1. `zz9k_media_session_subpicture_config()` (`ZZ9K_OP_MEDIA_SESSION_SUBPICTURE`
   with the `CONFIG` command) once after BEGIN, and again whenever a flag or
   the raster changes. Every other command answers `ZZ9K_STATUS_BAD_REQUEST`
   until a CONFIG with source `HOST` has succeeded. A session id the card does
   not know answers `ZZ9K_STATUS_BAD_HANDLE`.
2. `zz9k_media_session_subpicture_clut()`, `_unit()`, `_highlight()` and
   `_clear()` as the disc changes.
3. DECODE and PRESENT as for any session. The reply to PRESENT has
   `ZZ9K_MEDIA_SESSION_RESULT_SUBPICTURE_SHOWN` when the picture carries the
   layer. The reply to DECODE has `ZZ9K_MEDIA_SESSION_RESULT_SUBPICTURE_PTS_JUMP`
   when the picture's time does not follow the previous one's.
4. `zz9k_media_session_refresh()` (`ZZ9K_OP_MEDIA_SESSION_REFRESH`) to draw the
   last presented picture again with the current layer, for stills.

Each call returns `ZZ9K_STATUS_OK` or a status:

| Status | When |
| --- | --- |
| `ZZ9K_STATUS_BAD_REQUEST` | A malformed command or unit, a command before CONFIG, a reserved word that is not zero, a fragment at the wrong offset |
| `ZZ9K_STATUS_UNSUPPORTED` | CONFIG with source `STREAM` |
| `ZZ9K_STATUS_BAD_HANDLE` | Unknown session, or a buffer handle the card does not know |
| `ZZ9K_STATUS_NO_MEMORY` | No room for a unit block, on its first fragment |
| `ZZ9K_STATUS_BUSY` | The CLUT or highlight timeline is full, or the unit queue has no slot for a new unit |

When the card returns `ZZ9K_STATUS_BUSY` for SUBPICTURE, the raw mailbox reply
carries `ZZ9K_MEDIA_SESSION_RESULT_BACKPRESSURE`. The SDK wrappers return that
status and leave `result` zeroed, as they do for DECODE and WRITE. SDK callers
should check the return status for BUSY.

The request builders refuse the malformed descriptors they can recognise
without the card (an inverted rectangle, a PTS with bits above bit 32 set, a
fragment longer than 64 KiB, a fragment that ends beyond the unit's size, a
CLUT offset that is not a multiple of 4) with `ZZ9K_STATUS_BAD_REQUEST`, and
the call never leaves the host.

```c
ZZ9KMediaSubpictureConfigDesc config = {0};

config.session = session;
config.source = ZZ9K_MEDIA_SUBPICTURE_SOURCE_HOST;
config.flags = ZZ9K_MEDIA_SUBPICTURE_HOLD_LAST;
config.raster_width = 720;
config.raster_height = 480;
status = zz9k_media_session_subpicture_config(ctx, &config, &result);
```

## The SUBPICTURE payload

The payload is 48 bytes of big-endian words: `session`, `command` and ten
argument words `arg0` to `arg9`. Unused argument words must be 0; the card
answers `ZZ9K_STATUS_BAD_REQUEST` otherwise. `ZZ9KMediaSessionSubpicturePayload`
in `zz9k/abi.h` is the layout, and the descriptor structs next to it are what
the host calls take. A time is two words: `hi`, whose bit 0 is PTS bit 32 and
whose other bits must be 0, then `lo`.

| Command | Value | Words |
| --- | ---: | --- |
| CONFIG | 1 | `arg0` source, `arg1` stream id, `arg2` flags, `arg3` raster |
| CLUT | 2 | `arg0` buffer handle, `arg1` buffer offset, `arg2` start hi, `arg3` start lo |
| HIGHLIGHT | 3 | `arg0` x range, `arg1` y range, `arg2` colcon, `arg3` start hi, `arg4` start lo, `arg5` end hi, `arg6` end lo, `arg7` flags |
| UNIT | 4 | `arg0` buffer handle, `arg1` buffer offset, `arg2` fragment length, `arg3` format, `arg4` PTS hi, `arg5` PTS lo, `arg6` INDEX8 x and y, `arg7` INDEX8 width and height, `arg8` unit offset, `arg9` flags |
| CLEAR | 5 | None |

REFRESH uses the session command payload (`ZZ9KMediaSessionCommandPayload`)
with `value` and `flags` zero.

### CONFIG

`arg0` is the source: 0 (off) drops everything the layer holds, 2 (`HOST`)
turns it on. Source 1 (`STREAM`) answers `ZZ9K_STATUS_UNSUPPORTED`. `arg1` is
carried for the stream source and ignored for `HOST`.

`arg2` holds the flags:

| Flag | Meaning |
| --- | --- |
| `ZZ9K_MEDIA_SUBPICTURE_FORCED_ONLY` | Show only DVD_SPU units whose display starts with a forced start (FSTA_DSP). INDEX8 units are not filtered. Switching it takes effect for units already queued. |
| `ZZ9K_MEDIA_SUBPICTURE_HOLD_LAST` | Keep an unblended copy of each presented picture, for REFRESH. |
| `ZZ9K_MEDIA_SUBPICTURE_FILTER` | Scale the layer from the raster to the output by area averaging instead of nearest pixel. See [Filtered scaling](#filtered-scaling). A layer shown at the raster's own size on both axes looks the same either way. |

`arg3` is the raster `(width << 16) | height`, the plane that unit and
highlight coordinates live in. The card scales the layer from the raster to
the size of the picture at each output. Both halves are 0 or both are not.
0 means the coded size the session was begun with. The card cannot tell a
352x288 DVD from a 352x288 file, so it does not guess: a DVD player sets 720x480
or 720x576 whatever the width of the video, and a player drawing its own INDEX8
controls over any video can leave it 0.

CONFIG may be sent again at any time. It changes the flags at once, and it
replaces them as a set: a CONFIG without `FILTER` turns filtering off, as one
without `HOLD_LAST` stops holding. A different raster drops the queued units
and the unit being received, because units are checked against the raster when
they arrive; the CLUT and highlight timelines stay. Clearing `HOLD_LAST` frees
the held copy. A CONFIG with source 0 drops the units, the CLUT and highlight
timelines, the counters, the held copy and the `FILTER` flag. A `FILTER`
change shows on the pictures the card resolves after the CONFIG; see
[Presenting](#presenting).

### CLUT

The buffer holds 16 big-endian words `0x00YYCrCb`, 64 bytes at `buffer_offset`
(a multiple of 4). The card copies them during the call, so the buffer can be
reused as soon as the call returns. A DVD unit's colour nibbles pick entries of
the CLUT in force at each picture, so a CLUT that takes effect recolours units
already queued.

Until a CLUT has started, the layer uses a grey ramp: entry `i` is `Y = 16 + i
* 219 / 15`, `Cb = Cr = 128`. The timeline keeps one active CLUT and two
waiting ones; a timed start that finds both waiting slots used answers
`ZZ9K_STATUS_BUSY`.

### HIGHLIGHT

`arg0` is `(x_start << 16) | x_end` and `arg1` is `(y_start << 16) | y_end`, on
the raster, edges included. `x_start` and `y_start` must not exceed `x_end` and
`y_end`. `colcon` is the 32-bit `btn_coli` word of a PCI button: four colour
nibbles in bits 31 to 16 and four contrast nibbles in bits 15 to 0. The nibble
for pixel value `v` of a unit sits at bits `4 * v` of each half, so pixel value
0 (the background) is the lowest nibble, then the pattern, emphasis 1 and
emphasis 2. A colour nibble picks an entry of the CLUT.

Inside the rectangle, the pixels of the selected DVD_SPU unit take the
highlight's colours and contrasts instead of the unit's, background pixels
included. Outside it the unit is unchanged. The highlight recolours pixels, so
it draws only over the display area of a unit that is selected for the picture.
A highlight without a DVD_SPU unit under it draws nothing and does not make the
picture count as carrying the layer. INDEX8 units are not affected by a
highlight.

The highlight is on from its start time until its end time. An end of all ones
means until replaced. Flag `ZZ9K_MEDIA_SUBPICTURE_HIGHLIGHT_OFF` (1) removes the
active highlight and every waiting one at once; the rectangle, colcon and times
are then ignored. The timeline keeps one active highlight and four waiting
ones; a timed start that finds all four waiting slots used answers
`ZZ9K_STATUS_BUSY`.

### UNIT

A unit is the picture data of one subpicture. `format` is 1 (`DVD_SPU`) or 2
(`INDEX8`). `pts` is the unit's start time; the display delays of a DVD_SPU
unit count from it. The card copies each fragment during the call. Flag
`ZZ9K_MEDIA_SUBPICTURE_UNIT_REPLACE` (1) drops the queued units when the last
fragment arrives and queues this one in their place; the old queue stays and
keeps showing until then.

`DVD_SPU` is one complete SPU unit as it comes from the disc. Its first word is its
size, which is also the number of bytes the card waits for, and it is at most
64 KiB. The words for the INDEX8 area (`arg6`, `arg7`) must be 0.

`INDEX8` is `width * height` bytes of packed rows, one palette index per byte,
followed by a palette of 256 big-endian words `0xAARRGGBB`: `width * height +
1024` bytes. Alpha 0 is transparent and 255 is opaque. `arg6` and `arg7` give
the area on the raster, which must lie inside it, and the size must not be 0.
INDEX8 rows are packed: there is no pitch word.

The card reads the format, time, area and flags from the first fragment of a
unit and ignores them on the fragments after it. See [Fragments](#fragments).

### CLEAR

CLEAR drops the queued units, the unit being received, the waiting CLUTs and
every highlight. It keeps CONFIG, the active CLUT and the held copy. The card
never clears anything by itself, not on a discontinuity and not on a rebase: a
highlight sent for a new menu before its first picture decodes must survive.
Clearing is the player's job, with CLEAR or a new session.

## Timing

Every time in these commands is raw 33-bit stream PTS, as the player reads it
from the PES headers and the PCI. It is not the session's rebased `video_pts`.
The card compares it with the raw PTS of the picture being presented: the
picture's own PTS, or for a picture without one the previous raw PTS plus the
previous picture's display duration. A time has been reached when the picture's
PTS minus it, modulo 2^33, is below 2^32, so a unit that starts at
`0x1FFFFFF00` is on a picture at `0x000000100`.

Until a picture with a PTS has been decoded the raw time is unknown: page 7
reports `PTS_UNKNOWN`, timed entries are not selected, and entries with an
all-ones start show.

An all-ones start (`hi` and `lo` both `0xFFFFFFFF`) means the next picture
presented. It starts at the next PRESENT or REFRESH the card accepts, and that
picture's PTS becomes the entry's start time (and for a DVD_SPU unit the base of
its delays). When no raw time is known the entry starts with an unknown time,
counts as started, and loses to every timed entry. The kinds differ in what
else the all-ones start does:

| Kind | All-ones start |
| --- | --- |
| UNIT | Does not drop queued units; the replace flag does that. It still starts at the next picture when `FORCED_ONLY` hides it. |
| CLUT | Drops the waiting CLUTs, then waits for the next picture. |
| HIGHLIGHT | Drops the waiting highlights, then waits for the next picture. |

For each picture the card picks, per kind, the entry that has started with the
latest start. A later arrival wins a tie. A highlight also must not have ended.
An all-ones end never ends. A CLUT that has started stays in force until a
later one replaces it.

### Display delays

A DVD_SPU unit is split into display states, one per display control sequence.
A state starts `delay * 1024` ticks of the 90 kHz clock after the unit's start,
as on the disc, and lasts until the next state. A picture shows the last state
whose delay has been reached, if that state is on (STA_DSP or FSTA_DSP) and not
off (STP_DSP). A unit with an STP_DSP after 176 delay units stops at
`180224` ticks after its start; with a start of 1000, pictures at 900, 1000 and
181224 show nothing, the unit, and nothing. The picture at the stop time itself
is already without the unit.

The card honours FSTA_DSP, STA_DSP, STP_DSP, SET_COLOR, SET_CONTR, SET_DAREA,
SET_DSPXA and CMD_END across all control sequences of the unit; SET_COLOR,
SET_CONTR, SET_DAREA and SET_DSPXA carry over from earlier sequences. CHG_COLCON
is skipped: the unit parses and shows with the colours of its SET_COLOR and
SET_CONTR, and it counts in the units dropped of page 7. A unit is forced when
the first display start it contains is FSTA_DSP.

A unit that does not parse answers `ZZ9K_STATUS_BAD_REQUEST` and leaves the
queue as it was. The card refuses a size word below 6 or above the bytes sent,
a table or offset outside the unit, a next offset that does not rise (the last
sequence points at itself), more than 32 control sequences, a truncated or
unknown command, a sequence without CMD_END, a display area outside the raster
or larger than 720x576, a field offset outside the unit, and a state that is on
without SET_DAREA and SET_DSPXA. Run-length data that ends early or does not
fill its rows parses, and the unit then draws nothing; page 7 does not report
it.

An INDEX8 unit has one state that is on from its start. It has no stop time: it
stays until a later-starting unit takes over, the replace flag, CLEAR or the end
of the session.

### Units that take over

A unit is superseded when a later-starting unit has been shown on a picture. A
superseded unit stays queued but does not show again until a presented picture's
PTS lies before the unit's own start, which is what a menu that loops back
does. A unit without STP_DSP therefore does not reappear when the unit that
replaced it stops. A unit whose last state is off stays queued after its stop
time as well, so a looping menu keeps its next pass.

## Fragments

A unit may be sent in pieces. The first fragment has `unit_offset` 0. Each
next fragment has `unit_offset` equal to the bytes already received, and the
card tries to queue the unit when the last byte arrives. A DVD_SPU unit's size comes
from its first word, so the first fragment must hold at least two bytes. An
INDEX8 unit is complete at `width * height + 1024` bytes.

A fragment carries at most 64 KiB (`ZZ9K_MEDIA_SUBPICTURE_FRAGMENT_MAX`). On
Zorro II the host can write only into a host-window buffer, 16 KiB on the
current layouts and shared with every other client (see
[zz9k-zorro2-services.md](zz9k-zorro2-services.md)), so a unit larger than the
free window is sent as several UNIT commands with the same fields and rising
`unit_offset`. The card copies each fragment during the call, so one window
buffer serves every fragment. A 40 KiB unit through a 16 KiB window goes out at
offsets 0, 16384 and 32768.

The same buffer can carry palettes and the compressed input of a WRITE, one
at a time: the host copies each into it from offset 0 just before the command
that reads it. A WRITE may take only part of what it is offered, and a UNIT or
CLUT sent in between reuses the buffer, so the host keeps the input the card
has not taken in its own memory and copies the remaining span again for the
next WRITE. `zz9k-subpic` works this way, which lets it run on a 16 KiB host
window that has no room for a separate input buffer.

A fragment that does not continue the unit answers `ZZ9K_STATUS_BAD_REQUEST`.
The card also drops the unit being received for a fragment longer than 64 KiB,
one that runs past the unit's size, a fragment whose buffer it cannot read
(`BAD_HANDLE`, or `BAD_REQUEST` for a range outside the buffer), and a finished
unit that fails to parse. A UNIT with offset 0 abandons the unit being received
and starts again. CLEAR, a CONFIG that drops units and the end of the session
drop it too. The queue is unchanged in each case.

## Queue and limits

The layer holds 4 complete units and one being received. For a new unit without
the replace flag, the first fragment needs a free queue slot or an existing
unit the card can reclaim. If neither is available, the card returns
`ZZ9K_STATUS_BUSY` without starting the new unit. It leaves the queue unchanged
while receiving the fragments.

After the last fragment parses successfully, the card checks again. If the
queue is full, it reclaims the oldest stopped or superseded unit to make room.
If there is no such unit by then, the card returns `ZZ9K_STATUS_BUSY`, drops
the partial unit, and leaves the queue unchanged. To retry, start again at
`unit_offset` 0. See [Calls](#calls) for the raw BUSY reply and SDK result.

The player can wait and retry, send the unit with the replace flag, or send
CLEAR. A replace-flagged unit needs no free slot. A unit whose last display
state is on and that nothing superseded is never reclaimed, which is why an
INDEX8 unit has to be replaced or cleared. Passing a unit's stop time does not
remove it from the queue. The card removes units to make room, on replace, on
CLEAR and when the layer is switched off.

A unit that cannot get a memory block answers `ZZ9K_STATUS_NO_MEMORY` on its
first fragment. Page 7 `NOMEM` is set when the decode cache or the held copy
could not be allocated: pictures then go out without the layer (no decode
cache) or without a REFRESH source (no held copy), and the PRESENT never fails
for it.

The card frees the layer's memory when the session closes, when the client that
owns it goes away, when the core that blends it faults, and when the mailbox
restarts.

## Presenting

PRESENT and REFRESH answer `ZZ9K_STATUS_BUSY` while the previous
picture is still being written. On the overlay, PRESENT also answers BUSY while
a REFRESH waits for its compose, and the reverse. `ZZ9K_OP_MEDIA_SESSION_CLOSE`
and DISCARD answer BUSY for a waiting REFRESH too. The wait on the overlay ends
when the card queues the compose, so the player retries.

`ZZ9K_MEDIA_SESSION_RESULT_SUBPICTURE_SHOWN` on a PRESENT or REFRESH reply says
that the card selected a unit for that picture and that the output can draw it.
It is the card's prediction when the call is made. On the overlay a window
change between the PRESENT and the compose can still move the compose to the
software path, and on either output a unit whose run-length data does not
decode, or whose rows fall outside the picture, draws nothing. Status page 7
`SHOWING` is set only when the core that blended drew rows of the unit, so it
is the answer to what was drawn. The flag appears only in sessions that sent
CONFIG.

REFRESH draws the held copy of the last presented picture again with the
layer as it is now, without a new DECODE. See [Stills](#stills).

A change of the `FILTER` flag applies to every picture the card resolves after
the CONFIG returns: a PRESENT, a REFRESH, and the compose that a window move
starts on the overlay. A picture already queued or written keeps the scaling
it was resolved with. The held copy is unblended, so a REFRESH after the
CONFIG draws the picture on screen with the new setting.

### On the overlay

The layer is blended into the card's staging copy of the picture, after the YUY2
pack and before the plane scans it, at the coded size of the picture (at half
size when the picture is packed at half size). The plane then scales the result
to the window. A window move or resize composes the last picture again with the
layer, from the same source (the held copy when the last compose was a
REFRESH). The held copy has no field flags, so a REFRESH of an interlaced
picture is packed without the deinterlace pack. REFRESH answers `BUSY` while the
overlay is not shown.

The overlay has a second path, a software compositor, for windows the plane
cannot show: one that does not intersect the screen, one beyond the native
line fetcher's limits, or one that needs more than the plane's 1.5x downscale
even with the half-size pack. That path does not draw the layer. A picture
presented there has no `SUBPICTURE_SHOWN`, and page 7 reports `NOT_DRAWN` when
that picture had a unit selected.

### In the shared buffer

The converter blends the layer into its scaled Y, Cb and Cr rows, before the
colour conversion and the quantising. A palette screen therefore keeps the soft
edges as dithered pens. The decoder's planes are never written. A REFRESH
converts the held copy into the next slot, as a PRESENT would, and the slot is
complete when status page 6 no longer has `PENDING`. The reply carries
`PRESENTED`, `OUTPUT_PENDING` and the slot flags. Page 6 counts neither a
written nor a presented picture for a REFRESH.

## Timeline jumps

The player writes the stream ahead of what is on screen: a few demux packets of
up to 64 KiB, plus the decoder's reordering. A menu's commands are therefore
sent before the card decodes its first picture, and the card must not drop them
when it sees the jump.

`ZZ9K_MEDIA_SESSION_RESULT_SUBPICTURE_PTS_JUMP` on a DECODE reply says the
decoded picture's raw PTS does not follow the previous picture's: it is more
than one picture duration from the previous PTS plus that picture's duration,
forwards or backwards. A loop that restarts at an earlier time raises it. It
appears only in sessions that sent CONFIG, only on a picture that carries a PTS,
and not on the first picture with a PTS. The session's `REBASED` and
`DISCONTINUITY` flags cannot stand in for it: they need a jump of over one
second (90,000 ticks), and the audio track and WRITE raise them too, so they do
not say which picture jumped.

The protocol for a new segment:

1. If the new segment's first PTS follows on from the old one, send its CLUT,
   units and highlight at once with the start time of that PTS.
2. Otherwise wait for the DECODE reply with `SUBPICTURE_PTS_JUMP`. The decoded
   picture is held, so no picture of the new segment has been presented yet.
   Send CLEAR and the new segment's CLUT, units and highlight with an all-ones
   start, then PRESENT.

Commands sent for the old timeline with a timed start stay queued until CLEAR.
After the jump, a CLUT or highlight with an all-ones start wins over the old
active one even when the old one's start lies after the new picture's PTS. The
menu's CLUT does not recolour a film picture, because it is sent after the last
film picture was presented, and it takes effect on the first menu picture. The
cost is holding one PRESENT while the commands go out.

### Looping menus

A motion menu that loops back raises `SUBPICTURE_PTS_JUMP` on the first picture
of each pass, and needs no CLEAR. An entry sent with an all-ones start took the
PTS of the picture it started on, and it is started again on each pass from
that picture on. A unit or highlight sent before the menu's first picture
therefore shows on every pass. The active CLUT is in force on every picture and
needs nothing.

A unit or highlight that started partway through a pass, such as the highlight
of a button move, is not on the pictures before that point in the next pass. To
keep it on every picture of the pass, send it again with an all-ones start on
each jump, before the held PRESENT: a highlight replaces the active one, and a
unit needs the replace flag.

## Stills

A menu is a still: the clock does not move. The player presents the picture
with `HOLD_LAST` set, and for every button move sends HIGHLIGHT with an
all-ones start and then REFRESH. Each REFRESH uses the raw PTS of the held
picture, which stays the same, so a unit sent with an all-ones start keeps the
state it had on that picture, its first. A CLUT change is the same: send the
CLUT with an all-ones start, then REFRESH. A DECODE of a new picture meanwhile
stays held for its own PRESENT; REFRESH never touches it. A CONFIG that changes
`FILTER` shows the same way: send it, then REFRESH.

REFRESH answers `ZZ9K_STATUS_BAD_REQUEST` when `HOLD_LAST` is not set or when no
copy exists yet. The copy becomes available to REFRESH once the card queues a
PRESENT capture with `HOLD_LAST` set. On the overlay, the card can accept a
REFRESH while that capture is still pending. It queues the REFRESH compose only
after the capture succeeds. If the capture fails, the card drops the accepted
REFRESH without queuing a compose or drawing it. Further REFRESH calls return
`ZZ9K_STATUS_BAD_REQUEST` until the card queues a new capture.

Clearing `HOLD_LAST` removes the copy, and a PRESENT of a different picture
size replaces it. Page 7 `HELD_COPY` says a copy exists.

## Blending

The card blends in YCbCr. A DVD contrast `c` above 0 is alpha `16 * c + 15`
out of 255, a weight of `(c + 1) / 16`; contrast 0 is transparent. A pixel with
alpha `a` above 0 weighs `w = a + 1` out of 256:

```text
out = (picture * (256 - w) + colour * w + 128) >> 8
```

Alpha 255 replaces the picture and alpha 0 leaves it. INDEX8 palette entries
are converted from ARGB to Y, Cb and Cr with BT.601 limited range. Alpha is not
premultiplied.

Scaling from the raster to the target is nearest pixel unless `FILTER` is set:
target pixel `(tx, ty)` reads raster pixel `((2 * tx + 1) * raster_w / (2 *
target_w), (2 * ty + 1) * raster_h / (2 * target_h))`, rounded down. A 720x480
subpicture on a 352x288 picture drops pixels. With `FILTER` the card averages
instead; see [Filtered scaling](#filtered-scaling). The target is the picture at
that output: its coded size on the overlay, or half that size when the picture
is packed at half size, and the output size on the shared buffer.

On the overlay a YUY2 pair shares its chroma, and the pair takes the alpha of
its even pixel: an odd pixel alone changes only its luma. The shared-buffer
output blends every pixel on its own.

Because the conversion that follows the blend is affine, the result matches a
blend in RGB up to clamping and rounding. On palette outputs the blend happens
before the quantising, so the dither sees the blended colour. INDEX8 units use
their own palette and ignore the CLUT, `FORCED_ONLY` and the highlight.

### Filtered scaling

With `FILTER` set, each target pixel takes the average of the raster pixels
under it, each weighted by how much of the target pixel it covers. The
arithmetic is all integer, and an emulator that follows it reproduces the
card's bytes. Take one axis with R raster pixels shown at T target pixels
(the raster width and the target width, or the two heights).

1. Boundary `b` of the raster lies at `G(b) = floor(256 * b * T / R)`, in 1/256
   target pixels. Raster pixel `i` covers `[G(i), G(i + 1))`. Its weight for
   target pixel `t` on that axis is
   `max(0, min(G(i + 1), 256 * (t + 1)) - max(G(i), 256 * t))`.
   The weights of one target pixel add up to 256. A 2:1 reduction gives 128
   and 128; a target pixel inside one raster pixel gives a single 256. Call
   the weight on the column axis `wx` and on the row axis `wy`.
2. A raster pixel's `W` is its alpha plus 1, as in the rule above, or 0 when
   its alpha is 0. A pixel outside the unit's area has `W` = 0. Over all the
   raster pixels with a weight for the target pixel, `A` is the sum of `wx *
   wy * W` and `C` is the sum of `wx * wy * W * c`, where `c` is the Y, Cb or
   Cr of the pixel's colour, one sum for each channel. `A` is at most 2^24.
3. A target pixel with `A` above 0 becomes, for each channel with picture
   value `p`:

   ```text
   out = (p * (2^24 - A) + C + 2^23) >> 24
   ```

   The largest value, 255 * 2^24 + 2^23, fits 32 bits. A target pixel with `A`
   of 0 is not written.

A highlight is decided per raster pixel before the averaging: a raster pixel
inside the rectangle takes the highlight's colours and contrasts, so a
rectangle edge that falls inside a target pixel blends both sets in proportion
to coverage. INDEX8 units use their own palette, as without `FILTER`.

On the overlay's YUY2 pair, the even pixel gets `A` and `C` as above and takes
its chroma and its chroma weight from them: it writes luma, Cb and Cr from its
own filtered value. The odd pixel writes luma only, from its own `A` and `C`,
and only when its `A` is above 0. This is the pair rule of the nearest blend,
applied to the filtered values. The shared-buffer output filters every pixel
and every channel on its own.

When the raster and the target have the same size on both axes the result is
the nearest result, byte for byte. A target pixel whose footprint lies inside
one raster pixel equals the nearest result too.

Above a 256:1 reduction on an axis, a raster pixel is narrower than one unit of
`G`, which rises by 0 or 1 across it. Raster pixels whose weight is 0 drop out,
so the filter samples about 256 raster pixels per target pixel there instead of
averaging them all, and it can miss a thin line. A 720-wide raster passes 256:1
only at an output 2 pixels wide.

## Status page 7

`zz9k_media_session_status()` with `ZZ9K_MEDIA_STATUS_SUBPICTURE` returns the
page. A session whose layer is not on reads it all zero.

| Field | Meaning |
| --- | --- |
| `flags` | `CONFIGURED`, `SHOWING` (the last picture carried the layer), `HIGHLIGHT` (the last picture drew a highlight), `HELD_COPY`, `NOT_DRAWN`, `NOMEM`, `PTS_UNKNOWN` |
| `value[0]` | Units received in the high word, units shown in the low word. A unit counts as shown once, the first time a picture selected it. |
| `value[1]` | Start time (raw PTS) of the unit on the last picture, or all ones when no unit was drawn or its start is unknown |
| `value[2]` | Microseconds the core that blends spent on the last picture (the copy for `HOLD_LAST` plus the blend) in the high word; units dropped in the low word |
| `value[3]` | Mask of `ZZ9KMediaSubpictureSupport` bits the firmware accepts |

Units dropped counts units that were replaced, cleared or reclaimed before any
picture showed them, and units that contain CHG_COLCON. The layer time counts
the decoding of a new display state on both outputs.

## Cost

Layer memory comes from the card pool in 64 KiB pages and is freed as described
above. For an ordinary DVD session:

| Block | Size |
| --- | --- |
| A queued or partial unit | The unit's bytes rounded up to pages: one page for any DVD_SPU unit, 6 pages for a 720x480 INDEX8 unit (345,600 bytes of rows plus the palette). At most 5 at a time: 4 queued and 1 being received. |
| Decode cache | 105,984 bytes (2 pages) for rasters up to 576 rows: a 2-bit map of a 720x576 area (103,680 bytes) and 4 bytes of extents for each of 576 rows. Rasters taller than 576 rows add 4 bytes a row. |
| Held copy (`HOLD_LAST`) | The picture as planar 4:2:0: 518,400 bytes (8 pages) for 720x480, 152,064 bytes (3 pages) for 352x288. |

Five DVD_SPU units, the decode cache and the held copy of a 720x480 picture take
15 pages, 960 KiB.

A UNIT command copies its fragment inline on core 0 during the call. A DVD_SPU
unit is decoded once per display state, on core 1, when a picture first needs
it, and the map is reused until the unit or its state changes. An INDEX8 unit
scans its bitmap once for the extents of visible pixels. After that a nearest
blend pays for the target pixels of the rows the layer covers, and a filtered
blend for the raster pixels under those rows: the work follows the raster
pixels, and nothing caps it, so a full 720x480 menu unit costs more than a
one-line subtitle. On a host PC, in scalar C, a 720x80 subtitle onto a
352x288 picture took 0.013 ms nearest and 0.056 ms filtered, and a full
720x480 menu onto a 352x288 YUY2 picture took 0.171 ms nearest and 0.949 ms
filtered. Those are host figures, not card timings: page 7 `value[2]` gives the
card's time for the last picture, and on the shared buffer status page 6
`value[2]` includes the capture and the blend. `HOLD_LAST` adds a copy of the
picture to every PRESENT. A session that never sends CONFIG does none of this
work.

The blend is scalar C. There is no NEON kernel in this version.

## Testing

`make -C test/media test` runs the engine against a scalar reference: control
sequence parsing, malformed units, timing and the all-ones rules, the 33-bit
wrap, the decode and blend kernels, the layer manager, the converter and
overlay paths with a layer, and units built by `zz9k-subpic`'s encoder decoded
back. The filtered blend is checked byte for byte against a second reference
that follows [Filtered scaling](#filtered-scaling) with direct division and no
knowledge of extents. `make -C test/sdk_service test` runs the mailbox handler:
fragments, the queue, BUSY and the cleanup at close.
`sdk/tests/media_subpicture_abi_test.c` and `sdk/tests/subpic_logic_test.c`
cover the request builders, the reply decoders and the tool's scenarios.
`sdk/tests/subpic_tool_test.c` runs the tool's main loop against a mock card
with a 16 KiB host window, a WRITE that takes part of its input and BUSY
answers.

### Card test with zz9k-subpic

`zz9k-subpic FILE.mpg [options]` plays a video-only MPEG-1 or MPEG-2 program
stream through a media session and sends it units the tool builds itself, so no
DVD with subtitles is needed. On the shared buffer it prints, for every
picture, the slot, the card's conversion time, whether the reply carried
`SUBPICTURE_SHOWN` and a checksum of the slot. On the overlay it prints whether
the reply carried `SUBPICTURE_SHOWN`. At the end it prints page 7. It exits
with 0 when every answer was the one the scenario expects. Options:

| Option | Meaning |
| --- | --- |
| `-S NAME` | Scenario, default `timed`. `-L` lists them. |
| `-O` | Present on the overlay (a P96 PIP window) instead of a shared buffer. |
| `-f FORMAT` | Shared-buffer format: `rgb565` (default) or `index8`. |
| `-s WxH` | Output size, default the size of the stream. With `-O` it is the window size; the PIP source stays the decoded size. |
| `-R WxH` | Raster of units and highlights, default 720x480, at least 400x300. |
| `-c N` | Pictures to present, default the scenario's. |
| `-W BYTES` | Cap of the host-window buffer that carries unit fragments, palettes and input, 64 to 65536, default 16384, the Zorro II window. The tool uses less when the pictures leave less room. |
| `-p PTS` | Raw PTS of the first picture, default read from the stream's first video packet. |
| `-F` | Set `FILTER` on every CONFIG the scenario sends. The default is nearest-pixel scaling. |
| `-x` | Skip the checksum. |

The scenarios:

| Scenario | What it sends |
| --- | --- |
| `timed` | Two subtitles at timed starts, each stopped by its own STP_DSP delay. |
| `forced` | `FORCED_ONLY` hides the plain subtitles, then is switched off. |
| `language` | A subtitle is replaced by another language with the replace flag. |
| `menu` | A menu still with `HOLD_LAST`: highlight each button and REFRESH, then highlight off. |
| `jump` | The input starts over; on each jump the tool sends CLEAR and a menu with all-ones starts. |
| `loop` | The input starts over under a menu unit that shows again on each pass. |
| `fragments` | A 40 KiB INDEX8 unit in fragments of the window size. |
| `abort` | A fragment at the wrong offset drops the partial unit, then the unit is sent again from offset 0 in fragments. |

1. Check the service: `zz9k-services` lists the video service with 17 opcodes.
2. `zz9k-subpic test.mpg`: expect pictures marked with the layer, a run checksum
   and a page 7 with `CONFIGURED` and units received above 0.
3. Run each scenario. `-S menu` must end with `HELD_COPY` set. `-S jump` must
   print a `timeline jump` line each time the input starts over.
4. Repeat on the overlay with `-O`, and with `-f index8` on the shared buffer.
   With `-O`, `-s` sets only the window; the PIP source stays the decoded
   picture. When the plane cannot show the window's size, page 7 shows
   `NOT_DRAWN`.
5. Run a scenario twice with the same options and compare the checksums: they
   must match.
6. Zorro II: the pictures and the staging buffer share the 16 KiB host window.
   The tool allocates the pictures first, then a staging buffer of up to `-W`
   bytes, halving it until it fits, down to 64 bytes, and prints the size it
   got. On the shared buffer choose an output size whose slots leave room, for
   example `-S fragments -s 64x48` (12,288 bytes of pictures, at most 4 KiB
   left for the buffer). The overlay takes no picture space:
   `-O -S fragments -W 16384`.

## Not in this version

A stream source, where the card reads subpictures out of the Program Stream
(CONFIG source `STREAM` answers `ZZ9K_STATUS_UNSUPPORTED`), DVB subtitles from
Transport Streams, VobSub from Matroska taken by the card, the CHG_COLCON
command of a unit, per-highlight fades and button-select timing, a blend in the
overlay's software compositor, and a NEON blend kernel.
