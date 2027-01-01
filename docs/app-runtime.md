# ZZ9000 app runtime

The ZZ9000 app kernel implements AAR API 0.10. The normative standard is
[aar spec/aar.md](https://github.com/BlitterStudio/aar/blob/main/spec/aar.md).
The [app call reference](https://github.com/BlitterStudio/aar/blob/main/docs/aar-api.md)
and [developer guide](https://github.com/BlitterStudio/aar/blob/main/docs/aar-developer-guide.md)
cover the portable interface and building apps; `sdk/AAR_REF` pins the
checkout used by this firmware. This document describes the ZZ9000 runtime
choices and its private mailbox wire, defined in
`ZZ9000_proto.sdk/ZZ9000OS/src/zzapp_proto.h`.

The Amiga side is `aar.library`, built by the firmware SDK from the aar client
core and the ZZ9000 platform layer. The reference launcher `aar-run` serves an
app's requests through it. The SDK ships `C/aar-run` and its manual,
`Docs/aar-run.guide`, generated from
[aar client/run/README.md](https://github.com/BlitterStudio/aar/blob/main/client/run/README.md).
The [SDK library guide](../sdk/docs/zz9k-library.md#arm-app-client) describes
the ZZ9000 platform layer, including mailbox access and how it keeps shared
buffers out of the 68k data cache.

## Kernel architecture

Core 1 runs a small kernel. It has one highest-priority system thread and one
app thread per running app. The record capacity is chosen at boot from card
memory; see [Record arena](#record-arena). An app process is a record that owns its
address space, memory commit, resource ledger, transport pair, and handle.
Its thread owns the saved user context, kernel stack, scheduler state,
and CPU accounting. Each process has one app thread.

An exception frame is the saved context. It includes the interrupted user
registers, SYS `sp` and `lr`, SPSR, VFP registers, and FPSCR. A new app starts
from a synthetic frame with the ELF entry point, API table, `argc`, `argv`,
and user stack. The exception return restores the selected frame without a
nested call into app code.

### Process records and handles

An app is a process record. A record is named by its index, the pid, and the
index always selects the same record, core-1 kernel stack, L1 table, and
user-table pages: they are parallel arrays carved once at boot from one
card-pool block. A record is never returned to an allocator, so core 0
reading a record that core 1 has just retired sees a generation mismatch, not
freed memory (`zzapp_rec.h`, `zzapp_rec_by_handle`).

A handle is `(generation << 16) | pid`, built with `aar_handle_make`: a
16-bit index and a 16-bit generation from 1 to `0xFFFF`, so a handle is never
0 (`zzapp_rec.h`, `zzapp_rec_admit`). Freeing a record bumps its
generation first, and the generation wraps from `0xFFFF` to 1, so a handle
from an earlier life of the index fails the lookup. The record keeps its
handle until `FREE` is published, so a halt between the generation store and
the state store is replayed from the handle alone: the free finishes whatever
store it stopped after, and a handle of another life never matches
(`zzapp_rec_free`). Free indices wait in a FIFO queue, so an index is
reused as late as possible (`zzapp_rec_admit`, `zzapp_rec_free`). The table
holds at least 8 and at most 1024 records (`ZZAPP_REC_MIN_APPS`,
`ZZAPP_REC_MAX_APPS` in `zzapp_rec.h`).

A record is one 16 KiB block (`ZZAPP_REC_RECORD_BYTES`) holding the kernel
thread, the words core 0 polls, the per-app scheduler words, the claim
words (limits, load progress, terminal and refusal reasons, the client
capability word), the process memory ledger and its address space, the host
state, the 64-entry host-visible block table, the services, loader, SVC, and
decode state, and the transport part: the blocks of the claim, the two queue
views, the request table, the message inbox, the event ring, the doorbell
word, and the counters (`zzapp_rec.h`). Its states are `CLAIMED`, `LIVE`,
`RETIRING`, `RECLAIMED` (resources returned, shell and transport held until
the client releases the claim), and `FREE`; they only move forward until the
free (`zzapp_rec.h`).

A pass that walks the record indices, the core 1 worker pass and the core 0
poll, reads each record's state without a lock, and the other core may free
the record at any point of the walk: core 0 frees a claim that `RELEASE`
ends, core 1 frees the shell of a released app. The walk therefore selects
the record as its core's service context and takes the answer of
`zzapp_services_select_pid`: 1 when the record is selected, 0 when it was
freed since the state read (the context is cleared). A walk skips a record
it could not select. Going on with no selected record is not allowed: the
host code that works on "the selected record" treats an unselected context as
a bug and stops the core on an undefined instruction. The record's bytes stay
readable after the free, so a record freed after a successful select is
harmless to the rest of that visit.

The core 0 poll runs from the main loop's housekeeping timer, every 50 us
(`ZORRO_HK_US` in `main.c`) or on the first pass after that, so with no app on
the card its cost is the cost of the empty sweep. It finds the next record that
is not `FREE` with `zzapp_rec_next_allocated`: one byte load for each `FREE`
record, and one acquire barrier for the record it returns, so what the walk
then reads of that record is ordered as after `zzapp_rec_state`. The poll
visits every allocated record each time it runs, whatever its state (`CLAIMED`,
`LIVE`, `RETIRING`, `RECLAIMED`), and expires claims and ages the core 1
heartbeat even with no app running. On one card with 231 records and no app
(one bench build from before the timer, a 30 s ZZPlay clip, default task
priorities, no audio underruns), the idle poll took 3.3 us per pass, the
scheduler section 4.0 us and the main-loop pass 8.0 us.

The core 0 main loop scans the mailbox request ring on a register event (IRQ
acknowledge, doorbell and so on), on every 256th idle pass, and on an idle
pass once 250 us have passed since the last scan, whichever trigger made that
scan. Every scan restarts the 250 us. An idle pass is a main-loop pass with no
Zorro read or write in service, and only those passes check the deadline.
Events and the periodic scan do not add deadline scans; they restart the
deadline. Both ends of the interval are the timer read at the top of a pass,
so a scan comes after 250 us give or take one pass, plus any long work in the
passes between. A pass that runs for several milliseconds costs one scan, not
one per missed interval. This is not a hard real-time bound. The deadline
scan counts in the scan count of the SDK diagnostic register
(`REG_ZZ_SDK_DIAG_WRITE`, bits 11:4), like the periodic one. The 250 us is
the compile-time define `MAILBOX_POLL_DEADLINE_US` in `main.c`. A build can
override it (`EXTRA_CFLAGS='-DMAILBOX_POLL_DEADLINE_US=500'`) or turn the
deadline scan off with `-DMAILBOX_POLL_DEADLINE_US=0`, which leaves the
events and the every-256th-idle-pass scan. The decision is in
`mailbox_poll_deadline.h`, which `test/scheduler/mailbox_poll_deadline_test.c`
drives through a model of the poll site
(`make -C test/scheduler poll_deadline`).

Every mailbox request except `QUERY`, `CLAIM` and `LIST` names its record by
handle at byte 40 of the payload, and the lookup (`zzapp_rec_by_handle`)
fails for a stale one; see
[Transport and claim protocol](#transport-and-claim-protocol).

### Record arena

At boot one block of the card pool holds the L1 tables, the core-1 stacks, the
records, the user API and GL table pages, and the shared L2 table pool. It is
taken in class `CARD_POOL_CLASS_APP_ARENA`, 1 MiB aligned, after
`card_pool_setup_card()` and before `zzapp_as_init()` and before any app
extent exists (`main.c`, `zzapp_rec_arena_carve`). The class is
permanent like `FIRMWARE`: the block is never placed in the revocable
Fast-RAM tail, survives an Amiga reset, is never freed, and has no class cap
(`permanent_class` in `card_pool.c`, `CARD_POOL_LIMIT_APP_ARENA` in
`card_pool.h`).

The arena is sized by memory (`zzapp_rec_apps_for`, `zzapp_rec_layout_for`):

- Records: `(permanent card-pool bytes - 128 MiB system reserve) / 2 MiB`,
  bounded to 8 at the least and 1024 at the most. 2 MiB is the commit floor of
  one app, an image frame plus a stack frame.
- Per record: a 16 KiB L1 table, a 32 KiB core-1 stack, the 16 KiB record,
  and 8 KiB of user table pages (`zzapp_rec.h`), 72 KiB in all, plus the
  16 L2 tables it is guaranteed.
- L2 pool: 16 tables for the kernel template, 16 per record, and a shared
  remainder of 2 tables per MiB of host-visible heap, rounded up to a multiple
  of 32. A table is 1 KiB plus 6 bytes of bookkeeping (`zzapp_as.h`).
- The total is rounded up to 1 MiB. If the block does not fit, the carve
  retries with half the records down to 8; if even 8 do not fit, no app can
  run and the boot log says `record arena: no memory, apps unavailable`. The
  scheduler then starts with no records (`zzapp_kernel_init_system_only`): the
  system thread still takes the kernel lock, so the shared core-1 worker keeps
  serving the SDK, media and MiniGL, and every admission is refused `MEMORY`.

On the ZZ9000 the permanent prefix of the card pool is `0x0B000000` to
`0x2FE00000`, 590 MiB. That gives 231 records, 3872 L2 tables (16 template,
3696 reserved, 160 shared for the 78.0625 MiB host-visible heap), and a 21 MiB
arena, about 3.6 percent of the prefix (`test_sizing` in
`test/zzapp/h/rec_test.c`). Boot
prints `[zzapp] record arena N KiB at 0x...: N records, N L2 tables (N
shared)`. The commit ledger sees the arena automatically, because the block
is allocated from the pool before any app extent.

The arena uses the BSP's Normal, shareable write-back mapping, including the
record words polled by core 0. The global heartbeat is in the task-queue
region. SCU snooping makes these words visible while both cores participate
in coherency. See [Teardown, reset and restart](#teardown-reset-and-restart)
for reset-time cache handling.

### Scheduling and doorbell

The core-1 private timer gives apps a 5 ms quantum. On a live clock change,
the current quantum can be shorter or longer. Core 1 adjusts its timer
on the next tick or when it starts an app. The scheduler first runs
due system work: SDK tasks, MiniGL service, launcher work, and audio feeding.
It then selects the runnable app thread with the smallest virtual run time,
described below. Block-store work for an app is the exception: it takes
that app's turn (see "Block stores" under
[Images, events, files and services](#images-events-files-and-services)).
In an overload window, the scheduler limits service work
so runnable apps share a 5% floor on core 1. The floor applies to the group;
it does not guarantee 5% to each app.
[Card measurements under MiniGL and audio load](https://github.com/BlitterStudio/zz9000-firmware/issues/330)
show throughput for one workload, not a scheduler guarantee.

While an app is runnable, a MiniGL poll leaves room before the next poll
for about as much core-1 time as it used, up to 20 ms. The current poll
still finishes; the delay applies only to the next one. This can lower
the frame rate of a MiniGL program that continually submits work. The
delay does not apply when all apps are waiting or stopped, and does not
change the priority of reset, audio, or other SDK work.

Deferred client operations (`LOAD_BEGIN`, `LOAD_CHUNK`, `LOAD_END`, `START`)
are selected round-robin across records. Each service pass advances at most
one record by one bounded step, preserving per-record request order without
letting a long `LOAD_END` starve another record's `LOAD_BEGIN`, `LOAD_CHUNK`,
or `START`. The scheduler walks a dense run list of the records whose thread
is not stopped, not the record capacity (the run list in `zzapp_kernel.h`).

Apps share the core in proportion to their weights. Every thread keeps a
virtual run time. Each interval an app runs adds its run time in microseconds,
scaled by a fixed factor and divided by the app's weight, so a weight-3 app
advances a third as fast as a weight-1 app and runs three times as long. The
runnable app with the smallest value runs next. Apps with equal values take
turns in pid order. Weights do not change the system thread, the service
floor, the API lock handoff, or the parked and blocked states. The scheduler
reads the microsecond global timer at each switch (`zzapp_kernel_now_us`), so
run time under a millisecond is charged too; the tick counters in `LIST`
count in milliseconds.

The running app keeps the core for its 5 ms quantum, with one exception: when
a runnable app lags it by more than the wake granularity
(`ZZAPP_KERNEL_WAKE_GRAN_US`, 1 ms of the lagging app's own run time at its
weight), the next pick takes that app at once. An app that blocks on its
client several times a frame is woken by a service pass, and the pass hands
the core back through the same pick, so the app runs as soon as its wake is
served and not after the rest of the quantum of a CPU-bound app. The rule is
in `choose_app`, after the system thread, the service floor and the API lock
owner and handoff picks. CPU-bound apps lag each other only by what one of
them ran since the last pick, so they change places about once per
millisecond of run time at most. A sleeper is woken when a switch finds its
deadline due, at the next tick (`ZZAPP_TICK_US`, 5 ms) at the latest.

The other rules keep one app from taking more than its share. An app that
starts begins at the smallest virtual run time among the runnable apps, or at
the floor the scheduler kept (a value that never decreases) when none is
runnable, so it neither waits for the others to catch up nor makes up for the
time before it existed. An app that wakes from a block or a sleep takes the
larger of its own value and the floor less one weight-1 quantum of run time
(`ZZAPP_KERNEL_WAKE_CREDIT`, 5 ms of virtual run time, not divided by the
app's weight), so time spent parked is not saved up beyond that. A weight-w
app therefore comes back up to w quanta of its own run time behind the floor
and may run that long before a weight-1 neighbour is ahead of it: a weight-8
app runs 40 ms and a weight-256 app 1.28 s, which is its share at work. The
first weight-1 app at the floor gets the core back within w * 5 ms plus a
quantum, and one that was a quantum ahead within twice that. The credit is
not divided by the weight because a credit of one quantum at the app's own
weight is smaller than a weight-1 neighbour's quantum: in the model, an
interactive weight-8 app that blocks for 0.1 ms next to a spinner would hand
over a full quantum and lose the 5 ms it ran ahead at each wake, and get
67 % of the core instead of its 8/9 share. An app that waited for the API
lock is the exception: it wanted the core and the lock holder kept it off,
so its wake keeps its own value and it gets back the run time it is owed.
A yield puts the app behind a runnable peer for the next pick, even if the
app's value is the smallest, when the peer is entitled to the core: its
value is not above the yielder's by more than the wake granularity at the
peer's weight (the scale of the lag rule). With no such peer the yield does
nothing and the app keeps the core and its quantum, so an app that yields
often is not made to hand a quantum to a neighbour that is far ahead. In the
model, a weight-8 app that yields every 1.5 ms next to a weight-1 spinner
keeps its 8/9 share. The kernel
records the one yielder, and the first pick that gives the core to an app
spends the yield, whichever context made the pick: a timer interrupt that
puts the system thread between the yield and the voluntary dispatch does not
leave the flag set. The active app does not keep its quantum against a
pending yield. A pick scans the run list once, so its cost grows with the
number of records in it.
The weight comes from the client: `AAR_CB_WEIGHT`, read at `LOAD_BEGIN`.

A system-service pass runs to completion, and no app runs on core 1 meanwhile.
A CPU-bound app therefore gets about one service turn per 5 ms timer quantum;
there is no universal 1 ms guarantee. The app loader copies at most
64 KiB of a chunk per `LOAD_CHUNK` pass, and per `LOAD_END` pass zeroes at most
32 KiB, maps at most 96 KiB, validates at most 512 relocation entries, or
applies at most 256. Frame allocation takes a pass of its own, once for the
image frames in `LOAD_CHUNK` and once for the heap and stack in `LOAD_END`.
Loading swquake on the card with the loader that staged the file, the
longest pass of each kind measured, in XTime ticks at 333 MHz: zero 138667
(0.42 ms), copy of 48 KiB 59571 (0.18 ms), map 159258 (0.48 ms), relocation
extraction 295814 (0.89 ms), relocation application 110622 (0.33 ms),
allocation 13392 (0.04 ms), other worker work 227020 (0.68 ms). The
relocation passes now read the tables in the image frames instead of a
copy (see Image rules). Loading the full FBNeo image on the card (52 MB,
1,027,150 relocations), the longest validation pass took 194 us and the
longest application pass 147 us; the validation took 306 ms and the
application 372 ms in all, and `LOAD_END` 1.59 s in 11832 passes.
After each load the UART shows one line from the card clock:
`[app] loaded <KiB> KiB, <n> relocations (<n> from a RELR table of <bytes>
bytes): <ms> ms from LOAD_BEGIN, LOAD_END
<ms> ms in <n> passes (relocation checks <ms> ms, longest pass <us> us;
applied in <ms> ms, longest pass <us> us)`.
The progressive-JPEG coefficient step is bounded to about 1 ms.
An on-demand module load (v2 or v3) reads and hashes at most 12 KiB, then
zeroes, flushes, invalidates, or failure-poisons at most 64 KiB. A FLAC,
Vorbis, or MP3 decode pass produces at most 24 KiB of PCM plus one frame. A
measured 24 KiB pass took 1172743 XTime ticks, about 3.5 ms at 333 MHz.
At 44.1 kHz stereo S16, 24 KiB is about 139 ms of playback and needs about
7.2 refill passes per second, well below the roughly 200 service turns per
second available to a CPU-bound app when the pump refills below low water.

These pass bounds do not make 64 KiB uploads, MiniGL batches, or complete
image and JPEG operations universally 1 ms. Boot-time `IMAGE_SESSION_FEED`
reached 14.9 ms in the same measurement and is not covered by these
app-runtime pass bounds. The mailbox JPEG task decodes two rows per
invocation and invalidates or flushes at most 32 KiB of cache per
invocation; host bound tests do not cover those limits. Image setup,
scaling, and non-coefficient work remain
outside the progressive-JPEG step bound. TLS key exchange and signature
checks offloaded by the AmiSSL provider cannot be split: one X25519, P-256 or
RSA-2048 operation holds core 1 for about 5 to 25 ms, so a handshake stalls
running apps for that long.

An API body remains unpreemptible while it owns the API lock. Its internal
explicit `aar_yield` safe point releases that lock, lets one due system-service
pass run, then reacquires the lock before returning to the body. A standalone
`aar_yield` rotates to another runnable app and runs a system-service pass only
when service work is due. This bounds audio-service delay at cooperative yield
points to the current API segment plus one scheduler handoff; a body that does
not yield remains subject to the API watchdog rather than a scheduler preemption.

File and directory operations, `aar_file_request`, `aar_requester`, console
read and backpressure, display open, flip and menu updates, non-host audio
open and close, `aar_msg_wait`, network calls that wait, and sleep park the
caller at the SVC handoff.
`aar_gl_swap` parks through its flip.
Completion wakes the record READY. File and directory I/O waits with a
deadline wake TIMEOUT after 30 seconds and return `AAR_E_TIMEDOUT`. Native
requesters, menu updates, and network requests have no firmware deadline and
park only the calling app. Network timeouts are handled by the client.

On a latched stop (the client's `STOP` or its stop word), the core-1 service pass
wakes every parked wait except core 0's bounded audio handoff. A waiter
takes a completion that landed with the stop first. Otherwise, waiting
service calls return `AAR_E_IO`. A sleeping thread is not a registered wait, so the system
pass wakes it itself when its record has a stop latched, and a sleep begun
with a stop already latched returns at once: the app returns from the call,
reads `aar_should_stop()` true and has the stop grace to finish. A parked call
that ends on the client's stop word latches the stop on the record before it
returns, so `aar_should_stop()` is true on return without waiting for the
tick. A sleep ends early only on a stop. `aar_sleep_us(us)` lasts at least
`us` microseconds of
the `aar_time_us` clock and ends at the first look at the clock after that:
the thread keeps a microsecond deadline, and every advance of the scheduler
(a tick, a switch) and every pass of the system thread's loop compares it to
the clock. The loop does not idle in WFE while a sleeper's deadline is within
a tick (`ZZAPP_TICK_US`), so a sleep ends within the loop's pass time of its
deadline; a longer one is looked at by the tick that precedes it. The
scheduler's millisecond deadline (the first boundary at or after the
microsecond one) is only a backstop: a deadline of the start's millisecond
plus `us` rounded up would end the sleep early by the fraction of the
millisecond already elapsed. `aar_event_poll` and `aar_display_vsync` do not
park; the latter only yields once.

A service the app asks of its client is a request on the SQ. A record has
four request table entries: a blocking one (file, list, console read,
display open and close, audio open and close), the flip, the console output
stream, and the palette. Request ids come from a per-record counter, never zero and
never reused for the life of the record, so a late completion of a request
that timed out matches nothing and is dropped and counted. A request that
finds the SQ full parks the app until the client has made room; requests
never fail on a full SQ, messages do (`AAR_E_BUSY`), and log records are
dropped and counted in `AAR_CB_LOG_DROPPED`. The wait tests the request table
entry after a pump of the CQ, which consumes completions, events and messages
in order, so a completion is never stuck behind a message: the client posts a
message only while it holds a credit (`posted - AAR_CB_MSG_CONSUMED` below the
63-message capacity), and the firmware advances `AAR_CB_MSG_CONSUMED` when the
app takes a message out of its inbox.

`aar_display_set_palette` does not park. The call writes the colours into the
shadow of the service block's palette area, marks the entries dirty and
returns. At most one `AAR_OP_DISPLAY_PALETTE` request is outstanding. It
names the stage, a copy of one run of dirty entries that is not written again
until the client has answered. When it is answered the next run goes out, so
updates made meanwhile collapse to the latest colours, and an entry nobody
wrote is never sent. A full SQ leaves the entries dirty for the next pass of
the system thread. Closing the display drops the entries still waiting; a
request already in flight stays outstanding, because the client reads its
stage in order with the close. The end of the app gives the request up and
its late answer is dropped by id. A client that never answers only costs that
claim its palette updates.

A display opened with `AAR_DISPLAY_PALETTE_SYNC`, whose client grants
`AAR_DISPCAP_PALETTE_SYNC` in the open reply, also orders the palette against
flips. Before a flip, asynchronous flip or present posts its request, every
dirty run must be on the SQ: the call sends the runs one after another, each
once the client has answered the one before, and parks as a `FLIP` wait
while runs remain (`palette_sync_before_flip` in `zzapp_services.c`). The
last run may still be unanswered when the flip goes out; it is ahead of the
flip in the queue, so the client applies it with that frame. A stop ends the
wait with `AAR_E_IO`. A flip from the GL system worker, which cannot park,
returns `AAR_E_BUSY` while runs remain. Without the cap nothing changes: the
flip does not wait, and a run still dirty goes out after it. A `LATEST`
display on the card's mailbox is never granted the cap, because the card
shows its frames without a flip request the client could apply the palette
with.

`aar_msg_wait` parks as an `EVENT` wait with the caller's timeout as its
deadline. The client posts the message on the CQ and may ring `KICK`, but
the firmware also polls, so the wait is a level test: the service pass pumps
the CQ of every claim with a parked `EVENT` waiter and wakes it when the
inbox is not empty. The waiter reads the inbox again after every resume and
before it parks, so a message that lands in that gap is found by the next
service pass. A queued message ends the wait before a pending stop does. Like
every declared wait it keeps the record out of the 30-second stall and
10-second stuck-call watchdogs. Input events go into a 64-entry event ring of
the record when the pump runs. When the ring is full, mouse motion with
unchanged buttons is merged into one pending event. Relative motion sums
`dx` and `dy`, saturating at the signed 16-bit limits. Absolute motion keeps
the latest position. Both retain the latest timestamp. The pending event
goes into the ring ahead of anything newer as soon as the app takes an
event. A key, a click or a button change that finds the ring full is dropped
and counted in the record's own `events_dropped`, and the client counts events
it could not post in `AAR_CB_EVENTS_DROPPED`. The runtime keeps at least 64
events.

For queued work, core 0 publishes without waiting and raises doorbell SGI 15
only when `service_pending` changes from zero to one. Core 1 drains a bounded
batch, rechecks the word before clearing it, and therefore cannot lose a wake
or require one SGI per task. Timer IRQ, doorbell SGI, and SVC handoff save the
current frame, choose the next thread, switch the address space when needed,
and return through that frame.

Before a large window copy through the uncached scanout mapping, core 0
requests a private L1 flush from core 1. Each new request rings SGI 15
independently of queued work so it can interrupt an app drawing the next
frame. The worker flushes at a safe point outside the interrupt handler.
Core 0 allows 200 µs of polling, including time spent waiting for a late
reply to the previous request. It rings again if the new request is still
pending halfway through the remaining budget. If core 1 is unavailable or
the budget expires, core 0 flushes the destination by address instead.

### Performance counters and probes

Kernel measurements are off by default. `ZZAPP_PERF_COUNTERS=1` enables them.
They are sampled on the SVC cadence and on exception-driven switches.
The PMU runs only in privileged core-1 code:
it supplies context-switch cycles and per-slot instruction/data TLB-refill
counts, and is also initialized when `ZZAPP_SVC_PROBES=1` with counters off.
The other scheduler latencies and every `*_span` are XTime global-timer ticks:
`COUNTS_PER_SECOND` stays at 333,333,343 logical ticks per second. The
hardware timer counts 250 million ticks per second at 500 MHz and 200
million at 400 MHz. Firmware scales those intervals by 4/3 and 5/3
respectively for both cores, including intervals that span a
[CPU clock change](modules.md#reading-and-changing-the-arm-cpu-clock).

While an app runs, periodic report requests are coalesced and emitted at most
once every ten seconds across all slots; terminal paths record a `forced=1`
report that is distinguished in the emitted line. The system-thread service
path builds the report while it holds the kernel lock, then releases that lock
before writing the resulting `[app] perf` line; neither exception handling nor
a context switch prints or touches the UART. Each `p50/p99/max` triplet is
reported as `p50/p99/max`. `switch` starts at the vector timestamp before the
full scheduler frame is saved and ends after the selected frame is fully
restored, immediately before the final exception-return instruction. It
includes vector frame save, IRQ dispatch, scheduler/context copies, address
space switching, and frame restoration; it excludes hardware exception entry
and the final return instruction. `sgi` is one doorbell to the start of the
next worker service pass, and `sdk` is each task's enqueue publication to its
start. Sampling the pass boundary preserves the hot-path publication protocol;
first-service attribution would require coupling every cross-core work claim
to the publisher.
`sgi_burst` is `SGIs/work publications`; publications include SDK tasks,
launcher deferred operations, audio refill triggers, and quiesce requests, so
a value below one shows doorbell coalescing. `sdk_span`, `minigl_span`,
`launcher_span`, `audio_span`, and `svc_span` are the 99th-percentile/maximum
non-preemptible spans for SDK tasks, MiniGL, launcher deferred work, audio
pumping, and sampled API-lock-held SVC work.
`launcher_steps=zero:N/copy:N/map:N/reloc:N/apply:N/alloc:N/other:N`
reports the exact longest tick span observed for each launcher-step kind.
Each field is written only when that kind sets a new maximum; this
attribution is compiled out with `ZZAPP_PERF_COUNTERS=0`.
`audio` is `low_water/starved/underruns`: low-water crossings on both AHI and
card-fabric routes, retryable fabric fill failures, and played underruns.
The zero-underrun gate uses only the final `underruns` value. `tlb` is
instruction/data refills, sampled in the one-second windows that open when a
perf report is requested (reports are ten seconds apart): the counts cover
those windows only, not the full run, and are per-slot totals of
micro-TLB refills observed while the slot held the core.
Histogram percentiles are power-of-two buckets, so the exact maximum is the
final number in each pair or triplet.

With the counters on, an app's end also prints one `[app] sched slot=N` line
next to its `svc` line (`zzapp_kernel_sched_report`). It shows where the app's
time went since `START`, from `zzapp_kernel_now_us`. Times are milliseconds
with three decimals. The report includes the time up to the snapshot; a
stopped app's counters end at the stop. Idle core time is neither system nor
app time and does not count toward a runnable app's wait.

- `run`: on the core until the app parks, is switched away, or stops.
  `wait_sys`: runnable while the system thread had the core (service
  passes). `wait_app`: runnable while another app had it.
  `picks`: times a dispatch gave the app the core.
- `preempt=sys/lag/quantum/other`: times the app was runnable and lost the
  core. `sys` counts the switches to the system thread. `lag`, `quantum` and
  `other` count the pick that then gave the core to another app, by its
  reason: a lagging (woken) app under the wake rule, the smallest virtual run
  time after the quantum ended or the app switched voluntarily, and the API
  lock owner or handoff rules. A wake preemption goes through the system
  thread, so it adds one to `sys` and one to `lag`.
- `wakes`, and `clamps=N/ms`: the wakes whose clamp raised the app's virtual
  run time, and the run time at the app's weight those clamps discarded.
- `defer`: the number of times service was due and its window budget
  (`ZZAPP_KERNEL_SERVICE_LIMIT_MS`) was spent while apps were runnable, and
  this app was the one given the core instead.
- `why=sticky/lag/min/owner/handoff`: the dispatch decisions that gave the
  app the core, by reason, counting the app that keeps the core. `sticky` is
  the active app keeping its quantum, `lag` a lagging thread taking the core
  from it, `min` the smallest virtual run time when no app is active, `owner`
  the API lock owner finishing its call and `handoff` the lock passed to a
  waiter. `time_us` and `should_stop` take no API lock, so an app that only
  polls them never counts in `owner`.
- `yields=R/G/S`: yields the app made (R), the ones a peer was entitled to
  and that put the app behind it for the next pick (G), and the picks that
  passed the app over for a yield while its virtual run time was the smallest
  (S). `hold=N`: picks that kept the active app although this one was behind
  it by less than the wake granularity.
- `weight=W vr=ms floor=ms`: the weight the scheduler used, the app's virtual
  run time at its end and the floor, in run-time milliseconds at weight 1.
  Two apps that share fairly end close together whatever their weights; a
  weight that is not the one asked for shows here.
- `park_<cause>=ms/count`: time parked and the number of parks, for each cause
  that occurred. The causes are `lock` (a block with no wait registered,
  which is the wait for the API lock), the declared waits `file`, `conwr`,
  `conrd`, `dispopen`, `flip`, `audio`, `event`, `sqspace` and `audioreq`,
  and `sleep`.

The counters use two running totals of the core's time, in system and in app
context. An app's wait is the change in those totals from when it becomes
runnable to when it runs, parks again, or stops. A timeout wake found during
dispatch uses the same timestamp as the pick, so a sleeper that runs at once
gets no runnable wait for that dispatch.

`ZZAPP_SVC_PROBES=1` adds SVC probe veneers (`ZZAPP_SVC_PROBE_P0` to
`ZZAPP_SVC_PROBE_P4`) used to characterize bare SVC paths. It defaults to off
and is measurement tooling, not an application ABI. Build and run the
dedicated probe firmware when enabling it; ordinary firmware does not expose
those probe numbers.

### Address spaces and SVC

Each record has a private 16 KiB L1 table at its index in the arena, copied
from a privileged kernel template when the address space is created
(`zzapp_as_pool_l1`, `zzapp_as_create`). The private
virtual window is `0xC0000000`–`0xDFFFFFFF`. Image, heap, and stack are mapped
there as non-global sections, 64 KiB large pages, or 4 KiB small pages as
appropriate, and code regions as sections (see [Code regions](#code-regions)).
The app sees only its private pages plus grants for its
host-visible blocks and owned display surfaces. The rest of DDR,
firmware, devices, and other apps remain privileged-only.

The window has two layouts, chosen by the stack size of the note
(`zzapp_stack_top` and `zzapp_heap_limit` in `zzapp_runtime.h`). Both start
with the image at `0xC0000000` and the heap after it, and both keep the code
areas at `0xD4000000`–`0xDBFFFFFF` (writable view, then executable view) and
the alias range for host-visible blocks at `0xDC000000`–`0xDFDFFFFF`.

| Stack | Heap range ends | Unmapped guard | Stack |
| --- | --- | --- | --- |
| up to 1 MiB | `0xDC000000` (the alias range) | `0xDFE00000`–`0xDFEFFFFF` | `0xDFF00000`–`0xDFFFFFFF` |
| above 1 MiB (up to 64 MiB) | the guard, `0xD4000000` less the stack less 1 MiB | the 1 MiB below the stack | the stack's frames ending at `0xD4000000` |

A 64 MiB stack therefore takes `0xD0000000`–`0xD3FFFFFF`, its guard is
`0xCFF00000`–`0xCFFFFFFF`, and the image and heap share `0xC0000000`–
`0xCFEFFFFF`. The heap never grows into the guard (`aar_heap_grow` answers
`AAR_E_NOMEM` there), and the first code region still ends the heap range at
the code areas when that is lower.

**L2 tables.** One pool of L2 tables serves every address space and the kernel
template. Admission reserves 16 tables for each record: image sections that
mix permissions, the first alias section, and slack (`ZZAPP_AS_L2_RESERVE`). A
record's allocations use its own reserve first and then draw from the shared
remainder, the free tables not promised to another record
(`zzapp_as.c`, `l2_alloc`). A table allocation that cannot be given makes the map
call fail with `ZZAPP_AS_ENOMEM`, leaves the address space intact, and is
counted in `tables_refused`. The one place that cannot report the failure to an
app is the BSP translation-change hook; there the record is stopped with a
forced fault, never the kernel (`zzapp_as_mmu_page_changed`,
`zzapp_host.c`, `table_fault_hook`). Destroying an address space returns every table it
owns. An address space tracks its alias ranges as at most 96 extents
(`ZZAPP_AS_ALIAS_EXTENTS`).

**ASIDs.** Hardware ASIDs 1 to 255 are handed out lazily: a record gets one at
its first dispatch, not at creation (`zzapp_as_switch`).
Assigned ASIDs sit on a least-recently-dispatched list. When none is free, the
least recently dispatched ASID whose owner is not the running record is
stolen: its translations are flushed by ASID, its generation is bumped, the
branch predictors are invalidated, and the old owner finds the generation
mismatch at its next dispatch and takes another ASID
(`zzapp_as_acquire_asid`). A retiring record flushes its ASID by ASID before
the ASID goes back to the free stack, so a free ASID never has live
translations and assigning one needs no flush (`zzapp_as_release_asid`).
The board's record capacity fits in the available ASIDs, so the steal path
does not run. The allocator runs on core 1 with local IRQs masked and takes
no lock; core 0 touches it only with core 1 halted, which resets every ASID
and flushes the TLB (`zzapp_as_reset_asids`).

A host-visible block uses the same mapping as the rest of DDR, Normal
write-back shareable (descriptor `0x15de6`). Zorro III accesses reach DDR
through the Zynq ACP (`m00_axi` of the Zorro master, ARCACHE `0xF` for reads
and AWCACHE `0x3` for writes). The ACP snoops the ARM L1 caches, so neither
side needs ARM cache maintenance. The 68k's own caches are outside the ACP:
a 68k client reads through a cache-inhibited mapping, as `aar.library` does
for the app transport buffers, or maintains its caches itself. The Zorro
master's second port, `m01_axi`, goes to HP1 but only writes video-capture
frames; it carries no Zorro access to the host-visible heap.

The app-facing `aar_api`, `aar_gl` and `aar_ext_zz9000` tables keep the layouts
and `size` semantics of `aar/app.h`, `aar/gl.h` and `aar/ext_zz9000.h`, but
their entries, including `gl_bind_flags` in the extension table, point to
user-RX `svc; bx lr` veneers. The extension table's strings live in the app's
read-only table page. On a user veneer call,
the vector copies the exception frame to that record's kernel stack, switches to
SYS mode, and enables IRQs before invoking the handler. Every SVC handler
checks user pointers against the caller's mappings and permissions before
touching them. Invalid, overflowed, read-only-for-output, device, and
other-app pointers return `AAR_E_FAULT`. Firmware code never becomes a
user-call target.

A GL call with no pointer in any argument (its descriptor marshals nothing:
`glVertex*`, `glTexCoord*`, `glColor*`, `glBegin`, `glEnd`, `glBindTexture`,
`glEnable`, the matrix calls with scalars) takes a short path. Its r0-r3 and
s0-s15 reach the module entry as the veneer saved them (`svc_gl_fast`,
`zzapp_svc_call_regs`); a call with more than four words gets the rest from the
checked user stack. The call still records the client-array state where the
checked path does, still counts in the SVC and GL telemetry, and still goes
through the module's `api_enter`/`api_leave`, so the API lock, the watchdog's
`api_calls` and `in_api`, and the service pass after the call are the same
as on the checked path.
The scalar short path declines calls with pointers, a pending `glGetError`
result, an empty table slot, a stale GL binding or no running app thread.
The checked path handles those cases. The API lock's common case (nobody
else holds or waits for it) uses `zzapp_kernel_api_try_lock` and
`zzapp_kernel_api_try_unlock`; the general lock calls handle contention.

`glVertex3fv` is the one pointer call on that short path, because it is the
most frequent in immediate-mode apps and its pointer is a fixed 12-byte
read-only extent. The extent must be mapped readable for the app
(`zzapp_svc_check_user`, a cross-page extent included). It is copied once,
at any byte alignment, into an aligned kernel frame, and the module entry gets
that copy; the app's pointer is never kept or passed on. The path declines,
before changing anything, for a NULL pointer, an unmapped or unreadable
extent, an empty table slot, a stale GL binding or no running app thread, and
the checked path then returns what it always did, `AAR_E_FAULT` for a bad
pointer. Telemetry counts the call as any other GL call.

`glBitmap` uses three core arguments (signed width and height, then the
bitmap pointer) and four floats in s0-s3. `glDrawPixels` takes its pointer
in the fifth core word on the checked user stack. The resident validates
both input spans against the mirrored unpack state before calling the
module. See [App raster pixels](minigl-module.md#app-raster-pixels) for
supported formats and renderer state.

`aar_gl_bind` and `gl_bind_flags` take the id of the app's open display
(`aar_surface.id`). Any other id, including 0, returns `NULL` (`AAR_E_INVAL`
inside the runtime) before the module is loaded or a GL binding is taken, so the
bind that follows with the right id is not refused as busy.

GL client-array state is per app. `glVertexPointer`, `glColorPointer` and
`glTexCoordPointer` record their pointer without checking it, so a bad pointer
is no error at that call. `DrawArrays` validates every enabled vertex, colour,
and client texture-coordinate element in its requested range. `DrawElements`
also validates its index buffer and every indexed element before MiniGL is
called. An unmapped or changed range, or a pointer that is 0, returns
`AAR_E_FAULT` from the draw and records `GL_INVALID_VALUE` for `glGetError`.

### Frames, commit, and teardown

Private memory is allocated as zeroed 1 MiB frames from aligned 8 MiB
card-pool extents. Admission is atomic: aggregate commit plus the request
must fit in pool free memory after the system reserve and any per-app client
limit. An app commits its image, its stack, and the `min_heap_mib` its note
asks for; there is no fixed per-app memory block. `heap_grow` and
`heap_shrink` add or return whole frames while keeping the heap VA range
fixed, apart from the first code region, which ends the range below the code
area. The image frames are committed by the `LOAD_CHUNK` that completes the
program headers, in a step of their own and unzeroed, because the image
size is not known earlier (`alloc_image_frames` in `zzapp_loader.c`). The
stack and heap frames are committed at `LOAD_END`, all or nothing, in a step
of their own before any zeroing (`map_loaded_image`).

All terminal paths end in one idempotent retire function, `zzapp_rec_retire`,
the only place the resources of an app are returned. Callers that end a
running app first latch the end reason and run the end-of-app services: stop
new calls, wake and cancel waits, quiesce work and DMA holding app pointers,
hand off or unbind display, detach audio, release GL and decoder sessions.
The retire then runs in stages and records the last completed one in the
record, so a restarted core 1 resumes after it (`zzapp_host.c`,
`zzapp_rec.h`): detach the thread from the scheduler, return the
host-visible blocks, grants, the loader's head and side buffers, and the
back buffer, destroy the address
space (alias extents, L2 tables, L1, ASID) and return the L2 reserve, return
the frames to the commit ledger, and finally publish the end reason in the
control block. The record then becomes `RECLAIMED` and keeps its
shell, its handle and its transport blocks until the client releases the
claim (`RELEASE`), which frees the record with a new handle generation. It
runs on core 1, or on core 0 while core 1 is halted. The end reason is the
firmware-latched one, or `EXIT` when none was latched. A claim remains
`STOPPING` until audio teardown is acknowledged and any running deferred load
cancellation completes. An ordinary exit also keeps `STOPPING` until the
client has completed all console output, including bytes still waiting in
the firmware's coalescing ring. The app's frames and tables have already
been returned. Only then does the state read `IDLE`, so a launcher that sees
it can release the claim without losing final output. An explicit `RELEASE`
can discard pending output without waiting for the client. `LIST` and the
control block retain the reason after the app ended. The reasons are none,
normal exit, forced stop, user fault,
stall watchdog, stuck API call, lease loss, Amiga reset, core-1 restart and
quarantined.

A fault retires the app at once. The state reads `IDLE` once the retire is
done, with the end reason `USER_FAULT`; there is no `FAULTED` latch to wait
out. The fault record (class, syndrome, `pstate`, `pc`, `sp`, `lr` and the
fault address) stays in the control block, and `LIST` keeps returning the end
reason, until the client releases the claim.

Only user-mode faults stop a single app. A fault in firmware code restarts
core 1 and ends every app. Per-app 30-second stall and 10-second stuck-call
watchdogs stop only their app. A separate core-0 backstop cold-restarts core 1
after two seconds without both progress and timer ticks; that ends every
live record with the restart reason.

### Code regions

`AAR_GROUP_CODEGEN` is always declared. `aar_code_alloc` takes whole 1 MiB
frames from the commit ledger, zeroed, like heap frames: they count in
`aar_heap_info.committed` and against the private limit, and a refusal of the
ledger is `AAR_E_NOMEM`. An app may hold 64 MiB of code
(`ZZAPP_CODE_LIMIT_BYTES`), or its private limit if that is smaller, in at
most 8 live regions (`ZZAPP_CODE_REGIONS`); `aar_info` reports the limit in
`code_limit` and the bytes held in `code_used`. More bytes, a ninth region or
no run of free slots large enough return `AAR_E_NOMEM`. The region table is
16 bytes of the process record (`zzapp_proc_t.code`); a region's frames are
read back from its executable mapping when it is freed.

The code area is 128 MiB just below the alias window: the writable views at
window offsets `0x14000000`–`0x17FFFFFF` (`0xD4000000`–`0xD7FFFFFF`), the
executable views 64 MiB above them, at `0xD8000000`–`0xDBFFFFFF`. A region
of n frames takes n slots at the same offset in both: a DUAL region maps its
frames once as user read/write sections with XN and once as user read-only
executable sections. An RWX region, which this platform grants, maps them
once at the executable place as user read/write and executable, so
`rw == rx`. Every view is a non-global section in the app's ASID. The first
region of an app stops its heap below the code area (`proc->heap_limit`
becomes `0x14000000`, 320 MiB from the window base); a heap that has already
grown past that point makes `aar_code_alloc` return `AAR_E_NOMEM`. An app
that never allocates a region keeps the heap's full range up to the alias
window. Before the call returns, the runtime cleans the L1 data cache by set
and way and invalidates the instruction cache and branch predictor of
core 1, so no line of the zeroing or of an earlier owner of the frames can be
fetched (`zzapp_as_code_fresh`).

`aar_code_sync` is a fast SVC: it takes no API lock, because it reads only
the app's own region table, which changes only in the app's own calls. The
range must lie inside the executable view of one live region, else
`AAR_E_INVAL`. The handler runs on core 1 in the app's address space and
works on the executable view by MVA, with the line sizes from CTR: DCCMVAU
over the range (clean to the point of unification, L2 on this board), DSB,
ICIMVAU and BPIMVA over the range, DSB, ISB (`zzapp_as_code_sync`). A range
of 64 KiB or more (`ZZAPP_AS_CODE_SYNC_WHOLE_BYTES`) cleans the L1 data
cache by set and way and uses ICIALLU and BPIALL instead.
`aar_code_sync_all` does the same for the region whose executable base
`region->rx` names. Apps run on core 1 only, so no other core's caches take
part.

`aar_code_free` unmaps both views, with a TLB invalidation by MVA for every
section, and returns the frames to the ledger; a pointer that is not a live
region's executable base returns `AAR_E_INVAL`. The descriptor is zeroed
after the views are gone, so a descriptor with any byte inside either view
of the region it names returns `AAR_E_INVAL` and frees nothing; the SVC
layer checks this before the call (`code_free_in_own_region` in
`zzapp_svc.c`), for the read-only rx view as well. Exit, stop and fault free
every region in the ordinary retire: destroying the address space drops the
mappings and its ASID, and the ledger takes back every frame of the record.
A fault in generated code is an ordinary user fault of that app: a fetch
from the writable view is a permission fault on an XN section, a store
through the executable view a permission fault on a read-only one.

## App interface

The firmware implements the AAR app table (`aar_api`, `aar/app.h`), the GL
table (`aar_gl`, `aar/gl.h`) and the ZZ9000 extension table
(`aar_ext_zz9000`, `aar/ext_zz9000.h`) on the process records and the
transport described below. Calls are `aar_*`, constants `AAR_*`, status
codes `AAR_E_*`. The firmware's hardware names (`ZZ_*` audio, Ethernet,
RasterIX and MiniGL registers) are unchanged. `QUERY` reports the API in its
ABI major and minor words (`ZZAPP_ABI_MAJOR`, `ZZAPP_ABI_MINOR`). The Amiga
platform adapter claims a card that reports major 0 and a minor from 6
(`AAR_API_MINOR_OLDEST`) to its own. It rejects any other version before
claiming a slot. A library of minor 8 or later names its own minor in the
`QUERY` request (`ZZAPP_QUERY_REQ_MINOR`)
and the card reports the lower of the two; a request without it, from a
library of minor 7, gets minor 7 (`ZZAPP_ABI_MINOR_UNNAMED`), so that library
still claims this firmware. Minor 8 adds `RELR` support to the image rules.
Minor 9 adds the optional `AAR_DISPCAP_RENDER_AHEAD` window capability.
Neither changes the app table layout. Minor 10 appends the optional
`random_bytes` slot (see Random bytes below). `AARInfo.api_minor` is
the lower of the card's minor and the library's, so an app on a minor-6 card
sees 6. A library of the 0.6 SDK accepts only minor 6, so it does not claim
this firmware.

**Groups.** `aar_api.groups` and `aar_info.groups` report the same mask:
`AAR_GROUP_INPUT` and `AAR_GROUP_SERVICES` always, and `AAR_GROUP_DISPLAY`,
`AAR_GROUP_AUDIO`, `AAR_GROUP_GL`, `AAR_GROUP_NET`, `AAR_GROUP_CODEGEN` and
`AAR_GROUP_BLOCK` when the firmware capability word has the matching bit.
The firmware always sets `ZZAPP_CAP_CODEGEN`, and sets `ZZAPP_CAP_BLOCK`
while the SD card holds a mounted FAT volume (see Block stores below). The
same word goes to the client in `QUERY`, so `aar.library` reports the same
groups in `AARInfo.groups`; the client serves no part of code regions or
block stores. The mask is authoritative in both
directions (spec 3.3 rule 2):
every slot of a group whose bit is clear is `NULL` in the table the app gets,
and `zzapp_api_table()` builds that table from the runtime mask. `INPUT` has
no slots. On the card route the runtime counts played underruns in the
ring header (`AAR_AUDIO_RING_UNDERRUNS`, a little-endian word beside
`read_frame`), where the app and the client read them; on the AHI route the
client counts them there. `audio_stats` returns that word (`AAR_E_INVAL`
without an open stream).

**Audio routes.** The default card route (`PLATFORM`) needs a ZZ9000AX.
If the firmware detects no AX codec, `aar_audio_open` returns `AAR_E_NOSYS`
on that route. To play without a ZZ9000AX, pass `AUDIO=AHI` to `aar-run`
or set `AAR_TAG_AUDIO_ROUTE` to `AAR_AUDIO_ROUTE_AHI` before loading the app.

Both routes support stereo S16LE at 22,050, 44,100 or 48,000 Hz. A successful
open grants the requested rate. Other rates or channel counts return
`AAR_E_INVAL`. Each app can have one stream open. The card route allows
up to two AAR streams across all apps. The ZZ9000AX fabric
plays at 48,000 Hz. A 22,050 or 44,100 Hz stream needs one of the fabric's
two converter slots, shared with other fabric producers, and gets
`AAR_E_BUSY` when both are in use. A 48,000 Hz stream bypasses conversion
and can open if a card stream slot is free.

The card route pulls an app ring in whole periods of `rate / 50` frames (882
at 44,100 Hz) and counts a period it had to leave silent as a played
underrun: one the output reached unfilled, and one another fabric producer
(the AHI driver, another app) filled while the ring held less than a
period. When a tail shorter than a period is still queued and the write
cursor is unchanged across two consecutive audio interrupts, the fabric
plays the tail zero-padded without counting an underrun for that period.
The startup check before the first interrupt does not start that timer.
Short sounds can play and a stream can drain while its ring stays open.
`aar_audio_close` detaches immediately and drops any audio still queued.

On the `AUDIO=AHI` route, the runtime names the ring and its rate in
`AUDIO_OPEN`. The launcher echoes that rate and sends it to `ahi.device`
as the source frequency. AHI resamples to the selected unit's output rate
as needed.

**Random bytes.** `aar_random_bytes` (`random_source.c`) is an HMAC-DRBG with
SHA-256 (NIST SP 800-90A). The firmware seeds it once per card start, before
core 1 runs, from the noise of the XADC's temperature channel. It turns the
converter's averaging off, reads 4096 conversions 10 us apart and writes the
default mode back, which takes about 42 ms. SHA-256 condenses each half of the
samples to 256 bits. The timer value goes into the seed too and counts for no
entropy.

The samples pass the repetition count and adaptive proportion tests of
SP 800-90B, set for 1 bit of entropy per sample and a false alarm rate of
2^-30. If a test fails, or the XADC does not start, the slot is `NULL` until
the next card start and apps get `AAR_E_NOSYS`. The UART shows
`[random] seeded from XADC noise` or `[random] unavailable` with the reason.
The generator's state is in firmware memory, which apps cannot read, and it
changes after every call.

Two cards have been measured, one million samples per recording. The NIST
estimator gave 1.87 bits per sample for this channel on the first card, warm,
and at least 1.73 on the second, at about 42 and 57 degrees C.

**Amiga services.** File mutations, volume queries, file comments, wall
time, locale, environment and clipboard calls use the same parked request
path as file reads. The launcher applies its configured root and access
policy. An environment value larger than the transport buffer can be
counted but not returned whole; clipboard transfers use successive chunks.
A file comment is at most `AAR_FILE_COMMENT_MAX` (79) native bytes with no
NUL and no terminator. `aar_file_get_comment` sends the path and the
capacity (`min(bytes, 79)`) in one request, copies the bytes the client
writes over the start of the buffer, and answers `AAR_E_NOSPC` with the
full length when the capacity was short; a length above 79, or one that
disagrees with the result, is `AAR_E_IO`. `aar_file_set_comment` sends the
path, a NUL and the comment as one buffer; more than 79 bytes or an
embedded NUL is `AAR_E_INVAL` before anything is sent. A client that does
not serve either request answers `AAR_E_NOSYS`.

**Display.** A WINDOW or SCALED grant names off-screen buffers. Firmware
does not point scanout at them, and records presentation when the client
acknowledges a completed flip, or, for a scaled screen the card draws
itself, when it has drawn the frame (see
[Card-drawn scaled displays](#card-drawn-scaled-displays)). Direct scanout
records it when the new address is latched. Each display leases the pages
of its front, back and optional spare buffers separately. Apps can open
windows at the same time when those pages are disjoint, even if a window's
front and back are in
different memory pools. An open that would share buffer pages with another
app returns `AAR_E_BUSY`.

`aar_display_wait_vblank` waits for the ZZ9000 blank
when the card scans out the app's display. For WINDOW or SCALED displays it
asks the client and can return `AAR_E_NOSYS`, unless the client set
`AAR_DISP_REPLY_SCANOUT` in the `DISPLAY_OPEN` reply flags. Then
`AAR_R_DISPLAY_OPEN_SPARE` is not an app buffer: it is the card address of
the P96 screen that owns the window, kept only to compare with the scanout
address at the ZZ9000 blank. The wait is native and returns `AAR_OK` only for
a blank that scans out exactly that screen; any other scanout, including
staging memory and the app's own surface, does not count. Stop and timeout
behave as for direct scanout, and flips keep the client's completion. The
screen is kept across `aar_display_resize` and dropped at close. An address
outside the P96 window, equal to the app's front or back buffer, or a flag on
a direct-scanout open is ignored and the wait is delegated to the client;
the open does not fail. `aar_display_vsync` remains a
pacing hint. Unbind GL before calling `aar_display_resize`: an active GL
binding owns render targets sized for the old surface and returns
`AAR_E_BUSY` on resize. The resize unmaps the old buffers before it writes
the new `aar_surface`, so an `out` record with any byte inside the mapping
of a buffer of the display returns `AAR_E_INVAL` before anything is asked of
the client.

For [per-frame feedback](https://github.com/BlitterStudio/aar/blob/main/spec/aar.md#per-frame-present-feedback),
firmware keeps the frame ID with the pending operation. A native LATEST
frame settles when replaced or when its address is latched. A windowed blit
settles when the client acknowledges it. If the client has only submitted
a direct-scanout flip, firmware waits up to 100 ms for the address to reach
scanout. A timeout releases the buffer without recording a successful
present. If the client never replies or a LATEST frame never latches within
30 s, firmware records a timeout result without releasing the buffer.
An acknowledgement timestamp is not a physical scanout measurement.

`aar_display_set_menu` is optional and requires both DISPLAY and INPUT.
Firmware checks that the surface ID names the app's active display. The SVC
copies the app's entry array and bounded labels before the service uses them.
Unreadable app memory returns `AAR_E_FAULT`. A bad surface ID or malformed
strip returns `AAR_E_INVAL` without posting a request.

Firmware sends `AAR_OP_DISPLAY_MENU` with the client's display ID in arg 0
and no other arguments or flags. The payload is a sequence of records:
kind (one byte), flags (one byte), command ID (big-endian 16-bit), shortcut
(one byte), label size (one byte), then the UTF-8 label bytes without a
terminator. The limit is 32 entries, 63 bytes per label and 1024 bytes for
all records including their headers. Removal has zero payload bytes and no
buffer token. The client owns the native window and returns `AAR_E_NOSYS`
when it cannot provide menus for that display. Firmware does not time out a
menu update: Intuition may wait for a menu in use to close before replacing
it. The wait still ends on a stop or loss of the claim.

The client sends menu picks as `AAR_EV_MENU` on the regular input event
queue. An event already queued keeps its app command ID across menu
replacement or removal and is subject to the usual event drop rules.

**GL.** The optional [MiniGL module](minigl-module.md#contexts-and-aar-apps)
exposes its supported GL 1.1 additions through the AAR table. Test the
table slot before calling an optional operation. Display lists need both
BOOT and MINIGL.ZZM with [app-host 4.3 support](minigl-module.md#app-display-lists).
The attribute stack is unavailable.

To require a four-bit stencil attachment, pass `AAR_ZZ9000_GL_BIND_STENCIL4`
to `aar_zz9000_gl_bind_flags`. If the module cannot supply stencil,
the bind fails and returns no table. The ordinary `aar_gl_bind` uses no
stencil attachment. See the [MiniGL module's stencil limits](minigl-module.md#app-stencil).

### Card-local window copies

For an unscaled window on the same Zorro III ZZ9000, `aar-run` can copy
frames on the card without reading pixels over Zorro. The app's pixel
format must match the Picasso96 screen. The client checks that the installed
`aar.library` extension table covers `surface_can_copy` and `surface_copy`.
The adapter checks the screen's board memory base against the attached card
and probes the firmware's copy status.

When it can stage a frame on the card, `aar-run` tries to allocate two
stable shared buffers at open and resize. The app draws into the back
buffer and the two trade places on successful flip completion. If the second
allocation fails or the launcher uses `DISPLAY=SINGLE`, the runtime copies
each frame from a private back buffer into one shared buffer.

Check `surface.caps` after each open or resize. Firmware passes on
`AAR_DISPCAP_RENDER_AHEAD` only when the client grants it for an unscaled
window with two non-overlapping shared buffers and the app did not request
`AAR_DISPLAY_LATEST`. A screen address in `SPARE` for `AAR_DISP_REPLY_SCANOUT`
does not count as a third buffer.

With this capability, once `aar_display_flip_async` or an `AAR_PRESENT_ASYNC`
present succeeds, the app may draw the next frame into the old `front` with
the same pitch and layout. Leave the submitted `back` untouched. Wait for
`aar_display_flip_idle` before refreshing, resizing or submitting again.
After a successful copy, `aar_display_refresh` returns the old `front` as
`back`, with the new drawing intact. If the copy failed and `back` points
elsewhere, redraw there. Without the capability, wait for idle and refresh
before drawing again. This permission does not apply to GL swaps.

With two shared buffers, `aar-run` can copy the submitted frame straight
to the locked screen bitmap when one visible clip rectangle covers the
drawing area. It checks visibility again under the window layer lock after
waiting for the beam and holds that lock until the copy finishes.

The firmware checks whether the destination in Picasso96 VRAM overlaps
the region the display DMA reads. During screen dragging it checks both
screens. For visible copies it writes rows through a non-cacheable
mapping so the display can read them from DDR without
waiting for a cache eviction or the next vertical blank. For wide windows
with gaps between rows, the firmware prefetches source pixels while it
copies each row. It leaves the gaps untouched. Before each copy it writes
back and invalidates cached data, including any pixels that share
a cache line with the window edges. For large copies, each ARM core flushes
its own L1 cache before the firmware flushes the shared L2. If the second
core is busy or misses the deadline, the firmware flushes the destination
by address on both cores instead. It drains pending writes before replying.
If the mapping was unavailable at boot, the firmware writes through the
caches and cleans the destination on completion. Off-screen staging buffers
and the app's source buffer keep their normal cached mappings.

If part of the picture is hidden, the direct copy fails or only one shared
buffer is available, `aar-run` copies into a locked staging bitmap instead.
It unlocks the bitmap before calling `BltBitMapRastPort` so Picasso96 can
clip the frame and restore hidden pixels when the window is uncovered.
If the card cannot stage the frame, the client uses `p96WritePixelArray`.

The client keeps the source live and the destination bitmap locked while
`surface_copy` runs. The firmware copy does not convert pixels, manage
layers, or acknowledge the app's flip. `surface_copy` returns `AAR_OK`
after the card finishes writing the destination, `AAR_E_NOSYS` if the copy
facility is unavailable, or `AAR_E_INVAL` for an invalid span or copy
geometry.

The source may start anywhere inside a live allocation in the host-visible
heap: a buffer from `surface_alloc` or a block the app got from
`aar_shared_alloc`. The rows have to end inside the same allocation. The same
goes for a destination bitmap in that heap. Firmware up to 3.0.0-rc2 only takes
the first byte of an allocation and answers `AAR_E_INVAL` for anything else.

The private register block starts at `cd_BoardAddr + 0x11c`, in the
firmware-serviced register page, not the direct FPGA register page. The
offsets below are relative to `cd_BoardAddr`. The client checks support with
an aligned 32-bit read of `0x12c`; the upper word must be `0x4152`. Zorro II
and older firmware return zero there. This check is independent of the AAR
and mailbox ABI versions.

| Offset | Access | Value |
| --- | --- | --- |
| `0x11c` | write 16-bit | Upper word of source board offset |
| `0x11e` | write 16-bit | Lower word of source board offset |
| `0x120` | write 16-bit | Upper word of destination board offset |
| `0x122` | write 16-bit | Lower word of destination board offset |
| `0x124` | write 16-bit | Source pitch in bytes |
| `0x126` | write 16-bit | Destination pitch in bytes |
| `0x128` | write 16-bit | Bytes to copy per row, 1 to 16384 |
| `0x12a` | write 16-bit | Row count, 1 to 4096; commits the copy |
| `0x12c` | read 32-bit | `0x41520000` on success; `0x41520001` before the first copy or after refusal |
| `0x130` | read 32-bit | `0x5642` in the upper word; time to the next vertical blank in the lower word (below) |
| `0x134` | write 16-bit | Scale target rows, 0 to 4096; commits a scale target (see [Card-drawn scaled displays](#card-drawn-scaled-displays)) |
| `0x134` | read 32-bit | `0x53540000` after an accepted scale target; `0x53540001` before the first or after a refusal |

Both address fields use SDK board offsets: the ARM address is the offset
plus `ADDR_ADJ`. Each pitch must be at least the copy width; the 16-bit
registers limit it to 65535 bytes. Each span extends from the first byte
through the last copied byte, including any gaps between rows, and the spans
must not overlap. The source must start at a live host-heap allocation that
covers its span. The destination must fit in Picasso96 VRAM or start at a
live host-heap allocation that covers its span. Fixed control reservations
are excluded. The adapter checks both pitched spans against the card
aperture before it writes the registers, and the firmware validates both
spans before writing any bytes and leaves row padding untouched.

The client serializes the parameter writes, commit and status read with
other users of this register block, and keeps both buffers live through
completion. Only the register packet and its completion read exclude Amiga
task switches; the adapter does not take a mailbox lock or wait for a task
during that interval. The firmware completes the copy before serving the
status read, so there is no pending state to poll.

The extension table's `scanout_blank_in` tells the client when the card's
output next starts a vertical blank. For `AAR_DISPLAY_VSYNC`, the client
uses this timing and the duration of recent copies to start the visible
copy behind the beam. For direct copies, `aar-run` estimates how long the
card spends preparing the destination from the bitmap pitch, row width
and height. It can shorten that estimate when even the longest recent
copy leaves less time for preparation after transferring the pixels.

For large windows that fill most of each bitmap row, a slowdown while
writing pixels can otherwise cost a refresh. If all eight recent direct
copies were too quick to suggest a full cache walk, `aar-run` estimates
the delay before the first write from the shortest copy, with extra time
for jitter. It still uses the longest copy to predict when the last row
will finish. To avoid catching up with the beam, it also allows for a
fast pixel transfer even when the last few copies were slow.

When an app requests a flip every other refresh (30 fps at 60 Hz), a
direct copy can start a refresh early once a slow copy drops out of the
timing samples. That can leave one frame on screen for one refresh and
the next for three. After two consecutive intervals at this rate,
`aar-run` normally defers an early copy by one refresh. It occasionally
tries the earlier start so an app that waits for each flip can speed up.
Moving the window vertically resets this pacing.

After a late wake or a missed timing sample followed by a successful
blank wait, `aar-run` checks the beam again before locking the window.
If taking the layer and bitmap locks leaves too little time to start
the copy, `aar-run` releases both locks and schedules the copy again.
If it misses the second interval, it uses the staging bitmap.

A change of size or a switch between direct and staged copies resets the
timing samples. Until it has a sample, `aar-run` estimates the duration of
a direct copy from the number of pixel bytes. The first staged copy waits
for the blank.

`WaitTOF` follows the Amiga's own display, which has no fixed phase to the
card's HDMI output. The adapter qualifies the screen the same way as
`surface_can_copy` and makes one aligned 32-bit read of `0x130`, without a
lock. It returns `AAR_OK` with the lower word in microseconds: 0 while the
output is in its vertical blank, else the time until the next blank starts,
less than one frame. It returns `AAR_E_NOSYS` with zero microseconds for a
screen on another card, an upper word other than `0x5642`, or a lower word
of `0xffff`. Older firmware reads zero at `0x130`, and so does Zorro II;
the library attaches only to the Zorro III card in any case.

For the 0, the firmware reads the live vertical blank bit, the same one as
`REG_ZZ_VBLANK_STATUS`. Otherwise it counts from the last vblank interrupt
of the RTG output, which comes on the first vsync line, after the front
porch. The timing of the mode last set (total pixels and lines, pixel
clock) gives the start of that blank and the frame period, counted on the
Cortex-A9 global timer. A missed interrupt does not shift the count, since
the output keeps its period. The lower word is `0xffff` while video
capture owns the output, after a mode change until the first vblank
interrupt of the new mode, when the last interrupt is four or more frames
old, and for modes whose frame is longer than 65534 microseconds. It is
also `0xffff` while a screen split line set in a taller mode lies below the
picture: its interrupt comes inside the blank and cannot be told from the
vblank one. The next vblank interrupt takes the line out, and the one after
that counts again. Reading the register does not wait for anything. The
arithmetic is in `scanout_blank.h`.

### Card-drawn scaled displays

A display opened with `AAR_DISPLAY_SCALE` and no window gets a Picasso96
screen of its own at the Workbench size, and its frames are scaled to fit it
with the aspect ratio kept. Drawn by `aar-run` on the 68k, a 384x224 frame
scaled to 1920x1080 took about two seconds. On the same Zorro III card the
runtime draws them itself on core 1, straight into the screen's bitmap.

Before `aar-run` answers `DISPLAY_OPEN`, it calls the extension table's
`surface_scale_target` with the surface, the first byte of the rectangle of
the screen bitmap that the frame fills, the bitmap's pitch, and the
rectangle's width in bytes and height. It clears the rest of the screen.
The adapter checks the spans against the card aperture and writes the
window copy registers: the source (`0x11c`, `0x11e`), the rectangle's first
byte (`0x120`, `0x122`), the destination pitch (`0x126`) and the width in
bytes (`0x128`). The row count written to `0x134` commits it, and the status
at `0x134` says whether the firmware took it. Older firmware reads zero
there, and the adapter answers `AAR_E_NOSYS` without writing anything. The
firmware takes a target only for a live host-heap allocation as source and
a rectangle inside Picasso96 VRAM, at most 4096 rows of at most 16384
bytes. It keeps four targets that no display has taken yet; a fifth pushes
out the oldest, and an Amiga reset drops them all. Rows 0 drops the target
named for that source; `aar-run` sends it when it frees the surface.

The open's bind takes the target named for its front buffer, if the display
is SCALED without WINDOW and the width is whole pixels of the surface
format. Each flip then scales the app's back buffer into the rectangle on
the app's core: nearest neighbour, the source pixel under each destination
pixel's centre, the same pixels `aar-run` picks, so its pointer positions
match the picture. When the widths match, the core copies each selected
row directly. Otherwise it scales each selected source row once into a
line buffer and copies it to the destination rows that repeat it.

When enlarging a frame horizontally, the core can work out which pixels to
pick once per flip and reuse those positions for every row. It does this
when the source row has at least 16 bytes and both images have at least
eight rows. Smaller images and reductions use the same pixel centres.

The core writes the rectangle through a second, non-cacheable mapping of P96 VRAM
(`P96_VRAM_NC_ALIAS` in `memorymap.h`), so the rows reach DDR in order as
they are drawn; through the caches, rows the L2 kept until the clean after
the frame were scanned out stale in the top and middle of the screen. The
bind first writes back and drops any cached line of the rectangle. Then the
flip is complete: `aar_display_flip` returns, `aar_display_flip_idle`
answers 1, and a tracked frame is `AAR_PRESENT_ACKNOWLEDGED`, without a
request to the client. A blocking flip of a display opened with
`AAR_DISPLAY_VSYNC` and not `AAR_DISPLAY_LATEST` first waits for a blank
of the screen that `aar-run` named with `AAR_DISP_REPLY_SCANOUT` (at most
50 ms), unless the app's own `aar_display_wait_vblank` returned less than
2 ms before and no flip has used that blank yet. A blank the previous flip
waited for does not count. The drawing runs from the top down faster than the beam, so it
stays ahead of it. Asynchronous flips and LATEST displays draw at once,
into the rectangle the beam is scanning, so their frames can tear. A scaled
display that must not tear is opened with `AAR_DISPLAY_VSYNC` and presents
with blocking flips. A LATEST request is granted, since no frame is ever
pending, and `aar_display_latest_dropped` stays 0. A palette change is not held for
the next frame: `AAR_DISPCAP_PALETTE_SYNC` is not granted, as on the
mailbox display.

The runtime writes the screen's bitmap while the app's display is open,
as an app on a whole-mode screen writes its pages: `aar-run` keeps the
screen open until the app's display is closed or the app has ended. A
display without a target, a scaled window, or a client without the
extension field keeps the client's drawing.

### Direct presentation on the mailbox display

An ARM app can request `AAR_ZZ9000_GL_BIND_DIRECT_PRESENT` on a
`AAR_DISPCAP_LATEST` display. MiniGL needs three separate RGB565 buffers
aligned to 256 bytes, a pitch of `width * 2`, and a frame length that is a
multiple of the 32-byte cache line. Queued direct targets still require
2 KiB alignment. RGB565 LE needs no byte swap. RGB565 BE uses the copy path
if the RasterIX colour byte-swap control bit does not read back after it is
set at idle. Other pixel layouts also use copy. The optional MiniGL host
table V4.1 supplies the three pages, owned-buffer query, explicit present
and lease calls. A V4.0 BOOT with a newer module, or an older module with
a V4.1 BOOT, still presents by copy on LATEST. Queued presentation does
not use this lease.

RasterIX renders into a page owned by the app. Swap submits completed frames
in order and picks an owned page that holds no unfinished frame. A frame
that is still unfinished when its swap returns can be submitted later,
[without another swap](minigl-module.md#contexts-and-aar-apps). If no page
is free, either a finished frame replacing the pending flip or a vertical
blank can free one. Scanout never takes a page RasterIX still writes. The
direct handoff does no pixel copy or cache maintenance. CPU reads invalidate
first because RasterIX writes through an HP port. In a binding without
stencil, software fallback draws to a private target that is copied into
its matching page and cleaned on present. The engine drains before
changes between BE and private LE output.

Do not write the surface through its CPU aliases while direct GL is bound.
Ordinary display flips and display close return `AAR_E_BUSY` until GL is
unbound. Teardown drains RasterIX before releasing the lease; if the engine
cannot be stopped, firmware keeps the surface reserved and does not report
the app as retired. Recovery may require a coordinated Amiga and card reset.

### Images, events, files and services

**Image rules.** The loader reads an ELF32 ARM `ET_DYN` image. `e_flags` must
say EABI version 5 and hard float, and must not say soft float; any other
value is `AAR_E_INVAL`. The image has exactly one `PT_DYNAMIC`, even when it
has no relocations; without one, or with two, the load is `AAR_E_INVAL`.
Relocations are `R_ARM_RELATIVE` entries from `DT_REL` and `DT_RELA`, and,
in an image whose note declares minor 8 or later, the words of a `DT_RELR`
table. A `RELR` table needs all three of `DT_RELR`, `DT_RELRSZ` and
`DT_RELRENT`, an entry size of 4, and a size and an address that are
multiples of 4; a word with bit 0 clear relocates the word at that address,
and bits 1 to 31 of a word with bit 0 set relocate the 31 words after the
next address, as spec 2.2 rule 5 describes. The first word must be an
address. A `RELR` table in an image of a lower minor is `AAR_E_INVAL`, not
`AAR_E_VERSION`, as is any broken tag set. The target of each relocation
(`r_offset`, or a word a `RELR` table names) must be a whole, 4-byte aligned
word inside the memory of one `PT_LOAD` segment (`p_vaddr` up to `p_vaddr +
p_memsz`); a target in a gap between segments, past the last segment's end, or
straddling it is `AAR_E_INVAL`, and the check runs over the whole tables
before any relocation is applied. `DT_REL`, `DT_RELA` and `DT_RELR` name
virtual addresses, so a table must lie inside the file bytes of one `PT_LOAD`
segment (`p_vaddr` up to `p_vaddr + p_filesz`), where the SDK linker
scripts put `.rel.dyn`; a table anywhere else is `AAR_E_INVAL`. The loader
reads the tables in the app's memory at the virtual addresses the tags name
(not by file offset: two `PT_LOAD` segments may map the same file bytes),
once to check every relocation and once to apply them, `REL`, then `RELA`,
then `RELR`, and copies nothing out, so the number of relocations is limited
only by the image (the full FBNeo image has about a million). A pass checks
at most 512 relocations or applies at most 256; a `RELR` word counts the
relocations it names, and at least 1. Because a table is applied in place, a
relocation whose target is a word of any of the three tables is
`AAR_E_INVAL`; linkers do not write one.
`e_entry` must be even and inside a `PF_X` segment (`AAR_E_INVAL`).

**Note v1.** An image must carry exactly one AAR note (owner `AAR`, type 1, a
40-byte descriptor of ten little-endian words), found in a `PT_NOTE` segment.
A note that only a section header names is not found. No note, a second AAR
note, or a descriptor of the wrong size returns `AAR_E_INVAL`. The descriptor
must have magic `0x4E524141`, format version 1, and a zero reserved word.
`stack_bytes` must be 0 for the default 1 MiB, or a multiple of 16 from
64 KiB to 64 MiB (`ZZAPP_STACK_MAX`). Violating any of those rules returns
`AAR_E_INVAL`. A stack above 1 MiB sits below the code areas (see
[Address spaces and SVC](#address-spaces-and-svc)), and an image that ends
above the guard below such a stack is `AAR_E_INVAL`. The stack counts in
the commit with the image and the minimum heap. A profile other than A32
returns `AAR_E_PROFILE`.

Once the image is structurally valid, a different `api_major` or an
`api_minor` outside the inclusive range `AAR_API_MINOR_OLDEST` through
`AAR_API_MINOR` returns `AAR_E_VERSION`. This firmware accepts API 0.6 to 0.10.
Each `groups_required` bit must be present in the runtime mask
(`AAR_E_NOGROUP`), and `min_heap_mib` must fit within the 512 MiB private
window (`AAR_E_NOMEM`).

The mailbox maps `AAR_E_INVAL`, `AAR_E_PROFILE`, and `AAR_E_VERSION` to
`BAD_REQUEST`, `AAR_E_NOGROUP` to `UNSUPPORTED`, and `AAR_E_NOMEM` to
`NO_MEMORY`. The refusal reply carries the AAR error code too (see
`LOAD_END` below). Profile, API version and group refusals print their
reason in the `[app] reject op` line. The groups a note names (required and
optional) set the display, audio and GL bits of `AAR_CB_FLAGS`, which the
client reads.
An image without a v1 note does not load.

**Events.** `aar_event_poll` always delivers `AAR_EV_STOP` and
`AAR_EV_LOW_MEMORY`, and delivers the client's key, mouse, joystick and
break events only when the runtime has `AAR_GROUP_INPUT`. One stop request
yields one stop event: the firmware queues it itself, and the client's own
stop event for the same request counts as that delivery, so the second is
dropped. A client STOP event that arrives while no stop is requested is
delivered as an ordinary event and is not the delivery of a request made
later, which still gets its own event. The poll latches the client's stop
word first, so the event is queued at once. The low-memory event carries no
fields other than its type.

**Files.** The open flags travel unchanged from the app to the client, in
the request's `AAR_A_FILE_OPEN_FLAGS` argument: `AAR_FILE_READ` 1, `WRITE` 2,
`CREATE` 4 (create if missing, keep an existing file), `TRUNCATE` 8, `EXCL` 16
(with `CREATE`, fail when the file exists). The firmware refuses an invalid
combination with `AAR_E_INVAL` before it reaches the client: an unknown bit,
neither `READ` nor `WRITE`, `CREATE` or `TRUNCATE` without `WRITE`, or `EXCL`
without `CREATE`. Create-or-replace is `CREATE | TRUNCATE`. Paths and names
travel as NUL-terminated bytes in the 1 KiB scratch area of the service block.
Reads and writes move through the data block, one request per chunk. An id
starts at 256 KiB per chunk; a full chunk that the client answered within 1 s
doubles the next, up to 4 MiB, and one that took over 2 s halves it, so a slow
volume stays well inside the 30 s a request waits. When the heap or the shared
limit has no room for a large block, a smaller one down to 256 KiB is used, and
a block above 256 KiB is returned when the call that grew it ends. The firmware keeps the `READ` and `WRITE` bits of each open
(`file_access` in the services state, one byte per id). `aar_file_write`
through an id opened without `WRITE` and `aar_file_read` through an id opened
without `READ` return `AAR_E_BADF` before any request is posted, and the
count out is 0, also for a length of 0. A reused id number takes the flags of
its new open.

`aar_file_request` asks the Amiga client for a single native Open or Save As
path. It does not open or create a file. A client without a requester returns
`AAR_E_NOSYS`. The firmware passes through a denial from the launcher's path
policy (`AAR_E_ACCES`). An unanswered requester returns `AAR_E_IO` on stop;
the late reply cannot write into app memory.

`aar_requester` asks the Amiga client to show a native message dialog. It
uses an appended API 0.6 slot with no group bit. The wrapper checks that
the slot is present; a client without the request handler returns
`AAR_E_NOSYS`. Pass UTF-8 for the optional title, message text, and button
labels. The client treats the message and labels as literal text. See the
[AAR app API](https://github.com/BlitterStudio/aar/blob/main/docs/aar-api.md)
for the input limits. Before posting, the firmware rejects invalid lengths
and button separators with `AAR_E_INVAL`. On `AAR_OK` the app gets the
selected button's 1-based index. There is no implicit cancel button. On stop,
the client closes an open dialog and the firmware ends an unanswered wait
with `AAR_E_IO`. Anything other than a valid selection leaves the app's
choice unchanged.

**Network.** The 14 `aar_net_*` calls follow the audio decoder slots and
precede the asynchronous file slots in the 112-slot app table. The Amiga
client serves the calls using its TCP/IP stack. With `aar-run`, pass `NET`
to allow networking; otherwise the client refuses it with `AAR_E_ACCES`.
A client without network support returns `AAR_E_NOSYS`.

An app can hold 16 open files and 16 open sockets at the same time. They
use one id space. File calls reject socket ids with `AAR_E_BADF`, and
socket calls reject file ids. Directory list ids are separate. A failed
accept releases its reserved id when the client reports failure. A native
close error still frees the socket id. On app exit the runtime clears its
ids and the client closes the native sockets.

Send and receive each use one request of up to 256 KiB, including the
24-byte address record when present. Apps must check the returned byte
count. Poll uses big-endian records and an empty poll sends only the
timeout. Resolve sends the host name and receives address records in the
same staging buffer. See the [AAR standard](https://github.com/BlitterStudio/aar/blob/main/spec/aar.md)
for socket options, address families, and the client timeout rules.

**Block stores.** The nine `aar_block_*` calls of `AAR_GROUP_BLOCK` (spec
8.11) are the last slots of the table (103 to 111). A store is a
preallocated image file in the folder `AAR/BLOCK` at the root of the SD
card's FAT partition, and its name is the file's 8.3 name: at most eight
characters, an optional dot and at most three more, from the characters the
standard allows. `block_list` reports the names in upper case, and names
compare without regard to case. A name the standard accepts that is not an
8.3 name is `AAR_E_NOENT`, as is anything that is not a store: a file whose
size is 0 or not whole 512-byte sectors, a directory, a file outside the
folder, and the HDF that `zzsd.device` serves. The user makes, deletes and
protects stores with
[`zz9k-blockstore`](../sdk/docs/zz9k-blockstore.md); the firmware never
creates the folder itself. The FAT read-only attribute is
`AAR_BLOCKF_READONLY`, and a write open of such a store is `AAR_E_ACCES`.

`aar_block_open` resolves the file's cluster chain into an extent map of at
most 512 runs; a chain that needs more is refused with `AAR_E_IO`. Every
read and write after that is raw sector I/O inside the map, so a store
never grows and no write reaches FAT metadata, another file or `BOOT.bin`.
Sectors are 512 bytes and `max_sectors` is 128 (64 KiB). Readers of a store
share it; a write open is exclusive against every other open by any app and
against the administration ops (`AAR_E_BUSY`). Eight stores can be open at
once over all apps, and each app can hold eight block ids (0 to 7); either
limit is `AAR_E_NOMEM`. `aar_block_flush` and the flush in
`aar_block_close` issue the SD card's `CTRL_SYNC`. A medium error is
`AAR_E_IO`.

The SD card and FatFs are shared with `zzsd.device`, the firmware update and
the `ZZ9000.CFG` saves, which core 0 serves. Core 0 also answers every
Zorro register access of the Amiga, and the Amiga waits for that answer
with no time limit, so core 0 never does block-store work on the card.
The work runs on core 1 as jobs of the task queue, one bounded unit each:
one app request, the closes of an ended app, one step of a create, or one
`BLOCK_*` operation. From the moment core 0 queues a job until it has
collected the job's completion, core 1 owns the card; `zzsd.device` then
reads busy and waits, and core 0 queues the next job only after a waiting
`zzsd.device` request, a firmware update command and a `ZZ9000.CFG` save
had the card. A call validates its arguments in the order the standard
gives the codes, copies the data through a 64 KiB bounce buffer of one of
four request channels, and parks (`LIST` shows it as a file wait); the job
does the transfer and wakes the app. The transfer polls the SD card, so
core 1 is busy for the whole of it, and one operation can take most of a
second. The job therefore runs without the kernel lock
(`scheduler_core1_run_unlocked`), so an API call of another app does not
wait for the card. The system thread's run time in the job counts as run
time of the app that asked, and the job takes its turn as that app would:
a due service pass gives way to a runnable app that lags it by more than
the wake granularity (`zzapp_kernel_work_begin`). An app that loops on
block calls therefore gets its share of the core, transfers included, and
an app beside it keeps the rest, also while the card takes long. A create
step and a `BLOCK_*` operation also run without the lock, for no app. An
app holds a channel while it has a store open, a ticket outstanding or a
call in progress, so at most four apps use block stores at once; a fifth
gets `AAR_E_NOMEM` from
`aar_block_open` or `aar_block_list`. The asynchronous calls return a
ticket at once and the transfer runs in a job; a read's data reaches the
app's buffer at the app's next block call. One ticket per app counts until
`aar_block_collect` consumes it, finished or not; a second submission
before that is `AAR_E_BUSY`. A stop ends a parked call with `AAR_E_IO`;
after the stop request, a call that would park or start a transfer returns
`AAR_E_IO` once its arguments pass the checks. If core 1 faults in a job,
the request it ran ends with `AAR_E_IO`. When the app exits, stops or
faults, the request in flight finishes, a job flushes and closes its
stores, and only then is its claim's state `IDLE`.

**Shared buffers.** `aar_shared_alloc` takes flags 0 and returns a block from
the host-visible heap, rounded to the 4096-byte granule, with at most 64 live
blocks per app and the `shared_limit` described under `LOAD_BEGIN`. The
result's `haddr` is the board-relative Zorro III offset of the block (the card
address minus the board's window base), `ptr` is the app mapping, and `flags`
always has `AAR_SHAREDF_COHERENT`. `aar_publish` and `aar_acquire` check that
the range lies inside one live block and add a memory barrier only, because
the Zorro master reaches the heap through the ACP. A byte count whose high
word is not zero is `AAR_E_INVAL`. `aar_get_info` reports `msg_capacity` 63
(the inbox holds 63 messages), a 4096-byte `shared_granule`, `heap_granule` 1
MiB, `stall_limit_ms` 30000, `stop_grace_ms` 500, `sleep_granule_us` 5000,
`max_files` 16, `max_sockets` 16, and the flags `AAR_INFOF_ISOLATED` and
`AAR_INFOF_SHARED_COHERENT`. The minor 7 words: `code_limit` and `code_used`
as described under [Code regions](#code-regions); `time_resolution_ns` 3,
in logical timer units (the physical tick is 4 ns at 500 MHz and 5 ns at
400 MHz);
`time_call_ns` 600 (rounded from 597 ns per call measured by C-TIME.14
at 667 MHz); `app_cores` 1.

**Extension table.** `aar_ext(AAR_PLATFORM_ZZ9000, AAR_EXT_ZZ9000_MAIN)`
returns the app's own copy of `aar_ext_zz9000`: `gl_bind_flags` (a veneer),
`build_id` (the firmware build id, `ZZ9000_BUILD_GIT`: the 12-digit git id,
or `unknown`; see [Reading the firmware build id](modules.md#reading-the-firmware-build-id))
and `gl_build_id`. `gl_build_id` is
always `NULL`, because the resident firmware has no source for the GL module's
revision; the module prints it on the UART when it loads (`[ZZM] MINIGL loaded
v1 build <id>`, see [minigl-module.md](minigl-module.md)). Any other platform
or extension id returns `NULL`.

## Transport and claim protocol

The app service is `0x0c00`; its catalog version is `0x00040000`. A client
reaches an app through one claim. A claim is one process record and one
transport pair in host-visible memory: a control block and two rings, the
submission queue (SQ, app to client) and the completion queue (CQ, client to
app), defined by `aar/transport.h` in the aar repository and described in its
`docs/transport.md`. The mailbox carries only the private wire of
`zzapp_proto.h`: claim, load, start, stop, list, release and the doorbell.
Everything an app asks of its client (files, console, log, display, audio,
messages) and everything the client sends (input events, messages, replies)
travels in the rings.

Integers in mailbox payloads are big-endian. A request is 48 payload bytes
except `QUERY`, `CLAIM`, `LIST` and the `BLOCK_*` operations, which take no
handle. Every other
operation names its claim by handle at byte 40 (bytes 44 to 47 are reserved
and zero). A handle that is not the live one of a record that owns a pair
(handle 0, generation 0, an index out of range, a free record, a generation
that moved on) gets `ZZAPP_ERR_STALE` (5, `SDK_STATUS_BAD_HANDLE`) and
changes nothing.

| Operation | Code | Notes |
| --- | --- | --- |
| `QUERY` | `0x0c00` | No handle. 48-byte reply, below. |
| `CLAIM` | `0x0c01` | No handle. Admits an app and returns the handle and the control block. |
| `LOAD_BEGIN` | `0x0c02` | Reads the limits from the control block; request word 0 is the client capability word. Deferred. |
| `LOAD_CHUNK` | `0x0c03` | File offset at 0, length at 4 (at most the staging size); the bytes are at the start of the load buffer. The chunks come in file order. Deferred; incremental steps advance the load progress. |
| `LOAD_END` | `0x0c04` | Deferred; incremental steps advance the load progress (`AAR_CB_PROGRESS_HI`/`_LO`). |
| `START` | `0x0c05` | `argc` at 0; the argv table and strings are in the load buffer. Deferred. |
| `STOP` | `0x0c06` | An unconditional stop of the named claim. |
| `LIST` | `0x0c09` | Cursor at 0, no handle. The next live claim at or after the cursor index. |
| `RELEASE` | `0x0c0a` | Ends the claim and returns the pair and every buffer. |
| `KICK` | `0x0c0b` | The doorbell, flags at 0. A hint only. |
| `BLOCK_LIST` | `0x0c0c` | No handle. Block-store administration for `zz9k-blockstore`. |
| `BLOCK_CREATE` | `0x0c0d` | No handle. |
| `BLOCK_CREATE_STATUS` | `0x0c0e` | No handle. |
| `BLOCK_DELETE` | `0x0c0f` | No handle. |
| `BLOCK_PROTECT` | `0x0c10` | No handle. |

The `BLOCK_*` operations run on core 1 and complete through the mailbox
after the job runs. They require a nonzero request ID. `BLOCK_CREATE`
completes once the file is open; core 1 writes zeros in steps of up to
256 KiB, and `BLOCK_CREATE_STATUS` reports progress between steps. A
request that cannot be queued answers `BUSY`.
Their payloads are in `block_store_admin.h` and
[zz9k-blockstore.md](../sdk/docs/zz9k-blockstore.md).
A request with an opcode in `0x0c00` to `0x0c1f` that the table does not list
is unsupported. The client reads lifecycle state from the control block and
binds the display when it completes `AAR_OP_DISPLAY_OPEN`.

`QUERY` (no handle) fills 48 bytes: the ABI major and minor words (0 and 6),
`EVENTS` at 8 (the board offset of the event block, described with the
control block below; 0 when there is none), the capability word at 12
(`Z3` 1, `DISPLAY` 2, `AUDIO` 4, `GL` 8, `CLUT8` 0x10, `NET` 0x20, `CODEGEN`
0x40, `BLOCK` 0x80, `STREAM_LOAD` 0x100: the card streams an image of up to
1 GiB, `ZZAPP_IMAGE_MAX_BYTES`, into the app's memory; without it a card
takes 16 MiB), `HOSTHEAP_LARGEST` at 16
(the largest free block of the
host-visible heap), `QUEUE_DEPTH` at 20 (the depth of a new claim's queues,
64), `COMMIT_FREE` at 24 and `COMMIT_TOTAL` at 28 (the bytes still admissible
for app commits after the system reserve, and that plus the committed bytes),
`RECORDS_FREE` at 32, `TABLES_FREE` at 36 (L2 tables a new admission can
still reserve), `TABLES_TOTAL` at 40 (the pool less the kernel template) and
`HOSTHEAP_FREE` at 44. After a claim, load and release cycle every count
returns to its starting value, `HOSTHEAP_FREE` included.

### Claim and admission

`CLAIM` reserves, in this order, and undoes each step in reverse on a later
refusal. Nothing is published until the last step, so a refused claim leaves
the handle queue, the handle generations, the L2 reserve and free counts, the
host-visible heap and the committed bytes as they were (`zzapp_rec_admit`,
`zzapp_xport_admit`, `zzapp_rec_unadmit`):

1. Record and handle (`zzapp_rec_admit`): the oldest free record index, with
   its stack, L1 table and table pages. Refusal reason `MEMORY` when no
   record is free.
2. L2 reserve of 16 tables (`zzapp_as_reserve_l2`). Refusal reason `TABLES`
   when the reserved tables plus 16 would exceed the pool less the kernel
   template, or when fewer than 16 tables are free and not already promised
   to the unused part of another record's reserve. `TABLES_FREE` in `QUERY` is
   that count.
3. The pair (`zzapp_xport_admit`): one 16 KiB block of the host-visible heap,
   8 KiB aligned, placed in the cacheable part of the heap (below the SDK
   mailbox section at `0x08100000`) so a pair never lands in a page the
   firmware maps non-cacheable. 12 KiB are used: the 4 KiB control block, then
   the SQ and CQ at depth 64. The extra 4 KiB is allocator slack that is never
   touched. Refusal reason `HOSTHEAP` when no such block fits. The control
   block is written with its magic last, `AAR_CB_STATE` reads `CLAIMED`, and a
   barrier follows.
4. Publish: the record becomes `LIVE` and the claim lease starts.

The `CLAIM` reply is the handle at 0, the token of the control block at 4 (a
board offset: the card address less `ADDR_ADJ`, the same form as an
`aar_shared` `haddr`) and the contract size of the block at 8
(`AAR_PAIR_BYTES`, 0x3000). The client reads depth, ring offsets and ring
tokens from the control block descriptors. A refused `CLAIM` replies with the
4-byte `AAR_REASON_*` word alone: `MEMORY` 1, `TABLES` 2, `HOSTHEAP` 3. The
status is `SDK_STATUS_NO_MEMORY` (6) for all three. A Zorro II board refuses
every claim as unsupported.

The pair and every buffer the runtime allocates later (the transport blocks)
are multiples of 8 KiB and 8 KiB aligned. The pair, the service block and the
data block live until `RELEASE`, not until the app ends. That is what lets the
client drain messages and read the final status after the app exited, and what
keeps a late client write harmless: a client that lost its lease may still
write through its mapping, so the memory is not reused until the old client is
known to be gone. The audio ring and the load buffer have earlier ends, listed
below, but a block the client may still touch is kept until `RELEASE` too. The
blocks of a claim are:

| Block | Size | Allocated | Freed |
| --- | --- | --- | --- |
| pair | 16 KiB | `CLAIM` | `RELEASE` |
| service | 48 KiB: 1 KiB scratch, 2 KiB palette (shadow and stage), 4 KiB console input, 8 KiB log, 32 KiB console output ring | first scratch, palette, console or log use | `RELEASE` |
| data | 8 KiB steps up to 256 KiB; file reads and writes up to 4 MiB, returned at the end of the call | first file read or write | `RELEASE` (a growth replaces it, but not while a request still names it, below) |
| audio ring | 40 KiB at 22,050 Hz (8,192 frames); 72 KiB at 44,100 or 48,000 Hz (16,384 frames). Each is `0x80 + frames * 4` bytes rounded to 8 KiB. | `aar_audio_open` | the audio close, once it is answered, and exit on the card route. On the AHI route the client maps the ring, so a close that was not posted, not answered or answered with an error, an exit without a close and a quarantined claim keep it until `RELEASE` |
| load buffer | 72 KiB: 64 KiB of staging, 4 KiB argv area, rounded; 4 MiB + 8 KiB for a client that sets `ZZAPP_CLIENT_LOAD_LARGE` (cap `ZZAPP_CAP_LOAD_LARGE`), falling back to 72 KiB without memory | `LOAD_BEGIN` | once `START` has copied argv, when the loader refuses `LOAD_BEGIN` (the claim stays), or at the end of the claim |

A spin app with no services costs 16 KiB. A console app costs 64 KiB. A game
that reads files costs up to 320 KiB before audio, or up to 360 KiB with a
22,050 Hz ring and 392 KiB with a 44,100 or 48,000 Hz ring. A claim holds at
most five blocks of the surface allocator on top of the app's own 64
(`SURFACE_ALLOCATOR_MAX_BLOCKS` is 4096, 32 KiB of BSS, shared with every P96
bitmap and SDK buffer).

A buffer a request names stays allocated and unchanged until the client has
completed that request. The data block, the audio ring (`AUDIO_OPEN`;
`AUDIO_CLOSE` tells the client to stop using it), the 1 KiB scratch area,
and the console-input room are such buffers. File data uses the data
block. Network requests stage their payload in scratch or the data block.
When the app gives up on a posted request (timeout, stop, or a corrupt
completion queue), its entry keeps the buffer held,
with the request's id and op, until a completion with both arrives. Meanwhile
nothing frees, replaces, reuses or rewrites the buffer (a read or write of any
size, another path call, a larger read: each answers `BUSY`), and the entry
takes no new request, so every blocking call answers `BUSY`. Core 1 takes the
completion queue before it answers, so the late completion is seen without a
doorbell. A completion with another id or op, or a duplicate, releases
nothing. The palette stage, the console output ring and the log slots have
their own in-flight rules and are not held this way. `RELEASE` and an Amiga
reset return everything. A request that could not be posted names nothing.

`AAR_OP_FILE_REQUEST` (`0x24`) takes three arguments: the mode, the input
byte count, and the output capacity. The mode is `0` for Open,
`AAR_FILE_REQUEST_SAVE` for Save As, or `AAR_FILE_REQUEST_MULTI` for
multi-select Open. Save and multi-select cannot be combined. The input is
title, NUL, initial path, NUL. Each string may be empty and holds at most
255 bytes before its NUL. The title uses UTF-8 and the path uses native bytes.
`buf_len` is the larger of the input byte count and the output capacity.
Payloads up to 1 KiB use the claim's scratch area. Larger payloads use the
data block and return `AAR_E_BUSY` if async file I/O still holds the block.

For a single selection the firmware caps the output capacity at 256 bytes.
A selection returns result `1`, with `out[0]` giving the path length before
its NUL. The firmware checks that the length is nonzero, fits the capacity
with its NUL, and matches the first NUL in the buffer.

For multi-select the firmware caps the output capacity at
`AAR_FILE_REQUEST_MULTI_MAX` (16,384 bytes). A selection still returns
result `1`. The reply is one or more NUL-terminated native paths, followed
by one extra NUL. `out[0]` gives the index of that extra NUL, so the reply
takes `out[0] + 1` bytes. The firmware checks that all paths are nonempty
and at most 255 bytes each, with no empty record before the extra NUL.
The reply including that NUL must fit the output capacity.

An invalid selection reply returns `AAR_E_IO`. Cancel returns `0`; a
selection that does not fit returns `AAR_E_NOSPC`. Cancel and errors leave
the app's output buffer unchanged.

`AAR_OP_REQUESTER` (`0x25`) names the claim's scratch area with no flags or
argument words in use. `buf_len` is exactly the byte count of title, NUL,
text, NUL, buttons, NUL. An empty title selects the client's default. The
buffer is input only. A successful completion has result `AAR_OK` and
`out[AAR_R_REQUESTER_CHOICE]` in the range 1 to the number of labels. A
positive result or a success outside that range returns `AAR_E_IO`.

Asynchronous file I/O has a separate request slot and uses the same data
block. The ARM runtime posts one chunk, sized as for synchronous reads, without
parking.
`aar_file_collect` copies a completed read chunk in the calling app's
address space and posts the next chunk if needed. The Amiga client handles
flagged requests with a DOS reply port so the serving loop can process
input and display meanwhile. The block stays reserved through a read's
completion until collection. On stop or timeout the ticket can return an
error, but the native fd and data block stay borrowed until the matching
late completion or release after client quiescence. Other services need
not wait for that async file slot.

All of these blocks count against the app's shared limit: `AAR_CB_SHARED_USED`
is the sum of the transport blocks and the app's own `aar_shared_alloc` blocks
(`zzapp_xport_publish_shared`), and an allocation is refused when the total
would pass the limit. The pair itself is exempt from the check, because it is
allocated before the client has written a limit.

### The control block and the doorbell

The control block separates platform and client writes:

- The platform writes the lifecycle line (`AAR_CB_STATE`, `AAR_CB_END_REASON`,
  `AAR_CB_EXIT_CODE`, `AAR_CB_FLAGS`, `AAR_CB_PROGRESS_HI`/`_LO`,
  `AAR_CB_LEASE_PERIOD_MS`, `AAR_CB_MSG_CONSUMED`), the fault record
  (`AAR_CB_FAULT_*`: class, syndrome, `pstate`, `pc`, `sp`, `lr` and address),
  the accounting words and the queue indices it owns. The fault record is
  written first, then a barrier, then the end reason and the state, so a
  client that sees the state sees the record. The words are written under the
  services slot-state lock, so both cores may write them.
- The client writes the four limit words (`AAR_CB_PRIVATE_MIB`,
  `AAR_CB_SHARED_MIB`, `AAR_CB_WEIGHT`, `AAR_CB_PROFILE_HZ`) before `LOAD_BEGIN`, the stop request
  (`AAR_CB_STOP_REQUEST`), the lease counter (`AAR_CB_LEASE_COUNTER`) and the
  drop counters. The firmware reads them with a load and a barrier and never
  writes them: a lease loss latches the record's own stop and leaves the
  client's stop word alone.
- A fault is the `AAR_FAULT_*` class of the runtime's fault code: data abort
  (alignment aborts as `ALIGN`), prefetch abort as `FETCH`, undefined
  instruction as `ILLEGAL`, anything else (forced stop, stuck API call, core
  restart) as `OTHER`. A stall (`AAR_END_STALL`) records class `NONE` with
  syndrome, `pstate` and address 0 and the `pc`, `sp` and `lr` where the
  watchdog found the app: the scheduler tick that decided the stall fills them
  from the interrupted user-mode frame (an app inside an API body has no user
  frame, so they stay 0). A damaged stack canary, found by the system thread,
  takes them from the frame the scheduler saved when the app last left the
  core. `AAR_CB_FLAGS` carries `AAR_CBF_DISPLAY`, `AUDIO` and
  `GL` from the groups of the app's note, and `CONSOLE` once the console was
  used.
- A fault or a stall also leaves a stack snapshot (`AAR_CB_STACK_*`): up to 512
  bytes from the app's `sp` upward, copied as they lie in app memory, only
  from inside the stack the loader mapped for the app (`stack_base` to
  `stack_top`; a span that crosses a frame is copied frame by frame). An `sp`
  outside it, or a stop with no `sp`, gives no snapshot, and the size word
  reads 0. The size is cleared first and written last, with the fault record
  complete and a barrier before the end reason and the state, so a client that
  reads a non-zero size reads the bytes it names. Nothing in the app's address
  space is read through a pointer the app controls; the firmware's own
  `[app] fault stack` line prints from the snapshot.
- The profiler is granted at load begin (`zzapp_loader_bound`) from
  `AAR_CB_PROFILE_HZ`. The scheduler tick (`ZZAPP_TICK_US`, 200 Hz) is the
  sampling clock, so the grant is the largest rate that divides 200 and does
  not exceed the request: a sample every n-th tick of the app that the tick
  interrupted, never more often than asked, and 1 Hz at the least. A request
  of 0 or above `AAR_PROFILE_HZ_MAX` (10000) gets nothing. A grant allocates an
  8 KiB ring of 1024 samples (one block step, counted in the shared limit),
  writes its token, size, a zero head and zero drops, and the granted rate
  last; a refused allocation, the shared limit or a full table
  (`ZZAPP_PROFILE_SLOTS`, eight rings at once) leaves the rate word 0 and
  allocates nothing. The sample is the pc of the interrupted frame, taken only
  from a user-mode frame; a tick that found the app inside the runtime is
  counted in `AAR_CB_PROFILE_DROPPED`. The sample is stored, a release barrier
  runs, then the head is stored as one aligned 32-bit word. The ring stays
  until the claim is released, so a client can read the last samples of an
  app that has ended; a second load of the same claim closes it first.

The control block can announce the A32 debugger channel (`aar/debug.h`).
A client opts in by sending `HALT` for its claim. A halt on a loaded image
takes effect at entry before the app executes. A running app stops at a saved
user-mode frame. If the app is parked in a system call, the debugger shows
the registers at that call instruction; the pending call and its normal
wake or timeout are preserved. Other apps continue to run.

While the app is held, the client can read its general-purpose and VFP
registers and up to 512 bytes per request from its readable user mappings.
Registers are little-endian. Buffers shared with the client or hardware can
still change while the app is held. `CONTINUE` releases the hold; `DETACH` also
cancels a halt that has not taken effect. Terminal stop, lease expiry and
reset take precedence. CPU faults still end the app and leave the usual
diagnostic record.

`AAR_CB_DBG_CAPS` starts at zero. Once `HALT` has stopped the app, the
firmware reports `AAR_DBG_CAP_BREAK` if core 1 can claim its Cortex-A9
monitor debug bank. Firmware leaves this bit clear if debug permissions
are disabled, a debugger already owns the bank, or a comparator is
enabled. Disabled comparators can hold nonzero values after reset; those
values do not reserve the bank. Do not start a JTAG debug session while
a claim uses monitor debug. The firmware does not change debug
authentication or enable external halting.

`BREAK_ADD` and `BREAK_REMOVE` require a stopped app. Give kind 4 and a
four-byte-aligned address. An unsupported kind or alignment returns
`AAR_E_INVAL`; adding a breakpoint outside executable memory returns
`AAR_E_FAULT`. Inserting the same address twice or removing
an absent breakpoint succeeds. Each claim can set five distinct addresses;
an additional address returns `AAR_E_NOMEM`. The core applies them only
to the dispatched app's user instructions. The app code is unchanged.
A match stops before the instruction with `SIGTRAP` and the matching PC.
Remove that breakpoint before continuing past it, or it will stop again.
Detach and app teardown remove the claim's breakpoints.

`STEP` requires a stopped A32 app. It reports `AAR_DBG_CAP_STEP` when the
monitor also provides an instruction-address mismatch comparator. The core
temporarily suppresses a breakpoint at the current PC when stepping.
Instructions that can leave the PC unchanged are handled from the saved
user frame. A step into an AAR call stops when the call returns to user
code, or reports app exit if the app ends. Debugger stops leave peer apps
runnable. If the required comparator is unavailable, `STEP` returns
`AAR_E_NOSYS`. A PC load that would enter Thumb or load an unaligned
instruction address returns `AAR_E_INVAL` with the app still stopped.

Display flip state, tracked present results, surface words and palette
generations are private to the firmware. Client capabilities without a
control block word (`ZZAPP_CLIENT_LEASE_EXTENDED`, `_AUDIO_AHI`,
`_CLUT8`, `_SCANOUT_ACK`, `_LATEST`) travel in word 0 of `LOAD_BEGIN` and are
kept in the claim words of the record.

Core 1, under the API lock, is the only agent that produces on the SQ and
consumes from the CQ, so each ring has one producer and one consumer at any
time. Core 0 produces and consumes nothing. It binds the pair at `CLAIM`,
before the record is published `LIVE` and so before core 1 can use it, and
afterwards touches only the control block words and block lifetime. A claim's
blocks are freed only once core 1 has finished with the record (its retire
reached `RECLAIMED`); core 0 holds core 1 only in the reset-deadline recovery.
Barriers are the ARM
`dmb ish` at the places `transport.h` names: after an index is read, and before
one is written. There is no cache maintenance on the ARM side, because the
pair is normal cacheable memory that the Zorro master reaches through the ACP.

The event block is a hint that lets the client skip claims that have nothing
new, instead of reading every armed claim's control block each vertical
blank. It is one 64-byte table of big-endian words in the host-visible heap,
allocated once at runtime start (again after an Amiga reset rebuilt the heap)
and named by `QUERY` `EVENTS`. Word 0 is the global event count; word
`1 + g` is the count of group `g`, the records `g * 32` to `g * 32 + 31` by
record index (the low 16 bits of the handle). There are 15 groups, for
records 0 to 479; a record from 480 up has no group and moves only word 0.
An event is anything new the card makes visible to a client: an SQ entry
(`zzapp_xport_post_request`, `_post_msg`, `_post_log`) or a non-zero
`AAR_CB_END_REASON` (`zzapp_xport_cb_put`, and `zzapp_xport_cb_set_state`,
which counts after the state store). After that store the card runs a `dmb`,
then adds 1 to the group word and then to the global word, each atomically
with an exclusive load and store, since both cores post. The counts only
grow and wrap at 32 bits. A client reads word 0 and, only when it differs
from the last value it saw, the group words, and compares them for equality;
the queues stay authoritative, so a client may ignore the block. The table
sits in an 8 KiB block, 8 KiB aligned, in the cacheable part of the heap
(placed like a pair), so a cache-inhibited page of the client holds nothing
else; the client maps it like a control block. If the heap had no room at
start, `EVENTS` is 0 and nothing counts.

`KICK` (`0x0c0b`) is the client's doorbell. The flags are `CQ_POSTED` (1) and
`SQ_SPACE` (2). Core 0 looks the handle up, ORs the flags into the claim's
kick word and raises the core-1 doorbell (`scheduler_core1_publish`, SGI 15
only when `service_pending` goes from zero to one). Core 1's service pass pumps
a claim that has a parked wait or a kick bit. A lost kick costs latency, not
data, because the pass also polls parked claims and the queue indices are
authoritative. The firmware never rings the client: the client polls
`AAR_CB_SQ_TAIL`.

The doorbell makes the pass run at once: the SGI handler marks service due,
the interrupt return selects the system thread, and the pass hands the core
back through the pick described under Scheduling. Without a doorbell the pass
comes at the next tick (5 ms) while another app is runnable, and when no app
is runnable the worker polls parked waits continuously. A wait that ends
without a `KICK` is therefore tick-bound unless its producer rings the
doorbell. The card rings it when the vblank interrupt acknowledges a flip
(`zzapp_services_display_vblank`): a client that is synchronised to the
vblank would otherwise lose a frame to the tick. A message or event the
client posts on the completion queue rings the doorbell like a reply: the
client sends a `KICK` with `CQ_POSTED` after each post, and a merged mouse
event sends none. The wait is still a level test the pass repeats, so a lost
kick costs latency only.

### Load, start and stop

`LOAD_BEGIN` reads `AAR_CB_PRIVATE_MIB`, `AAR_CB_SHARED_MIB` and
`AAR_CB_WEIGHT` from the control block. A memory limit above 4095 MiB returns
`BAD_REQUEST`. A shared limit above `ZZAPP_SHARED_MAX_MIB` returns
`SDK_STATUS_NO_MEMORY` at once and leaves the claim unchanged. The
[client-layer shared limit](../sdk/docs/zz9k-library.md#arm-app-client) is
reported through `AARInfo.shared_max_mib`; the library rejects a tag above
that limit before sending `LOAD_BEGIN`. Zero selects
the pool for the private limit and 16 MiB for the shared one
(`ZZAPP_HOST_VISIBLE_DEFAULT_BYTES`). The limits cap the image, stack and
minimum heap commit as well as later growth, and a shared cap is not a
reservation: nothing is set aside, and an allocation can still fail below the
cap when the shared heap or the app's alias range is full. The limits last for
the claim.

`AAR_CB_WEIGHT` is the app's CPU share, described under Scheduling. Zero
selects 1, 1 to 256 (`ZZAPP_WEIGHT_MAX`) is taken as written, and a larger
value returns `BAD_REQUEST`, reported as "weight above 256", and leaves the
claim as it was. The weight is kept in the claim words of the record and goes
to the app's thread when `START` prepares it. It lasts for the claim: the next
claim of the record starts from 1.

`LOAD_BEGIN` then allocates the load buffer and the deferred reply (16 bytes)
names it: the buffer token at 0, its size at 4 (72 KiB), the largest
`LOAD_CHUNK` at 8 (64 KiB) and the offset of the argv area at 12 (64 KiB). It
also takes the loader's 64 KiB head buffer (`ZZAPP_LOAD_HEAD_BYTES`). When
the host-visible heap cannot give the load buffer, or the head buffer cannot
be had, `LOAD_BEGIN` is refused with reason `MEMORY` and the claim stays
`CLAIMED`, holding nothing for the load: the client may send `LOAD_BEGIN`
again or release the claim. Each `LOAD_BEGIN` starts without a reason, so a
later refusal of the same claim does not report the reason of an earlier
one.

`LOAD_CHUNK` takes `length` bytes from offset 0 of the load buffer as the
file bytes at `file_off`; nothing is invalidated, because the buffer is
cacheable memory. The chunks come in file order: `file_off` must be the
number of bytes sent before, and any other offset is `AAR_E_INVAL`.
`aar.library` sends chunks in that order for `AARLoadMemory`, `AARLoadFile`
and `AARLoadFileEx`. A file may be up to
1 GiB (`ZZAPP_IMAGE_MAX_BYTES`); what is loaded is limited by the private
window and the private limit. The loader streams the file into the app's
memory (`zzapp_loader_chunk`):

1. The head buffer keeps the first bytes until the ELF header and all of the
   program header table are in. A table that ends beyond the first 64 KiB
   refuses the image with `AAR_E_INVAL`.
2. With the program headers in, the `PT_LOAD` segments are placed if they
   can be: at most four, `p_memsz` not below `p_filesz`, inside the window,
   no two overlapping, and the image frames within the private limit. The
   next pass allocates the image frames, unzeroed, as a step of its own.
   When earlier chunks brought head bytes, the pass after it copies them to
   their places. The services run the same `LOAD_CHUNK` again after each of
   these steps.
3. Each chunk's bytes inside a `PT_LOAD` file range go straight to the
   image frames. Bytes outside every `PT_LOAD` are dropped, except the
   contents of a `PT_NOTE` or `PT_DYNAMIC` no `PT_LOAD` holds, which are kept
   in a side buffer of at most 16 KiB in all (`ZZAPP_LOAD_SIDE_BYTES`); more
   refuses the image with `AAR_E_INVAL`. When the segments cannot be placed
   or their frames cannot be had, nothing goes to frames, every `PT_NOTE` and
   `PT_DYNAMIC` is kept that way, and the rest of the file is dropped. If
   the segments could be placed and only their memory is missing (the
   private limit, the heap range or the pool), and the side buffer overflows
   only for the contents inside them, the image is refused with
   `AAR_E_NOMEM` and reason `MEMORY`.

A refusal found while streaming is kept, and the later chunks are taken and
dropped. `LOAD_END` then validates the image with the checks and in the
order described under Image rules and Note v1, reading the file from the
head buffer, the side buffer and the frames, so an image is refused with the
code it always had. `LOAD_END` reads the dynamic section and the notes in
one pass, so a `PT_DYNAMIC` above 4 KiB (`ZZAPP_LOAD_DYNAMIC_MAX`, 512
entries) or `PT_NOTE` segments above 4 KiB in all (`ZZAPP_LOAD_NOTES_MAX`)
are `AAR_E_INVAL`, checked where their file range is checked. The SDK linker
scripts put only the 56-byte AAR note in `PT_NOTE`, and GNU ld writes a few
hundred bytes of dynamic tags. A valid image whose frames could not be had
is refused with `AAR_E_NOMEM` and reason `MEMORY`, or with `AAR_E_VERSION`
when its note names an API this firmware lacks (its relocation tables are in
the frames it did not get, so they are not checked then). `LOAD_END` then
commits the stack and heap frames, all or nothing and before any zeroing
(whether the pool or the
client's private limit refuses it, the reason is `MEMORY`), zeroes them and
every image byte the file did not write (`.bss` tails, gaps between segments
and the tail of the last frame), maps the image, applies the relocations and
frees the head and side buffers. Mapping the image takes tables from the
record's reserve; an image that needs more than 16 gives `TABLES`. A failed
`LOAD_END` ends the claim: the frames, tables and buffers go back and the
state reads `IDLE`. The reply of a refused
`LOAD_BEGIN` or `LOAD_END` holds the `AAR_REASON_*` word at 0 (`NONE` when no
resource ran out) and, for `AAR_E_INVAL`, `AAR_E_NOMEM`, `AAR_E_PROFILE`,
`AAR_E_NOGROUP` and `AAR_E_VERSION`, that code as a positive number at 4
(`ZZAPP_REFUSAL_CODE`; the reply is then 8 bytes). `aar.library` returns the
code, except that a reason makes it return `AAR_E_NORESOURCE` with the reason.
With a reply of 4 bytes or none, as older firmware sends, the library falls
back to the status mapping. When `LOAD_END` completes, the firmware writes
`AAR_CB_LOAD_BASE_HI` and `AAR_CB_LOAD_BASE_LO`: the app address of image
offset 0 (`0xc0000000`), which a fault's `pc` is relative to.

`START` carries only `argc`. The argv area of the load buffer is 4 KiB and
holds a `u32` argc, 16 offsets from the start of the load buffer, then the
strings, each at most 128 bytes including the NUL, so 16 full arguments fit
(`ZZAPP_LOAD_ARGV_BYTES`). The firmware copies the strings into the
app's heap and builds its `argv` there, then frees the load buffer. `STOP`
latches a stop with reason `FORCED` on the claim; the app sees `AAR_EV_STOP`.

A rejected request that carries a reason prints a `[app] reject op
0x<opcode>` line on the console, for a deferred `LOAD_BEGIN`, `LOAD_CHUNK`,
`LOAD_END` or `START` the loader refuses, a limit above 4095 MiB, a limit the
card cannot grant, and a deferred request with request id zero. At most four
lines a second print; the next line printed is `[app] N rejected ops held
back`. A request that fails the handle check prints nothing.

### Leases

A `CLAIMED` or `LOADING` claim has a 30-second lease. `LOAD_BEGIN`, every
completed `LOAD_CHUNK`, each incomplete `LOAD_CHUNK` or `LOAD_END` step (it
advances the load progress) and each change of the lease counter renew it.
This permits slow Zorro transfers and long asynchronous file reads while
reclaiming a client that has disappeared before or during a load. The client
resets its own inactivity deadline whenever the load progress changes.

Once the app runs, the client must change `AAR_CB_LEASE_COUNTER` at least every
two seconds. A client that announced `ZZAPP_CLIENT_LEASE_EXTENDED` gets ten
seconds. The [Amiga client layer](../sdk/docs/zz9k-library.md#arm-app-client)
describes how `aar.library` renews leases and reaps dead owners. The firmware
writes the period in force to `AAR_CB_LEASE_PERIOD_MS`
at the claim and when the app starts. Core 0 compares the counter with the
last value it saw on every poll, for each live record.

### Release, quarantine and dead clients

The control block, the rings and the buffers outlive the app and live until
the client releases the claim.

- A normal end (exit, fault, forced stop) retires the record through the
  single retire path. The record becomes `RECLAIMED` (resources returned, shell
  and handle held) with the end reason and exit code set. `AAR_CB_STATE` reads
  `STOPPING` while teardown or ordinary-exit console output is pending, then
  `IDLE`; the pair and every transport block stay until `RELEASE`.
  `RELEASE(handle)` frees the blocks and the record, with a new handle
  generation: the pointers are detached first, then the blocks are returned,
  so a replayed teardown frees nothing twice.
  A `STOP` of a running app publishes `STOPPING` in `AAR_CB_STATE` at once,
  with the stop latch, and the teardown that follows ends in `IDLE`.
  A client `STOP` of a claim that never ran (claimed, loading or loaded but
  not started) ends it the same way, with the reason `FORCED`.
- Lease loss and an expired load quarantine the claim. A running app whose
  lease expires is stopped and ends with the reason `LEASE`; a claim whose
  load was running ends with `QUARANTINED`, and one with nothing loaded ends
  with `LEASE`. The same retire runs, but the app's own host-visible blocks
  and the audio ring are held, not returned, because the lost client may
  still write through its mapping of them (the AHI route writes the ring's
  `READ_FRAME`). The record's handle is revoked: its
  generation advances to a value the old client does not know, and the shell
  stays under that new handle. A `STOP` or `RELEASE` that names the old handle
  fails the lookup and releases the shell: the client reads its answer before
  it touches the claim again. A `KICK` does not, because the client posts it
  without reading its status. A deferred load call (`LOAD_BEGIN`, `LOAD_CHUNK`,
  `LOAD_END`, `START`) does not either, because the client's lease store may
  still write the control block while the answer is on the way; `aar.library`
  stops storing at the stale answer and releases the shell with a plain
  `RELEASE` under the old handle when its owner closes the handle (or when its
  dispatcher reaps a dead owner).
  `LIST` returns the current handle of a quarantined shell, so an
  administrative `RELEASE` works. The quarantine flag stays on the shell until
  it is released, and the release returns the held blocks with it. Quarantine
  never ages out; it holds one record, up to 360 KiB of transport blocks (pair,
  service, data and audio ring) and the app's own host-visible blocks until
  the client's stale `STOP` or `RELEASE`, an administrative `RELEASE` or an
  Amiga reset, which releases every held shell (see below).
- `RELEASE` on a `LIVE` record latches a stop with reason `FORCED` and sets
  the release-requested flag (`ZZAPP_XPORT_F_RELEASE_REQUESTED`); the retire
  that core 1 runs completes the release when
  it reaches its last stage. On a `RECLAIMED` record core 0 frees under the
  slot-state lock, after checking the retire stage. On a `CLAIMED` or `LOADING`
  record the record retires first, then it is freed. The reply is the status:
  `OK` for a valid handle whatever the state, `ZZAPP_ERR_STALE` otherwise.

`LIST` takes a cursor (a record index) and returns the next live claim at or
after it. The 48-byte reply has the state at 0, the handle at 4, committed
bytes at 8, the record index at 12 (so a client passes `index + 1` to go on),
app CPU milliseconds at 16 and kernel service milliseconds at 20, the block
reason (byte 24), the end reason (byte 25) and the overload flag (bytes 26 and
27), and the app name at 28 (20 bytes). Handle 0 means there is no further
claim. CPU time starts at zero when a claim is admitted. The block reason is
`NONE` (0), `FILE` (1), `CONSOLE` (2), `EVENT` (3, `aar_msg_wait`), `SLEEP`
(4), `VSYNC` (5) or `AUDIO` (6). The end reasons are `NONE` (0), `EXIT` (1),
`FORCED` (2), `USER_FAULT` (3), `STALL` (4), `STUCK_CALL` (5), `LEASE` (6),
`AMIGA_RESET` (7), `CORE_RESTART` (8) and `QUARANTINED` (9).

### Teardown, reset and restart

A normal exit does not tear the record down on the app's own thread. The exit
call only records the exit and stops the app's thread, in one step with local
interrupts masked: a tick between the two would either strand the stopped
thread with the exit unrecorded, or let the system thread start the teardown
while the app still runs. The thread then hands the CPU on. The system thread
runs the teardown (end-of-app services, GL reclaim, publishing the end state,
then the record retire), the same place faults, forced stops and watchdog
stops are torn down. That matters because a stopped app thread is never
scheduled again, and the retire unmaps every host-visible block, which holds
the address-space lock for longer than a scheduler tick when a block is tens
of MiB.

From the exit call until the teardown has finished, the exit counts as owed
state of the record, separate from the app being run. Core 1 records the exit
first and then publishes `running = 0` with release semantics; core 0 loads
`running` with acquire semantics before it reads the exit state, so whoever
sees the app stopped also sees the cleanup it owes. That ordering is by
construction; the host tests cannot show it.

An Amiga reset is posted to every live record and core 0 waits for core 1's
acknowledgement of each before it resets the surface allocator. Core 1's reset
path tears down a running app, a loading record or an exit still owed, so the
allocator is not reset under a cleanup that still frees blocks from the old
run. Afterwards every held shell (`RECLAIMED` records, quarantined ones
included) is released once. The quarantine flag stays on a quarantined shell
until that release, so the release returns the app's own host-visible blocks
along with the transport blocks to the allocator, which is reset next; the
records are then freed. Core 1 detaches a block's pointer in the
record before the free, then core 0 resets the allocator, which drops every
remaining block; no `surface_allocator_free` is issued for a block the reset
already dropped. Handles and generations survive the reset: a handle from
before it stays stale, and the arena survives because its class is permanent.

If a record has not acknowledged by the shared deadline, core 1 may only be
slow, and a slow worker would run its reset later, after the allocator was
reset and its addresses reused. Core 0 then does not clean up beside it: it
halts core 1 and recovers every record while it is held, through the retire
path the worker would have run. Every step is idempotent, "free the pair"
included (a NULL pointer means done), so a core-1 restart replays what it
interrupted. All live records share one deadline of one second plus 20 ms per
live record, capped at four seconds (`zzapp_reset_deadline_us`); a reset that
core 1 cannot acknowledge waits at most four seconds, and then the recovery is
a cold restart of core 1: it also aborts the SDK requests queued for it and
resets the shared graphics, audio and module state. Core 0 prints `[app]
reset: core 1 did not acknowledge pid N within M ms` for the first record that
missed.

A core-1 restart treats a record that owes a cleanup like a running app and
tears it down with the reason `CORE_RESTART`. The allocator frees by address
and cannot tell owners apart, so every resource it holds (host-visible blocks,
transport blocks, the audio ring) is detached from its owner's record before
it is freed. A halt between the two leaks the block until the allocator is
reset, instead of freeing the block of whoever was given the address
meanwhile. App memory is freed through the commit ledger and the card pool,
which check the owner. The loader's head and side buffers are detached from
the record before they are freed.

Before asserting core 1's reset, core 0 asks it to park. A responsive worker
finishes its record and heap writes, cleans its own L1 data cache, completes a
DSB, and release-publishes the park acknowledgement. Core 0 acquires that
acknowledgement before resetting it. The worker then stays parked without
touching record or heap state. The shared L2 survives the reset, and core 1
invalidates its local caches before rejoining coherency.

A wedged worker may miss the bounded park wait. That reset remains best
effort: dirty L1 updates can be lost when reset removes the core from SCU
snooping. Idempotent retire stages, handle checks and allocator reconciliation
repair interrupted operations whose published state survived; they cannot
recover arbitrary lost stores. In particular, a lost pointer detach can expose
a block that was already freed. Recovery skips a host-visible block when its
address and size no longer match a live surface allocation, but same-size
address reuse can still refer to another owner.

A record is freed only under the slot-state lock, after its transport is
detached, and its bytes stay readable once it is free. A pass on either core
that walks the records (core 0's vblank scanout acknowledgement and audio
fabric callbacks, core 0's audio poll, core 1's audio poll) therefore uses a
record in the same lock section that found it: an app that exits or is stopped
on the other core cannot free the record between the lookup and the use. A pass
that copies a ring or allocates drops the lock after reading what it needs,
which is safe because an open audio ring or a pending audio request holds the
shell until the handoff ends, and the display mailbox is disabled under its
own lock before the free.

A core-1 restart retires a faulted app the same way. The fault record in the
control block stays readable until `RELEASE`, and a teardown that is still
finishing does not set it again.

### Low-memory events

A free-pool low-water crossing queues one `AAR_EV_LOW_MEMORY` event for each
running app; no additional crossing is queued until the allocator has re-armed
above its high-water mark. There is no crossing counter in the control block.

## Translation attribute changes

The firmware links with `-Wl,--wrap=Xil_SetTlbAttributes`. Every BSP call,
including calls originating inside the BSP archive, enters
`__wrap_Xil_SetTlbAttributes` in `zzapp_as.c`. The wrapper calls the real BSP
function first, then copies changed descriptors into the address-space template
and every live app table through the normal break-before-make path. Each
affected section, large page, or small page receives the required cache,
per-address TLB, and branch-predictor maintenance; core 0's unrelated
translations remain valid.
