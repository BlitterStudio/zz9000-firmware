# MiniGL as `MINIGL.ZZM`

`ZZ9K/MINIGL.ZZM` supplies the card-side MiniGL implementation: the wire-v9
service used by 68k `minigl.library`, the CPU renderer, the RasterIX backend,
and the in-process GL front end used by AAR apps. The firmware links the
module host, loader and resource services, but no MiniGL renderer or private
front-end objects. The build inventory is
`ZZ9000_proto.sdk/ZZ9000OS/modules/minigl/module.mk`; firmware CI checks its
ELF with `util/check_no_resident_minigl.sh`.

A 68k program's GL call that waits for the card keeps waiting while the card
works. It gives up when the card has made no progress for 10 s, and for the
waits after such a give-up already after 2 s until progress is seen again. A
call that lends the card memory (a blit, a capture, a texture span) is not
given up once the card has taken it
([busy or stopped](minigl-v29-zz9000-transport.md#84-busy-or-stopped)). All of
this needs a `minigl.library` that reads the module's liveness bit.

The [wire-v9 transport](minigl-v29-zz9000-transport.md) defines the 68k wire.
[app-runtime.md](app-runtime.md#address-spaces-and-svc) describes the app's
user-mode GL veneers and pointer checks.

## Image and services

MiniGL uses module format `ZZM3`, ABI 3.0, with a 512-byte header. The manifest
assigns module id 4, name `MINIGL`, a fixed load address of `0x09800000` and
a 4 MiB image-and-BSS slot. Working memory is allocated separately. The
packer and linker reject relocation sections and enforce the slot bounds;
there is no firmware-symbol import interface.

The loader checks format, ABI, module identity, slot, file size, image SHA-256,
service requirements, quotas and hardware capabilities before calling init.
It rejects nonzero reserved header bytes, unknown image flags and owner
classes, and incompatible wire, descriptor, host-window or RasterIX CSR
versions. `RASTERIX_EF_REQUIRED` is reserved and rejected.

The image flags can require core 1, host-visible memory, VFP/NEON, RasterIX
EF and PL330. A module requiring RasterIX EF cannot load on standard firmware.
A CPU-capable module uses the firmware's graphics capability table to decide
whether RasterIX is available; it does not probe optional MMIO itself.

Modules obtain services from `zzm_services_t.get_service`. Each table starts
with `version` and `size`; consumers check both before using its callbacks.
The MiniGL resource tables are declared in
`ZZ9000_proto.sdk/ZZ9000OS/src/zzm_runtime.h`:

| Service ID | Table | Version | Use |
| ---: | --- | --- | --- |
| 1 | core | 3.0 | logging, monotonic time and fault reporting |
| 2 | memory | 3.0 | owner-tagged allocation, reallocation and quota use; optional allocation attributes when the table includes `alloc_attr` |
| 3 | cache | 3.0, optional 3.1 | owned-range data-cache and instruction synchronization; 3.1 adds `dcache_flush`, a clean and invalidate of any range of board DDR, used to [read memory the module does not own](minigl-v29-zz9000-transport.md#35-cache-rules-and-coherence) |
| 4 | reclaim | 3.0 | typed owner creation, close, reclaim and quarantine |
| 6 | host window | 3.0 | allocate/free a Z3 host-visible non-cacheable block |
| 7 | palette | 3.0 | generation, CLUT snapshot and indexed lookup |
| 8 | app GL host | 4.0, optional 4.1 through 4.3 | API guard, bound display, generation-qualified flip and flip wait; 4.1 adds [direct mailbox presentation](app-runtime.md#direct-presentation-on-the-mailbox-display), 4.2 adds per-frame feedback, and 4.3 adds the [display-list SVC flag](#app-display-lists) |
| 9 | profile | 3.0 | counter registration, time samples and snapshots |
| 10 | transport | 3.0 | descriptor, doorbell and capability publication |
| 11 | graphics hardware | 3.0 | capability record, CSR/FIFO access, PL330 and fence publication |
| 12 | native present | 3.0, optional | [page flipping](minigl-v29-zz9000-transport.md#page-flipping-on-a-picasso96-screen) for full-screen 68k contexts |

Service 5 (`jobs`) has no callable implementation. Worker registration is
part of the MiniGL registration envelope, `zzm_minigl_registration_v1_t`,
which contains the module's context, operation table and worker table.
`zzm_minigl_register` requires the reset-protocol-v2 field and the app callbacks.
The worker table has `has_work` and `poll`; it is not a general thread API.

## Transport memory

The host-window service allocates only on Zorro III, from the host-visible
heap between `SDK_MAILBOX_Z3_ADDRESS` (`0x08100000`) and
`HOST_VISIBLE_HEAP_END` (`0x08200000`), avoiding allocations already reserved
there. The result has a board offset, ARM address, size, attributes and
generation. The service invalidates any old PL310 lines before the module
writes through the non-cacheable mapping.

The module requests the full Z3 window, binds it, and publishes a big-endian
`MGTD` descriptor through the transport service. The 68k client uses the
addresses and capacities it reports. See
[descriptor discovery](minigl-v29-zz9000-transport.md#23-discovery-sequence)
and the [window layout](minigl-v29-zz9000-transport.md#32-transport-window-layout)
for the descriptor location, offsets and sizes.

Before requiring `MGTD`, a 68k client sends `MINIGL_MODULE_ACQUIRE` through
the SDK mailbox. Core 1 loads the module and allocates the window; success
returns the descriptor generation. A missing module returns
`SDK_STATUS_MODULE_MISSING`; failure to bind its transport returns
`SDK_STATUS_MODULE_MISMATCH`. Zorro II has no module transport window.

The client sends `MINIGL_MODULE_RELEASE` only after it has stopped traffic,
destroyed its contexts and forgotten the cached window pointers. A context
close alone does not release the window. The firmware holds a module
reference for each successful acquire and releases it at the matching release
or Amiga reset.

## Contexts and AAR apps

Wire contexts use typed `MINIGL_CONTEXT` owners and generation-qualified
handles; see [wire context creation](minigl-v29-zz9000-transport.md#61-context-creation-bridge_create).
An AAR GL binding uses a `MINIGL_APP_CONTEXT` owner, and the transport has a `MINIGL_TRANSPORT` owner.
The firmware also provides `MINIGL_MODULE` and `MINIGL_RIX` memory classes.
Per-context quotas and the shared MiniGL card-pool budget bound allocations;
see [memory-map.md](memory-map.md#adding-a-fixed-range) for the class caps.
Texture arenas grow on demand; their limits are defined in `minigl_pool.h`.
On RasterIX firmware, command buffers request the
[dedicated command window](memory-map.md#minigl-command-ring-window).
Older firmware or an unavailable window uses the ordinary heap.

Up to eight 68k contexts can share one RasterIX engine, subject to available
card memory. Each keeps its own targets, texture pages, sampler settings
and command buffers. Two programs can use the same texture number without
sharing an image. The module waits for pending work when the engine changes
hands, not after every packet. Closing one program leaves the others able
to use RasterIX. See [multiple contexts](minigl-v29-zz9000-transport.md#63-multiple-contexts).

The runtime admits one app GL binding at a time. The
[app runtime contract](app-runtime.md#address-spaces-and-svc) describes its
display-id checks. The runtime acquires the module, validates its registration and binds the
context. Failure returns `NULL` to the app; the internal helper reports
`AAR_E_NOSYS` for an unavailable module and `AAR_E_BUSY` for an existing
binding. There is no resident GL fallback. The bound display surface has the
[size limit of a wire context](minigl-v29-zz9000-transport.md#61-context-creation-bridge_create);
a larger surface makes the bind fail with `AAR_E_INVAL`.

The module's app wrappers bracket front-end calls with the firmware API guard.
Swap uses the app-host display and flip callbacks. Unbind, app stop and fault
reclaim release the binding and its module reference. The runtime exposes
the GL table through SVC veneers rather than making module addresses callable
from user mode.

For tracked swaps, firmware checks the MiniGL operation table's size before
calling `app_swap_tracked`. The module checks the app-host table's size and
the 4.2 feedback and worker callbacks before accepting a tracked swap.
The original swap and wire operations still work with a 4.0 app-host table.
This module also requires 4.2 for direct mailbox presentation.

Without stencil or synchronous presentation, an untracked direct-mailbox
swap on a `LATEST` binding can return with a frame still queued behind its
GPU fence, even when a spare back buffer was available. The worker
hands off the frame after the fence signals, even if the app makes no more
swaps or GL calls. GL calls also try the handoff as they return, at most once
every 100 us. Neither waits for the GPU. A busy mailbox is retried, and a
failed handoff loses the surface.

Such a swap can also return before it finds a writable back
buffer. The next operation that needs the target waits for ownership within
the original swap deadline. Tracked, stencil and synchronous swaps keep their
existing waits.

ARM app GL profiling is off by default. Use
`MODULE_EXTRA_CFLAGS=-DZZAPP_GL_PROFILE_DEFAULT=1` when building a diagnostic
module. This does not change the 68k trace controls.

The module accepts a frame when it seals and queues the colour target, then
carries the frame ID with that target until `flip_bound_tracked` or
`mailbox_present` accepts it. Firmware owns the result after that handoff.
A rejected handoff leaves the module to report an unconfirmed frame through
`finish_tracked`. GL unbind uses the same callback to cancel IDs still
owned by the module. These callbacks validate the bind generation.

Tracking keeps the pacing selected at bind. Direct mailbox swaps can return
before the frame reaches scanout, just as untracked mailbox swaps can.
The mailbox receives the ID with the buffer and settles the result when
the frame latches or is replaced.

The core-1 system worker can hand off a queued copy-mode or direct mailbox
frame without waiting for another swap. It selects the GL owner's record
for one nonblocking step in FIFO order. In direct mailbox mode this includes
the untracked swaps described above. In copy mode a tracked frame can
advance an untracked predecessor through the same path, while a queue of
only untracked frames stays swap-driven. If a tracked frame waits 30 seconds
for handoff, the module reports a timeout and leaves the colour target queued.

`glGetString` returns an app-readable string that stays valid until GL unbind,
even after queries for other names. `GL_EXTENSIONS` returns an empty string:
the AAR binding does not advertise the 68k MiniGL guest extensions.

App GL supports six user clip planes, initially disabled.
`glClipPlane` takes four doubles and captures the equation using the
current modelview matrix. Use `glEnable` and `glDisable` with
`GL_CLIP_PLANE0` through `GL_CLIP_PLANE5`. The ARM geometry stage clips
before either the CPU or RasterIX rasterizer draws the primitive. With
any user plane enabled, packed draws use the geometry path that keeps
eye coordinates for clipping.
In smooth polygon point mode a new boundary vertex uses its interpolated
color. Flat shading still uses the original provoking vertex.
The 68k wire protocol has its own user clip planes (`MW_CLIP_PLANE`); see
[Wire features drawn on the CPU](#wire-features-drawn-on-the-cpu).

The binding draws into and reads the swap target. In copy mode it rotates
three colour targets and presents the back one; the front target is the frame
the last swap queued. The front end opens an in-process context drawing and
reading the front target, so the module selects `GL_BACK` for both at bind and
maps `glDrawBuffer` and `glReadBuffer` of `GL_FRONT` and `GL_FRONT_LEFT` to it.
Without that, each frame's draws land in the previous frame's buffer and the
buffer a swap seals keeps its initial `0x000000ff` fill or an older frame.

### App display lists

The module fills `GenLists`, `NewList`, `EndList`, `CallList`, `CallLists`,
`DeleteLists` and `ListBase` together. Update both BOOT and `MINIGL.ZZM` to
use them. The module needs the app-host 4.3 flag from BOOT because older
residents do not validate the pointer and length passed to `CallLists`.
Ordinary GL calls still work with older BOOTs and modules.

`GL_COMPILE` records commands without applying their server state.
`GL_COMPILE_AND_EXECUTE` applies the commands as it records them. Queries,
client array and pixel-store settings, texture and list name management,
`Finish`, and `Flush` execute immediately. A list keeps copies of array
data, matrices, input vectors and texture pixels. It uses the array and
unpack settings that were in effect when the app issued each command.
Settings such as matrices, the bound texture, current color, and list base
come from the server state at replay, unless a recorded command changes
them first.

`CallLists` adds the current list base to each offset. It accepts byte,
short, and int offsets (signed or unsigned), floats truncated to integers,
and the big-endian `GL_2_BYTES`, `GL_3_BYTES`, and `GL_4_BYTES` encodings.
`CallList` and `CallLists` ignore undefined names. Nested calls look up
the current definition of a name, up to 64 levels.
List storage uses the app GL context's allocation budget and is released
at unbind or reclaim. If compilation runs out of memory, `EndList` reports
`GL_OUT_OF_MEMORY` and keeps the previous definition.

`glIsList` is true from a successful `EndList`, including for an empty list.
A name reserved by `GenLists` is not yet a list. Deletion clears the
definition. Material changes keep the immediate renderer's behavior: it
samples material state at `End` for the `Begin`/`End` block.

### RasterIX colour mask

On an image that reports bit 6 (`COLOR_MASK`) of CSR `0x58`, a draw whose
colour mask keeps some of red, green and blue runs on RasterIX: the fragment
pipeline reads the destination, keeps its value in every masked component
and writes the whole pixel. A colour clear with such a mask still runs on the
CPU, because the clear does not go through the fragment pipeline.

An older image applies the colour mask to whole bytes of its RGB565 pixels,
and red, green and blue share those bytes. There a draw or clear whose colour
mask keeps some of red, green and blue but not all of them runs on the CPU,
because with green masked RasterIX would leave red unwritten too.

On every image a draw with all three on or all three off, and a colour clear
with all three on, run on RasterIX whatever the mask says for alpha, which
RGB565 does not store.

### RasterIX depth writes

A draw writes depth only when `GL_DEPTH_TEST` is enabled and the depth
mask allows writes. A background drawn with the test disabled leaves the
depth buffer intact. `glClear(GL_DEPTH_BUFFER_BIT)` still clears depth
with the test disabled, unless `glDepthMask(GL_FALSE)` blocks the clear.

### Triangles on the ARM

The CPU rasterizer draws filled triangles in batches
(`minigl_raster_span.h`). It collects the pixels a triangle covers, tests
their depth, and passes groups of up to 64 that survive through the texture
units, the texture environments, fog and the store, one stage at a time. The
stages use NEON through `minigl_vec.h`, which also has a plain C form so that
the host tests run the same code. Colours are 16-bit fractions between the
stages and are rounded to 8 bits once, at the end.

Coverage and depth are computed as in the scalar loops, to the bit, so a
draw with `GL_EQUAL` meets the pixels of an earlier one whichever path drew
either. Texture filters use weights of 1/256. Where the level of detail
changes little over a triangle, it is interpolated from the vertices instead
of computed for each pixel.

For two 2D textures with `GL_MODULATE` on unit 1, the final alpha cannot
exceed the alpha sampled from unit 1. With `GL_GREATER` or `GL_GEQUAL`, unit 1
is sampled first and a pixel that fails on that bound goes no further. This
saves work on transparent layers such as fur.

The scalar loops still draw triangles that need the stencil test, a logic
operation or a 3D texture, and untextured triangles of one colour without
fog.

### RasterIX blend equations

`GL_FUNC_ADD` blends on every RasterIX image. `GL_FUNC_SUBTRACT`,
`GL_FUNC_REVERSE_SUBTRACT`, `GL_MIN` and `GL_MAX` blend on RasterIX when the
image reports bit 5 (`BLEND_EQUATION`) of CSR `0x58`; the firmware then
writes the equation into bits 11:9 of the feature register (see
`rtl/zz9k_rix/README.md`). On an older image a draw that blends with one of
them runs on the CPU with the fallback reason `blend equation`. The equation
applies only while blending is enabled: a draw with blending off runs on
RasterIX whatever equation the application left set, and the passes the
module blends itself (the lightmap and secondary-colour passes) always add.

RasterIX computes a subtraction from the two blend products and rounds once,
where the CPU rasterizer rounds each product to 8 bits first, so a channel
can differ by one 8-bit step before the RGB565 store, as it already can for
`GL_FUNC_ADD` with factors other than `ZERO` and `ONE`. `GL_MIN` and
`GL_MAX` ignore the factors and are exact. A blend also reads the
destination back from RGB565, where the CPU rasterizer keeps 8 bits, and a
subtraction passes that difference on. In the xsim replay of the
`blend_equation` capture scene (see `test/rix_xsim/README.md`) every pixel
of the five strips is within one RGB565 step of the CPU frame except 4 of
307,200 pixels, which are two green steps off in the `GL_FUNC_SUBTRACT`
strip; `blended_quad` still matches the CPU frame exactly.

### RasterIX flat shading and REPLACE alpha

A draw runs on RasterIX only where it gives the colours the CPU rasterizer
gives; otherwise it goes to the CPU. The two rules below, for flat shading
and for `REPLACE` alpha, need no capability bit or new register encoding, so
every image follows them.

Under `GL_FLAT` every triangle takes the colour of one provoking vertex on
all three vertices, so the colour planes of its descriptor have zero gradient.
This holds whether or not the draw has a secondary colour. The CPU rasterizer
and RasterIX both use the vertex GL names:

- a triangle list, a strip and a fan: the third vertex of each triangle;
- a quad: its fourth vertex, for both of its triangles;
- a quad strip: the last vertex of each quad, vertex `2i+3`, for both of its
  triangles;
- a polygon: its first vertex, for every triangle.

A triangle cut by the frustum or a user clip plane keeps the colour of the
original's provoking vertex on every piece.

Quads and polygons reach the rasterizer in two forms. The 68k library lowers
`GL_QUADS` and `GL_QUAD_STRIP` itself into a triangle list (`(v0, v1, v2)`
and `(v0, v2, v3)` for a quad, `(v0, v1, v3)` and `(v0, v3, v2)` for a strip
pair) and, under `GL_FLAT`, gives the third vertex of both triangles the colour
of the quad's last vertex. It sends `GL_POLYGON` as a fan whose vertices all
carry the first vertex's colour. The wire primitives `GL_QUADS`,
`GL_QUAD_STRIP` and `GL_POLYGON` (7 to 9) are sent only in `MW_DRAW_LOWERED`,
which the library uses when a polygon mode other than `GL_FILL` is set and
when a draw has texture units 2 to 5 enabled. The module lowers those into
the same triangles and applies the rule above to them.

For packed indexed triangle lists with XYZ positions, the module can reuse a
vertex's transformed data wherever the same index appears in the draw. This
also works with lighting and texture coordinate generation. Clipping and
flat shading follow the same rules as for triangle lists sent without indices.

With lighting and culling enabled, such a draw computes only the clip
positions at first. A vertex is lit when the first triangle that survives
clipping and culling uses it. Lights are evaluated four at a time, and a
highlight is skipped when the lights or the material have no specular colour in
common.

Both passes of the lightmap path carry the flat colour. The draw's own pass
of a secondary-colour draw carries the flat primary colour and its secondary
pass the flat secondary colour. The packed draw fast path applies the rule too. The older
array-draw entry gives a quad its last vertex and a polygon its first, and
RasterIX follows it there.

The classic environments follow table 3.22 of GL 1.x for each texture class.
`GL_REPLACE` with an RGB texture (`GL_RGB`) or a luminance texture
(`GL_LUMINANCE`) keeps the fragment's alpha on the CPU: the result is the
texel's colour with the incoming alpha. Those textures are stored as RGB565 or
LA88 with alpha 1, and the usual `REPLACE` mapping that takes alpha from the
texture would write 1. The firmware therefore sends the environment of such a
draw with the alpha function reading the primary colour and the colour
function reading the texture. An alpha texture (`GL_ALPHA`) is stored as
(1, 1, 1, A); under `GL_REPLACE`, `GL_BLEND` and `GL_ADD` the colour function
reads the primary colour instead and the alpha function stays the mode's.
`GL_MODULATE` by that white already keeps the fragment's colour, and
`GL_DECAL`, which GL leaves undefined for alpha textures, mixes the stored
white by the texel's alpha. The classic environment words keep the two
functions apart. Textures with colour and alpha take both from the texture.
The environment follows the texture the draw samples, so two draws with the
same GL environment and textures of different classes send different
environments.

In the lightmap path, unit 0 is drawn first with the rule above. The second
pass applies unit 1's modulation by blending, which multiplies the alpha
already in the frame by the alpha of the second pass, so that pass reads
alpha from its own texture. An RGB lightmap reads alpha 1 and leaves the
alpha alone, as `MODULATE` with an RGB texture does on the CPU. When the
unit 0 texture is RGB the two passes have different environments, and the
second pass writes its own instead of reusing the first. `MODULATE`, `ADD`
and `BLEND` multiply the fragment alpha by the texture alpha, and `DECAL`
keeps the fragment alpha. An RGB texture reads alpha 1, which gives the same
result as the CPU in all four, so they need no change.

A draw that textures unit 1 with unit 0 off samples unit 1's texture into
the primary colour, which is what unit 0 does alone. RasterIX draws it on
TMU0 with unit 1's texture, environment, environment colour, LOD bias and
texture coordinates, under the same rules as a unit 0 draw. With `GL_COMBINE`
or a cube map on unit 1 the draw stays on the CPU with the reason
`gl13 texturing`, because the module maps the combiner and selects cube faces
for unit 0 only.

### RasterIX polygon offset

`GL_POLYGON_OFFSET_FILL` draws on RasterIX. The backend adds GL's bias,
`factor * max(|dz/dx|, |dz/dy|) + units * r`, to the window depth of the
three vertices of each filled triangle before setup. Window depth is an
affine plane in screen space, so every fragment moves by the same amount.
`r` is one step of RasterIX's Z16 depth buffer (1/65535) whatever depth size
the context asked for. The CPU rasterizer computes the bias once per
polygon; RasterIX does it per triangle, which is the same for a planar
polygon. GL clamps the biased depth per fragment, and so does RasterIX: it
saturates the interpolated depth to [0, 1] before the depth test, so the
vertices keep the unclamped plane. A bias of -1 or less, or 1 or more, takes
every fragment to 0 or 1, and the triangle is drawn at that depth; this
keeps the vertices inside the range RasterIX's depth interpolation holds.
`GL_POLYGON_OFFSET_LINE` and `GL_POLYGON_OFFSET_POINT` affect only polygons
drawn in line or point mode, and those stay on the CPU. The triangles RasterIX
draws for points and lines primitives take no offset. Offset values set while
no offset is enabled do not affect a draw.

### RasterIX lines

`GL_LINES`, `GL_LINE_STRIP` and `GL_LINE_LOOP` of width 1 draw on RasterIX.
The backend queues each segment as a parallelogram one pixel across, split
into two triangles, and sets the tie rule of each edge so that the triangles
cover the pixels the CPU rasterizer draws:

- along the major axis, every pixel whose centre lies between the endpoints,
  both ends included;
- across it, the one pixel whose centre lies in `[c - 1/2, c + 1/2)` of the
  point `c` where the line crosses that column or row.

A pixel on the diagonal the two triangles share is drawn once. RasterIX holds
vertex positions to 1/32 pixel, so an endpoint off that grid is rounded, and
where the line passes within that rounding of a pixel boundary the pixel next
to the CPU's can be drawn, as with triangles.

Colour, depth and texture coordinates vary along the line as on the CPU. Flat
shading takes both colours of the segment's second vertex, and a segment of
zero length draws the CPU's one-pixel square. Wider lines, and lines with a
cube map bound, run on the CPU with the reason `draw rejected`.

### RasterIX fog

`GL_FOG` with `GL_LINEAR`, `GL_EXP` or `GL_EXP2` draws on RasterIX under a
perspective projection, and under an orthographic one where each primitive
lies at one eye distance (below). The fog unit mixes the RGB of each fragment toward
the fog colour and leaves alpha alone, as GL does, by a factor it reads from
a table of 33 points. The backend sets the fog feature bit, writes the fog
colour when it changes and the table when the mode, its start and end or
density, or the fog base (below) change, and does so before the
triangles that use them. A draw whose fog state equals the previous draw's in
the same command buffer writes neither.

The unit looks the table up by the reciprocal of a value it interpolates
across each triangle. The backend fills that value with the reciprocal clip
w, which is linear in screen space. When the fourth row of the projection is
(0, 0, -s, 0), as `glFrustum` and `gluPerspective` give with any window
offset, the clip w is `s` times the eye distance `d` that GL fog depends on.
Each vertex's reciprocal w is multiplied by `s * b`, with `b` the fog base
distance of the draw, so the unit sees `d / b`, and the point at `W = 2^i`
holds the CPU rasterizer's fog factor of the distance `b * 2^i`, clamped to
[0, 1]. Nothing else uses that value, and a draw without fog keeps the plain
reciprocal w.

The base depends on the near distance `n` of the projection and on the fog.
It is `n / 4` for `GL_EXP` and `GL_EXP2`. A `GL_LINEAR` fog whose start is
below its end takes half its start, but no more than `n` and no less than
`n / 4`, so a linear fog that starts at `2 * n` or later has `b = n`.

The table is an approximation of the fog function:

- The unit interpolates linearly in the reciprocal between two points, not
  in the distance. `GL_EXP` and `GL_EXP2` are smooth enough for that to be
  close. `GL_LINEAR` is exact at the points and between two of them can
  differ by up to 17% of its change over that octave.
- A value of 0.5 or more, which is `W` of 2 or less, reads as no fog. That is
  every distance up to `2 * b`. For `b = n / 4` a visible fragment, at least
  `n` away, gets 0.25 or less and is fogged like the rest. A linear fog with a
  larger base is 1 up to its start, which is at least `2 * b` away, so it
  loses nothing either.
- The unit receives the value with 15 fractional bits, so the distance it
  resolves is accurate to about `d / (b * 2^15)` of itself, and from
  `b * 2^15` on the value reads zero, which fogs fully. A larger base therefore
  steps more finely and reaches further.

A linear fog from `0.3 * f` to a far plane `f` gets about `76000 * n / f`
steps: some 760 at `f = 100 * n` and some 8 at `f = 10000 * n`, where the
steps can be seen. The CPU rasterizer draws such a scene several times more
slowly, so these draws stay on RasterIX.

A draw with a lightmap on unit 1 that qualifies for the two-pass lightmap
path, tests with `GL_LEQUAL` and writes depth takes a third pass when it is
fogged. For a fog factor `f` and a fog colour `F` the result is
`f * C0 * C1 + (1 - f) * F`. The first pass fogs unit 0's result toward black, the second multiplies by unit 1
without fog, and the third draws the first pass's triangles again in black,
fogged toward `F`, and adds them. Each pass covers all triangles of the draw
before the next one starts. Two triangles of one draw that meet at exactly
the same depth therefore get the last two passes twice where they overlap.

Under an orthographic projection, whose fourth row is (0, 0, 0, 1), the clip w
is 1 and says nothing about the distance. Each vertex brings the fog coordinate
the CPU rasterizer interpolates instead, and the CPU fogs by its magnitude. A
triangle, line or point whose vertices have one coordinate `c` (one eye
distance, on one side of the eye) is fogged by `f(|c|)` all over: its draw
writes a table that holds `f(|c|)` at every point and a constant value of 0.25,
which reads it. The next primitive with another coordinate continues the draw
with its own table. A primitive whose vertices have different coordinates would
need a factor that varies across it; the draw then stays on the CPU with the
fog reason. If part of the draw has already gone to RasterIX (a draw longer
than one command buffer), a CPU redraw would draw that part twice, so such a
primitive takes the coordinate of its first vertex. The packed fast path
computes no fog coordinates, so packed draws under such fog take the general
path.

The draw stays on the CPU, with the fog reason, for any other projection whose
fourth row is not (0, 0, -s, 0) or whose third row has x or y terms, for a
modelview that changes w, for a fog mode GL does not have, for a lightmap
draw outside the case above or under an orthographic projection, for a
secondary colour (its pass would fog its terms separately), and when the fog
factor is above 1/64 anywhere from `b * 2^15` to the far plane (to infinity
without one). The factor is monotone in the distance
in every mode but does not always fall, as with linear fog whose start is above
its end, so the two ends of that range are checked. Clears are not fogged and
do not depend on any of this.

With the affine modelview the backend requires, an object w other than 1
breaks two things. Wire draws fog `|eye z / eye w|` on the CPU while the plane
carries `|eye z|`, and on every path the near plane moves to `n * w`, so the
plane value is no longer bounded and geometry the CPU fogs as near can
read the unit's no-fog cutoff. A fogged draw with any vertex whose w is not 1
therefore stays on the CPU with the fog reason, on the wire path, for packed
draws (one whose position carries w takes the general path so that every w
is checked) and for the array draws of the older vertex layout.

### RGB565 uploads from AAR apps

Pass native RGB565 words to `glTexImage2D` or `glTexSubImage2D` as `GL_RGB`
and `GL_UNSIGNED_SHORT_5_6_5` with `GL_UNPACK_SWAP_BYTES` off. The module
uses NEON for both byte orders, so there is no need to swap the pixels or
expand them to RGBA8 first. For a source already in big-endian order, turn
`GL_UNPACK_SWAP_BYTES` on. These calls still copy the pixels.

### Textures from card memory

A picture that is already in ZZ9000 card memory, such as the RGB565 shared
buffer output of a media session, can become a texture without crossing the
Zorro bus. With a `minigl.library` that supports it, a program calls
`glTexSubImage2D` on level 0 of a `GL_TEXTURE_2D` with `GL_RGB` /
`GL_UNSIGNED_SHORT_5_6_5` and a pixel pointer into card memory. The library
then sends the card a reference
([`MW_TEXTURE_SPAN`](minigl-v29-zz9000-transport.md#57-texture-sub-image-from-card-memory-mw_texture_span))
and the card reads the pixels from its own memory. There is no new call. Only
`glTexSubImage2D` on a level that is already defined does this:
`glTexImage2D` always copies the pixels over the bus, so define the textures
once and update them after that.

A program can rely on this:

- The texture holds the same texels, and draws the same, as if the pixels had
  been sent over the bus, including `GL_GENERATE_MIPMAP` and the errors for an
  unknown texture or a rectangle outside the level.
- The card has finished reading when the call returns, so the buffer can then
  be reused for the next picture.
- With a library or a module that lacks the feature, the same call copies the
  pixels over the bus as before.

For video, the RasterIX texture unit's limit of 256 texels a side decides the
layout. A larger texture is drawn from
[tiles](#textures-above-256-texels), which a picture that changes whole has to
fill again where they are drawn, and windows that overlap hold a texel up to
four times. A grid of textures whose sides are powers of two up to 256, drawn
1:1, writes each picture once:

- Give them the `GL_RGB` internal format. RasterIX then stores the source's
  RGB565 bits, and an update writes only the rectangle that changed. An
  `GL_RGBA` texture defined without data is stored as RGBA4444.
- Set both filters to `GL_NEAREST` and the wraps to `GL_CLAMP_TO_EDGE`, and set
  `GL_GENERATE_MIPMAP` to `GL_FALSE`: MiniGL turns it on for a new texture.
- A 640x360 picture fits three columns (256, 256 and 128 texels) by two rows
  (256 and 104 of them). Update each texture from its part of the picture with
  `GL_UNPACK_ROW_LENGTH`, `GL_UNPACK_SKIP_PIXELS` and `GL_UNPACK_SKIP_ROWS`.

A texture set up that way (`GL_RGB`, power-of-two sides up to 256, level 0
alone, no mipmap generation, not attached to a framebuffer) is the fast case: a
`glTexSubImage2D` from card memory only swaps the bytes of the pixels into
RasterIX's texture memory. The CPU copies of the texture are brought up to
date from there when something needs them, such as a later
`glTexSubImage2D` from Fast RAM, switching mipmap generation on or a draw on
the CPU. The result is the same.

### Sub-images

The work of `glTexSubImage2D` follows its rectangle:

- The CPU renderer's copy gets the rectangle (and, with `GL_GENERATE_MIPMAP`,
  the texels generated from it). RasterIX's copy of each generated level gets
  only those texels too, at any size: an update that falls in the last column
  or row of an odd level, which the next level leaves out, stops there.
- For a 2D texture stored at its own size with only level 0 and no framebuffer
  data, RasterIX can wait until the next draw to copy the rectangle from the
  CPU renderer. It joins updates when the enclosing rectangle costs no more
  texels than the two updates separately. Otherwise it copies the first
  rectangle before keeping the second. Before writing part of the texture
  directly from card memory, RasterIX copies any pending rectangle to the
  pages. A full replacement skips that copy. Both card writes finish during
  the call. Deleting other textures or growing the texture pool preserves
  pending updates.
- [Tiles](#textures-above-256-texels) get the rectangle.
- A texture stored at another size than defined (a size above 256 or not a
  power of two, a cube face included) is only marked. The next draw that reads
  that image reduces the marked cells of an 8 x 8 grid over each level again,
  once, however many sub-images came before.

What the card stores may drop alpha or colour bits (RGB565, RGBA4444,
RGBA5551), and a draw that would show the loss goes to the CPU. A sub-image adds what its
texels lose to what the level had. It does not look at the rest of the level,
so a loss that a later sub-image overwrites still counts until the whole level
is written again. Such a draw then runs on the CPU although the card could
draw it, and never the other way round.

`glCopyTexSubImage2D` and render-to-texture still write the whole level.

### What the card stores: `GL_RGB5_A1`

RasterIX samples 16-bit texels. The card picks the format from the level 0
definition, of each face for a cube map:

| Texture | Stored as |
|---|---|
| RGB internal format | RGB565 |
| `GL_RGB5_A1` | RGBA5551, opaque images too |
| Luminance, luminance-alpha or intensity, on an image with `TEXEL_LA` | LA88 |
| Anything else, level 0 fully opaque | RGB565 |
| Anything else | RGBA4444 |

So a program that wants five bits of red, green and blue for a sprite or tile
with cut-out edges defines it with the internal format `GL_RGB5_A1`, in
`glTexImage2D`, `glCopyTexImage2D` or `gluBuild2DMipmaps`. Only the internal
format counts, not the format or type of the data: `GL_RGBA` with
`GL_UNSIGNED_SHORT_5_5_5_1` data is still stored as RGBA4444, and
`GL_COLOR_INDEX` data given to a `GL_RGB5_A1` definition is a `GL_RGB5_A1`
texture, expanded through the palette and then stored as RGBA5551. A texture
with an indexed internal format (`GL_COLOR_INDEX` or
`GL_COLOR_INDEXn_EXT`) is not covered, whatever the internal format of its
colour table. Every 31.x `minigl.library` already sends the internal format,
so only the module has to be new. The bitstream does not change.

3D textures are not covered either. They stay on the CPU, which samples their
alpha unrounded, all eight bits of it.

All levels of a texture are stored in the format chosen for level 0. A draw
that can sample a level which is `GL_RGB5_A1` when level 0 is not, or the
reverse, goes to the CPU.

What differs from RGBA4444 (and RGB565), which the module used for these
textures before:

- There is one bit of alpha. A value of 128 or more becomes 255, a lower one
  becomes 0, where RGBA4444 kept 16 steps. Soft edges turn hard, and a mipmap
  level of a cut-out image, whose alpha is the average of the level above, is
  cut at one half. A linear filter still gives values in between at the edge
  when the texture is drawn. The CPU renderer's copy holds the same one bit,
  so a draw that falls back to the CPU cuts at the same places.
- An opaque `GL_RGB5_A1` image has five bits of green. It was stored as RGB565
  before, with six.
- The texture unit widens a five-bit value `v` to `(v << 3) | ((v >> 1) & 7)`,
  which is up to 4 of 255 from repeating the top bits. The five bits reach the
  RGB565 frame as stored.
- A draw on the CPU still samples eight bits of red, green and blue, as it
  does for the other formats. A `GL_COMBINE` draw goes there when the texture
  holds values that RGBA5551 cannot keep.

### GL 1.3 texturing

The CPU rasterizer implements the wire-v9 GL 1.3 texturing capability
reported by `MW_FEATURES`. RasterIX can run `GL_COMBINE` in one pass when
the only enabled texture is 2D unit 0. `REPLACE`, `MODULATE`, `ADD`,
`ADD_SIGNED`, `INTERPOLATE` and `SUBTRACT` support their RGB and alpha
operands and scales of 1, 2 and 4. `TEXTURE0` aliases `TEXTURE`, and
`PREVIOUS` reads the primary colour at unit 0. Unused arguments are ignored.
`ZERO` and `ONE` can share the constant register if no live argument
needs `CONSTANT`.

When the image also reports the COMBINE bit (bit 2) of the read-only TEXTURE
register at CSR offset `0x58`, RasterIX runs three more groups of
`GL_COMBINE` state on unit 0:

- `DOT3_RGB` and `DOT3_RGBA`, ARB and EXT. The image sums the three exact
  products and rounds once, so the result is the 8-bit value the CPU renderer
  computes. The ARB functions apply `RGB_SCALE`, the EXT functions neither
  scale, and `DOT3_RGBA` puts the dot product in alpha without reading the
  alpha arguments, as on the CPU.
- The ATI combine3 functions `MODULATE_ADD_ATI`, `MODULATE_SIGNED_ADD_ATI`
  and `MODULATE_SUBTRACT_ATI`, for RGB and for alpha.
- `ZERO` and `ONE` sources next to a live `CONSTANT` argument. They then read
  zero through render-config register 21 instead of the constant register.

Every TMU0 texture environment the firmware sends on such an image is
followed by a write of register 21: zero for the classic environments and
for `GL_COMBINE` state that needs none of the above. An image without the
bit has no register 21 and keeps all three groups on the CPU. Its RTL
rounds each DOT3 product before summing and scaling it, which can be off by
12 steps for a dot product of zero.

When the image also reports `TEXEL_LA` (bit 4 of the same TEXTURE register),
luminance, luminance-alpha and intensity are stored as LA88 instead of RGB565
or RGBA4444. LA88 is one byte of luminance and one byte of alpha, 16 bits,
so a texture uses the same pages and the same DDR bandwidth as the 16-bit
formats. Luminance is stored with alpha `0xFF`, luminance-alpha with the
source alpha, and intensity with alpha equal to luminance. The unpacker
replicates luminance into RGB, so those three classes are exact at 8 bits,
including a linear sample and a scaled combine operand. Alpha-only textures
stay on the CPU: a combine stage can still need RGB from the previous colour,
which an alpha texel does not hold. An image without the bit stores these
classes as RGB565 when the definition is opaque and as RGBA4444 otherwise,
and the same draws fall back when that storage drops a bit the combine reads. An
intensity texture reads alpha equal to its intensity whatever format its data
came in, so it is opaque only when every texel is 255.

A 32-bit texel is not implemented. It would double storage (a 256x256 level
0 is 262144 bytes instead of 131072) and would not fit
`MINIGL_RIX_TEXTURE_VIRTUAL_BYTES` (262144), which is a 256x256 16-bit level
0 plus the mip half. A 32-byte cache line would hold 8 texels instead of 16,
and a cold bilinear quad would still move 64 or 128 bytes but miss twice as
often. Packing luminance into 8 bits inside the current 16-bit slot saves no
pages and no DDR. The cache-line and address-width figures are in
`rtl/rasterix/PATCHES.md`.

Sampled textures must fit without resizing and use the same nearest or
linear filter for minification and magnification, or have their draw split
by filter as described under "Split filters" below. Mip selection on textures
larger than 1×1 stays on the CPU because RasterIX uses a different footprint.
Draws fall back when the sampled format cannot preserve a required component
or when repeated operands or scaling would amplify source quantization
beyond RasterIX's RGB565 precision. The alpha function's texture arguments
count only when a blend or the alpha test is enabled: its result is the
fragment alpha, and RasterIX draws into RGB565, which keeps none. An RGB
argument that reads the texture alpha always counts. DOT3 counts as scaling, since it
multiplies by four, so its texture arguments must be stored without loss and
sampled with nearest filtering unless the image is a single texel. Crossbar
reads from another unit and `GL_COMBINE` with multiple enabled units stay on
the CPU. The classic two-pass lightmap path is unchanged.

A lit draw with `GL_SEPARATE_SPECULAR_COLOR` runs on RasterIX in two passes
per triangle. One pass is the draw without the secondary colour: the lit
primary colour, which leaves the specular term out, and the texture
environment of unit 0. The other draws the same triangle with the secondary
colour as the vertex colour, the texture off and no depth writes, and keeps
the colour mask of the draw. Whichever runs second blends with `ONE, ONE`,
which the blender saturates. The two passes must meet the same fragments.

Usually the draw's own pass runs first and the secondary colour is added
after it. A draw that writes depth then runs the secondary pass with
`GL_EQUAL`. That covers exactly the fragments the first pass wrote for
`LEQUAL`, `GEQUAL`, `EQUAL` and `ALWAYS`: a fragment that passes leaves the
stored depth equal to its own, and one that fails leaves it different. A
draw that writes no depth repeats its own depth function in both passes, and
a draw without a depth test has none in either.

`LESS`, `GREATER` and `NOTEQUAL` can fail a fragment whose depth already
equals the stored one, which `GL_EQUAL` would then pass, and `NEVER` writes
nothing. A draw that writes depth with one of those runs the passes the other
way round: the secondary colour first, unblended, with the draw's depth
function and no depth writes, then the draw's own pass added with
`ONE, ONE`, with the same function and the draw's depth writes. Only the
second pass writes depth, so both test against the same stored depth and
pass for the same fragments. Before December 2026 these draws stayed on the
CPU. The other order would cover every function, but it rounds the secondary
colour to RGB565 first. In the xsim replays that left RasterIX's frame lower
than the CPU's more often (see the `secondary_less` scene in
`test/rix_xsim/README.md`), so it is used only where the usual order cannot
be.

The secondary colour of a vertex is the specular term that lighting computes
for the face being drawn, so a back face under two-sided lighting uses the
back material. Smooth shading interpolates it. Flat shading takes both
colours from the provoking vertex, the last vertex of the triangle, as the
CPU rasterizer does.

The passes always alternate, one triangle at a time. Two coplanar triangles
of one draw can both pass the first pass, and running every first pass before
every second pass would then add the secondary colour twice. A secondary pass
that runs first writes no depth, so batched it would test each triangle
against the depth from before the draw. The lightmap path keeps its own
batching.

The CPU rasterizer adds the secondary colour to the result of the texture
environments and rounds once. RasterIX stores the first pass as RGB565 before
the second pass adds to it, so the two frames are not bit-exact. In the xsim
replay of the `secondary_light` scene (see `test/rix_xsim/README.md`) every
channel is within one RGB565 step of the CPU frame. In `secondary_less`,
which runs the passes the other way round, 35 of 307,200 pixels are two
steps off and most others that differ are one step low. On a card, a lit
quad pair with `LEQUAL` and depth writes
differed from the CPU frame by one step in 167 of 256 sampled pixels and by
two steps in the blue channel of one pixel.
Both quads have the same w at every vertex. RasterIX interpolates vertex
colours linearly in screen space: the perspective correction of colours in
upstream `AttributeInterpolator.v` is left out, for the primary colour of
every draw and so for the secondary colour too. The CPU rasterizer corrects
both for perspective, so on a triangle whose w varies strongly a highlight
can differ by far more than one step.

The draw stays on the CPU when blending, the alpha test or the stencil test
is enabled, when unit 1 is also enabled (the second pass belongs to the
lightmap there), or when other GL 1.3 state applies: a third or later unit, a
cube map, R or Q texture coordinate generation, normal map or reflection map
generation, or a LOD bias on an image without the LOD capability. Fog with a
secondary colour stays on the CPU with its own reason (see RasterIX fog); polygon
offset biases both passes alike. Eye linear, object
linear and sphere map generation of S and T is computed on the ARM before the
triangles are recorded, as for every RasterIX draw, and does not keep the
draw on the CPU.
`GL_COMBINE` on unit 0 composes with the secondary colour, because the
combiner result is the first pass: a combine draw that RasterIX runs alone
runs with the secondary colour too. The wire state has no logic op, so there
is none to refuse.

Mirrored repeat and clamp to border run on RasterIX when the image reports
the WRAP bit of the read-only TEXTURE register at CSR offset `0x58`. The
driver reads that register once when it initialises, next to the stencil
capability. An image without the register reads zero there, and the firmware
then keeps both wraps on the CPU. A texture whose only extended
sampler state is one of these wraps on S or T draws on RasterIX through the
same paths as any other 2D texture: unit 0 alone, the second pass of the
two-pass lightmap path, and `GL_COMBINE` on unit 0. A unit 0 cube map is
drawn as six 2D textures, described below. Anisotropy above 1 still selects
the CPU, and so does a texture whose base image was resampled to a power of
two. A base or max level, LOD limits and a LOD bias select the CPU
unless the image also reports the LOD capability, described below.

A tap outside the image on a border axis reads the stored texel as zero.
That is opaque black from an RGB565 texture and transparent black from an
RGBA4444 or RGBA5551 texture, while the CPU samples (0, 0, 0, 0) from every
texture. Draws with a border wrap run on RasterIX only where the result is the
same. An RGBA4444 or RGBA5551 texture is fine in every classic environment. An
RGB565 texture
is fine when the draw enables neither blending nor the alpha test and the
environment is not `DECAL`. An RGB texture under `REPLACE` is exact in every
case, because the fragment alpha is what both sides write for it (see RasterIX
flat shading and REPLACE alpha). Under `GL_COMBINE` the CPU
reads alpha 1 from RGB and luminance textures and alpha 0 from the other
classes, so a draw runs on RasterIX when the storage gives the same alpha:
RGB565 for those two classes and RGBA4444 for the rest. LA88 unpacks texel 0
to transparent black, like RGBA4444, so a luminance texture stored as LA88
does not match a border tap under `GL_COMBINE` (the CPU reads alpha 1) and
that draw stays on the CPU. In the classic environments, with or without
blending or the alpha test, luminance, luminance-alpha and intensity on LA88
run on RasterIX with a border wrap, because the CPU consumes the same
(0, 0, 0, 0) sample as stored there. Luminance-alpha and intensity on LA88
also match under `GL_COMBINE`, because both sides read alpha 0. The second pass of
the lightmap path always qualifies, because it modulates without blending or
the alpha test. Mirrored repeat has no such condition.

Texture coordinates above 4 in magnitude on a draw with a mirrored or border wrap are
not wrapped back by whole tiles, as repeat draws still are: an odd number of
tiles would swap the mirror direction, and a border or clamped axis has no
tile to remove. The firmware scales the texture coordinates of each vertex
together with their Q instead, which keeps the ratio the TMU samples. A
vertex whose ratio on a mirrored or border axis reaches 32768, half of what
the TMU's S16.15 coordinate holds, sends the draw to the CPU. This applies to
unit 0 and to the second pass of the lightmap path alike.

A triangle of a plain repeat draw (repeat on both axes, no extended wrap, unit
Q) that spans many repeats needs the same care. The TMU interpolates S, T and
Q in S3.28 accumulators that wrap at 8, and the ratio S/Q that its perspective
unit computes wraps at 16 to 32 repeats: 27.7 when the three vertices have the
same w, as in a 2D draw. Past either limit the texture jumps part way across
the triangle. Because RasterIX takes the mip level from the step to the
pixel's diagonal neighbour, the last pixel before the jump reads the jump as a
step of dozens of texels and selects a far coarser level; on a quad that is
one row and one column of pixels. When the whole-tile subtraction of setup
would leave a coordinate above 6 in magnitude, the firmware subtracts the
whole repeats of the triangle's centre instead and scales S, T and Q together
by a power of two. A triangle that still reaches more than 27 repeats from its
centre (15 when w differs between its vertices) is drawn as several
descriptors of the same triangle, each with its bounding box cut to one
rectangle and its coordinates centred on the repeats the triangle takes there.
The rectangles halve the triangle's bounding box (cut to the scissor and the
target) across its longer side until the coordinates at the corners of the
triangle's part in each rectangle fit. The edges stay the triangle's and the
rectangles do not overlap, so every pixel is covered as before, once, with the
same colour, depth and texture coordinate up to whole repeats. GLBench 1.0's
lake, one quad repeating 24 times across and 40 times into the distance, is
drawn this way. Both passes of a lightmap draw use the same rectangles, each
centred on its own coordinates.

A triangle that would need more than 64 rectangles sends its draw to the
CPU. A draw too large for one command buffer is submitted in parts while it
is recorded, and the CPU cannot redraw only the rest of it. When such a
triangle comes after the first part has gone to RasterIX, it is drawn there
with the whole-tile adjustment of setup (a `GL_COMBINE` draw: with S, T and Q
scaled by a power of two), and its texture can jump where the planes wrap.

### Nearest filtering on scaled images

Set both filters to `GL_NEAREST` when scaling a subrectangle of a texture
without blending adjacent texels. For axis-aligned affine quads, the two
triangles use the same pixel-centre grid, including for mirrored images.
This avoids selecting the preceding texel along whole rows or columns at
texel boundaries, even when stretching a few columns across a wide display.
With `GL_REPEAT`, a mirrored stretch of the last column stays in that
column instead of wrapping to column zero at the first pixel.
The adjustment requires texture coordinates in `[0, 1]` and a texture no
larger than 256 texels on either axis.

### Textures above 256 texels

The TMU holds a texture of at most 256 texels a side. A 2D texture whose level
0 is a power of two on both axes, with a side above 256 and none above 4096,
is drawn from tiles. The firmware stores no RasterIX image for it; it builds
a tile from the CPU renderer's copy of the texture when a draw first needs it.
A 2D texture above 256 texels of any other size (below, up to 4096 a side) is
drawn from tiles too where the state allows it.
A tile is an ordinary RasterIX texture holding the levels from one level of
the application's chain on. On an axis of at most 256 texels at that level it
holds the whole axis and samples it with the texture's wrap. On a longer axis
it holds a window of 256 texels that starts at a multiple of 128 (wrapping
round the end of a repeating axis), clamped at its edges, and at each later
level the same window, up to six levels further. The tile of the whole
texture at its first level of at most 256 texels a side holds every level from
there to the end of the chain.

Each triangle is drawn as descriptors of itself cut to rectangles, as for wide
repeats above. A rectangle is drawn from the tile that holds every texel the
TMU can read there. That covers the levels its texel step can select, and one
texel more on each side of the coordinates of its samples. The step is bounded
from the change of S, T and Q to the diagonal neighbour at the corners of the
triangle's part in the rectangle, with 5% and 1/32 texel to spare. Where no
tile holds a rectangle, it is halved across the side along which the coordinate
that did not fit (or, for the levels, Q) changes most. The tile coordinates are
the application's scaled by a power of two and shifted, so every sample reads
the same texels at the same levels as a TMU holding the whole texture would. A
rectangle of one sample always fits. The LOD register limits each tile to the
levels the rectangle reads, so a mipmapped tiled texture needs the LOD
capability. Without mipmaps the tile starts at the base level, which is the
level the TMU reads. A stretch of a clamped axis that lies wholly beyond one
edge reads only that edge, and its coordinates are moved to two units beyond
it, inside what the TMU interpolates. An axis that is already one texel at the
tile's first level (a texture far longer than it is wide, or a base level past
the end of its short axis) keeps its coordinate scaled down, so that the TMU
counts the step along it as it would in the whole texture. Where a pixel's
diagonal neighbour lies beyond the horizon of the triangle's plane, the TMU
divides by a Q of the wrong sign and its step measures nothing. Such pixels are
drawn in rectangles of one pixel, and one that no window tile holds at every
level of the draw is drawn from the tile of the whole texture.

The tiles stay cached. An upload of level 0 or a delete of the texture drops
them, and an upload of another level drops that level from them. A sub-image
rewrites the changed texels in the tiles that hold them, in a copy of
a tile that a recorded draw still samples (the tile it was recorded with stays
until that draw retires), so the next draw builds nothing again. A tile level
the sub-image covers whole is dropped instead and filled when next drawn.
Every op lists every page of its texture, so a tile of a texture without
mipmaps has pages for level 0 only. Each rectangle that changes tile starts an
op with its own texture state. A texture drawn 1:1, such as a HUD or GLBench
1.0's `tex.wide` bands, splits where its windows end. Without mipmaps, a texture
minified many times takes rectangles of a few pixels where its axes run at an
angle to the screen. A draw that needs more than 4096 rectangles before any of
it has gone to RasterIX goes to the CPU with the reason `draw rejected`.

A tiled texture draws on one unit alone (unit 0, or unit 1 with unit 0 off).
With both units enabled, or with the second pass of the secondary colour, its
draw stays on the CPU, with the reason `multitexture` or `gl13 texturing`. An
axis above 256 texels repeats or clamps; a mirrored repeat or clamp to border
there sends the draw to the CPU (`gl13 texturing`), and so does clamp to border
on an axis that is one texel at a level the draw can read. The other sampler
rules are those of a 2D texture, with the levels running to the end of the
application's chain.

A texture that is not a power of two, with a side above 256, keeps a reduced
image (each side rounded up to a power of two and averaged down to at most
256) and is drawn either from tiles or from that image. Tiles can draw it when
all of these hold:

- one texture unit draws it alone (unit 0, or unit 1 with unit 0 off, which
  the card draws on unit 0), and no secondary colour is added;
- the minification filter is `GL_NEAREST` or `GL_LINEAR` (no mipmaps) and is
  the same as the magnification filter;
- the wraps on S and T are `GL_REPEAT`, `GL_CLAMP` or `GL_CLAMP_TO_EDGE`.

Then a texel drawn one to a pixel with `GL_NEAREST` is the texel defined, at
every position including the last row and column, and `GL_LINEAR` never reads
past the image. Otherwise it is drawn as before: from the reduced image with
mipmap filters (a level of such a chain does not halve exactly, while the TMU
halves the coordinate), with both units or the secondary colour, and on the
CPU with mirrored repeat or clamp to border or with filters that differ.

Where the state also lets the reduced image draw it (it did before tiles),
each triangle takes one of the two. A triangle that maps the texture as the
one before it did takes the same one; otherwise it takes the reduced image when

- its most magnified point still steps at least 1.5 texels a pixel along S
  and along T, and at least as many as the reduced image is smaller than the
  level (640 / 256 = 2.5 texels for a 640x480 texture's S, 480 / 256 = 1.9
  for its T), so the reduced image loses nothing a pixel shows; or
- its texture coordinates on the whole target span more than 320 tile windows
  (40 MiB), or its perspective plane reaches the horizon there.

Otherwise it takes tiles. The rule looks at the triangle's texture plane over
the whole render target, computed from the vertices as given, and never at its
corners. The two triangles of a flat quad, and the triangles of a flat polygon
or mesh with one mapping drawn one after the other, therefore take the same
image and no seam runs between them. Both use the texture's filter and wraps.
A picture that shrinks past the threshold from one frame to the next goes from
point or bilinear samples of the level to samples of its average, which shows
on a very fine pattern (a one-texel checkerboard turns
from aliased to grey) and hardly on a photograph or a video frame. A 640x480
texture on a 640x480 target is drawn from tiles at 640x480 and at 320x240
(16 rectangles, 12 tiles), and from the reduced image at 64x48 or repeated 8 x 8
times. A draw that took tiles this way and needs more than 4096 rectangles
submits what it has and goes on; it does not go to the CPU.

A clamped axis of at most 256 texels is held whole in a tile of the next power
of two, its last row or column repeated to the end. Any other axis is cut into
windows of 256 texels at multiples of 128, the image continued past its ends
as the wrap continues it, with one window from -128 across the seam of a
repeat. A tile is 128 KiB at most. A 640x480 texture drawn whole takes up to
12 of them (1.5 MiB) clamped and 25 (3.1 MiB) repeating, a 1024x960 one up to
49 (6.1 MiB) clamped, beside the reduced image (172 KiB with its mipmaps, 86
pool pages). Allocating a tile does not grow the pool: it evicts the least
recently used images, never the reduced image of the texture it is for, or
waits for the card. The 320 windows are a limit on what a draw asks for, and
reserve no memory. A sub-image of the whole level (a video frame) writes no
tile: the tiles it replaces are dropped and filled when next drawn, and the
reduced image is reduced again only when a draw takes it.

### Base level, LOD limits and LOD bias

A base level, a max level, min and max LOD limits and a LOD bias run on
RasterIX when the image reports the LOD bit of the same TEXTURE register. An
image without it has the render-config registers 0 to 18 only. The firmware
never writes register 19 there, and a texture with any of these set, or a
unit with a nonzero bias, draws on the CPU. With the capability,
every TMU0 texture state the firmware sends is followed by a write of
register 19. The write is zero (enable clear) for a texture with default
sampler state, so the clamps and bias do not apply. Otherwise it sets
the level clamps and the bias. The register keeps its value between draws,
which is why each texture state rewrites it, the clear and untextured
states included. It goes through the same paths as the wraps: unit 0 alone,
the second pass of the two-pass lightmap path with unit 1's texture and unit
1's bias, and `GL_COMBINE` on unit 0.

The register holds absolute levels, where level 0 is the stored level 0.
Without mipmapping, the base level is both the minimum and the maximum level,
and the bias has no effect. With mipmapping the levels run from the base
level to the last level of the chain the CPU renderer samples: the smaller
of the max level and the end of the chain. When min LOD is not above max LOD,
each is rounded half up and limited to that chain, which gives the level the
CPU renderer clamps to. When min LOD is above max LOD the CPU renderer skips
the clamp, and so does the register. The bias is limited to the maximum the
library reports, like on the CPU, and sent as a mantissa m from 128 to 255
and a signed exponent e, with 2^bias equal to 2^e * m / 128.

RasterIX picks the level from the larger texel step between a pixel and its
diagonal neighbour and rounds at another point than the CPU renderer. The
CPU takes the nearest level of the footprint's log2, while
RasterIX takes the largest level k whose threshold 1.5 * 2^(k - 1) the step
reaches. The two agree except for steps near the rounding points. That is the
approximation the mipmapped draws without LOD controls already make, and
`GL_COMBINE` keeps its rule: a base level without mipmapping is exact and
runs on RasterIX, mipmapping on a texture larger than 1×1 stays on the CPU.
Anisotropy above 1 stays on the CPU. A unit 0 cube map does not.

A unit 0 cube map is drawn on RasterIX as six ordinary 2D textures, one per
face. The firmware uploads each face and its mip chain as its own residency
entry and samples it with clamp-to-edge on both axes, which is what the CPU
sampler forces inside a face. The cube's own wrap modes, including wrap R,
are not used.

A face takes its sampler state from the same routine as a 2D texture. A face
whose selected base level has another class or internal format than its level
0, or whose texture has anisotropy above 1, is marked as one RasterIX cannot
sample, as a 2D texture is, and a draw that can reach it stays on the CPU.

A triangle whose three vertex directions select the same face is sent with
that face's texture. The face is the CPU's: the first of X, Y, Z whose
absolute value is greatest, the positive face when that component is not
negative, and +X for a zero direction. The texture coordinates are
`S = 0.5*(sc+|ma|)`, `T = 0.5*(tc+|ma|)`, `Q = |ma|`, with sc, tc and ma
from GL 1.3 table 3.21. RasterIX divides S/Q and T/Q per pixel. On one face
those three quantities are linear in the direction, so the perspective-correct
division matches the CPU's per-fragment projection.

A triangle whose vertices select different faces is cut on the planes
`x=±y`, `x=±z` and `y=±z` through the origin in direction space. The
direction is a perspective-correct attribute, so it is linear in the
clip-space parameter along an edge. Each new vertex takes that parameter
from the signed plane distances and interpolates every attribute linearly in
clip space, the same way the frustum clipper interpolates. The cut therefore
lies where the CPU's per-fragment direction crosses the plane, also when w
differs between the vertices. Each piece is drawn as a single-face triangle.

Under `GL_FLAT` the provoking vertex's colour is applied to the three
vertices before the cut, so every piece carries it, as the CPU's flat colour
does. The S, T and Q of a cube triangle or point are scaled together by one
power of two so that the largest magnitude lands in [2, 4), up or down: the
ratios S/Q and T/Q do not change, and the converter that feeds the TMU holds
S, T and Q as S3.28, which would round a tiny triangle to zero and sample
every texel at (0, 0). A `GL_POINTS` point on a cube map is a constant
square and follows the same rule. A projective 2D triangle whose S, T and Q
are all below 0.125 is lifted the same way; one of ordinary size keeps its
values.

Every write to a texture that a recorded draw still samples takes the same
copy-on-write: a sub-image of any level, and a full upload of any level above
0 (level 0 already replaced the texture). This holds for a 2D texture and for
a face alike. The texture is copied before it is written, or the queue is
drained when no spare pages hold a copy, and that draw keeps the image it was
recorded with. For a deferred rectangle or a reduced image, that copy
happens when a draw needs the updated image.

A cube map follows the `GL_REPLACE` rule for RGB textures described under
RasterIX flat shading and REPLACE alpha: the CPU keeps the fragment alpha for
an RGB cube map and so does the environment of the face draw.

The draw stays on the CPU when unit 1 is also a cube or is enabled, when any
unit above 1 is enabled, when texgen is enabled on unit 0 (normal map and
reflection map included), when anisotropy is above 1, when a direction is
not finite or so small that no power of two brings S, T and Q into [2, 4) (a
magnitude of about 1e-38 or less), when a triangle mixes a zero direction with a non-zero one (Q
would be 0 at that vertex), when the faces are not all resident and complete,
when the separate specular colour is in use (its second pass walks the
triangles of the draw again, and a cube draw changes its texture between
them), or when the environment is one RasterIX does not already draw. The fallback
reason is `gl13 texturing`, except a draw that RasterIX accepts and then
refuses, which is reported as `draw rejected`, and a map with a face that has
no level 0 image, which is `texture without level 0`.

A cube draw is a run of ops, one per run of triangles on a face, and a draw
that has partly reached the hardware cannot be taken back. The firmware
therefore assembles a cube draw once without recording anything before it
records it. That pass makes the same checks as the real one: finite
directions, a direction that no face can project, and the polygon limits of
the cut. A draw that fails one goes to the CPU, with the reason
`draw rejected`, before any op is recorded. Every condition that decides
whether a 2D texture draws exactly (sampler support, border, filter and level
range, and with `GL_COMBINE` the rules for stored precision and alpha) is
checked for all six faces with the bound state, so a face that cannot be
drawn exactly, for example one whose alpha an update lost in RGB565 storage,
sends the draw to the CPU. If the backend
still refuses a draw it has begun, the abort removes every op the draw
recorded and releases their texture pins.

RasterIX picks the mip level from the step to the diagonal neighbour after
the S/Q, T/Q division. The CPU takes the derivatives of the projected
coordinates, and only when the neighbour pixel's direction still projects
onto the same face. The two agree except near the rounding points and near a
face boundary, which is the approximation plain mipmapping already makes.

The xsim replay of the `cube_faces` capture (six 8x8 faces, nearest filter,
latency 2) matches the CPU frame exactly on the six straight-on quads. The
perspective quad and the face-crossing triangle differ only in pixels within
0.003 texel of a texel edge: 134 of 307200 pixels (0.044%) are beyond one
RGB565 LSB. On a ZZ9000 in a Zorro III A4000 with a 68060, a probe with six
8x8 faces (nearest, `GL_REPLACE`), one straight-on quad per face and one
quad crossing from +X into +Z matched the CPU frame in all 256 sampled
pixels, with no `[RasterIX] fallback:` line. The GL 1.3 conformance run
passed 19 of 19. GLQuake's timedemo, which uses no cube maps, ran at 29.3 to
30.4 frames per second over six runs, inside the 29.1 to 30.5 that the module
without cube maps gave on the same day.

Trilinear filtering runs on RasterIX when the image also reports the TRILINEAR
bit (bit 3) of the TEXTURE register. `GL_LINEAR_MIPMAP_LINEAR` with
`GL_LINEAR` magnification and `GL_NEAREST_MIPMAP_LINEAR` with `GL_NEAREST`
magnification are card draws then. The TMU has one filter bit for every level
and for magnification, so a combination whose magnification filter differs
from its level filter, including the GL default of `GL_NEAREST_MIPMAP_LINEAR`
with `GL_LINEAR`, is drawn split by filter (see "Split filters"). Without the
bit every `*_MIPMAP_LINEAR` filter stays on the CPU.

A trilinear texture always writes register 19 with the enable bit and bit 30
set, for the levels from its base level to the last level of its chain, so
its chain must be complete. The TMU takes the log2 of the biased texel step
(the same step as above). The integer part is the level and the fraction, in
1/256, is the weight of the next level. It samples both levels with the level
filter and mixes them per channel as the CPU renderer does, rounded half up.
A level below the minimum level takes the minimum level, and a level at or
above the maximum level takes the maximum level, in both cases with one
sample, which is what the CPU renderer's clamped LOD gives. The register
holds integer levels, so a min or max LOD that is not an integer sends a
trilinear draw to the CPU, where the other filters round it. The default
limits of -1000 and 1000, and a min LOD above the max LOD, are fine. A bias is
sent as for the other filters, so the weight follows it within the 8-bit
mantissa of the bias field.

The weight comes from the seven bits of the step below its leading one, which
puts it within 3/256 of the weight of that step, and a step within 1/128 of a
power of two takes that one level. The step itself is the larger axis, and
in the capture replay it was 1.5 to 2% too long in a regular minority of the
columns of two quads, so the weight differs from the CPU renderer's by up to
about 8/256, and by more where its footprint is longer than that axis. A
fragment with two levels takes two texel fetches and two cycles in the texture
sampler. In the capture replay of six quads at fractional levels, the textured
span took about 2.5 times the cycles of the same quads with `*_MIPMAP_NEAREST`
(3.7 against 1.5 cycles per pixel): the second fetch doubles the texel reads
and the two levels compete for the texture cache. `GL_COMBINE` keeps its rule
above.

On a card (A4000 with a 68060, ZZ9000 C28 build, the CPU reference being the
same module with `MINIGL_BACKEND=cpu`), a probe with a 64x64 chain of one
solid colour per level, drawn as 16 quads at fractional levels (8
`GL_LINEAR_MIPMAP_LINEAR` with `GL_LINEAR`, 8 `GL_NEAREST_MIPMAP_LINEAR` with
`GL_NEAREST`), matched the CPU frame within one RGB565 step in all 256 sample
points (160 exact, 96 one step) with no fallback line. The luminance-alpha
probe stayed within one step of the CPU in all 256 samples, the combine probe
passed 9 of 9, the mip-edge probe found no pixel at another level, and the
conformance suite passed 19 of 19. GLQuake uses `GL_LINEAR_MIPMAP_NEAREST` and
so draws no trilinear fragment; it ran at 29.9, 29.8 and 30.1 fps, against
29.1 to 30.5 fps for the module without trilinear filtering on the same day.

A draw that sets the register needs level 0, which gives the stored texture
its size, and every level from the base level to the last level of the
chain. Levels outside that range may be undefined. A mipmapped texture with
default controls and no bias still needs every level of its chain, and with
a mirrored or border wrap that chain must also be complete: the CPU renderer
samples only the base image of an incomplete chain. A base level above
0 also needs the base image stored at the size the application defined (or
[drawn from tiles](#textures-above-256-texels), which hold it so), not
resampled to a power of two, so that the step the TMU measures in level 0
texels matches the CPU renderer's. An opaque RGB565 image must not have
dropped alpha from any level a draw can sample: the range the clamps allow
when there are LOD controls or a bias, otherwise every level of the chain, or
level 0 alone when the texture is not mipmapped. That includes level 0 after a sub-image
that wrote alpha into an image uploaded opaque. The rule is the same for a 2D
texture and for each face of a cube, and it does not ask whether the draw
observes alpha. A class with no alpha to read (`GL_RGB`, `GL_LUMINANCE`) never
loses any.
Every other case stays on the CPU. That
includes a base level above the max level, a base level with no image, a
texture with no level 0, and a base image of another class than level 0. The
fallback reason is `gl13 texturing` when the CPU renderer samples no image,
`texture without level 0` when level 0 is missing, and `texture filter` when
levels it would sample are missing.

The fallback reason for unsupported GL 1.3 operations is `gl13 texturing`
in the log and `[MGLP]` counters. It also names a mirrored or border wrap
the card cannot draw, and LOD controls it cannot draw. As with other fallback
reasons, the frame goes back to RasterIX after the CPU draw (see CPU draws in
a RasterIX frame). A secondary-colour
draw that stays on the CPU because of blending, the alpha test, the stencil
test or a second unit records `gl13 texturing` as well.

Two reasons concern the texture pool. `texture without level 0` means the
bound texture, or a face of a bound cube map, has no level 0 image in the
CPU store: the application never defined it, or defined only deeper levels,
for example a base level of 1 with only level 1 uploaded. The card sizes a
texture from level 0 and keeps no entry for one that lacks it, so these
draws stay on the CPU, which samples the levels that exist. A real program
rarely does this: a base level above 0 normally comes with a chain defined
from level 0, and the conformance run builds the case on purpose.
`residency exhausted` means the CPU store holds level 0 and the card does
not, because the pool had no room for it. The numbers are 13 and 8.

### Split filters

A texture whose magnification filter differs from the filter its
minification takes from a level (`GL_NEAREST` with `GL_LINEAR`, or
`GL_LINEAR_MIPMAP_NEAREST` with `GL_NEAREST`, for example) is drawn on
RasterIX in rectangles. In each rectangle the CPU renderer takes one of the
two filters at every pixel. Where it magnifies, the rectangle samples the base
level with the magnification filter and without register 19. Where it
minifies, the rectangle samples the texture with the minification filter
under the rules of any other draw, so the mip levels, the trilinear
capability and the LOD register work as described above.

The CPU renderer chooses per pixel from the squared texel step rho² at level
0. Its classic sampler takes the analytic gradient and magnifies when rho² is
at most 1, or 2 for a `GL_LINEAR` magnification over a `GL_NEAREST_MIPMAP_*`
minification (GL's crossover at a LOD of 0.5). It takes this footprint only
for a texture whose whole chain is there in level 0's format. Its extended
sampler takes the differences to the pixel on the right and the pixel below
and magnifies when 0.5 log2 rho² plus the LOD bias is at most that
crossover. A draw uses the extended sampler when it has any GL 1.3 state,
including a LOD bias, or a mirrored or border wrap. The backend bounds rho²
over each rectangle from the planes of S, T and Q, the same way, and keeps a
rectangle whole when the bound clears the limit by 1/4096. Otherwise it cuts
the rectangle where the side changes along its middle line, or, when both
ends of that line take one side, an eighth of the way in from the end nearer
the limit, where the bound is too loose to clear it. A single pixel,
and a rectangle whose bounds lie within 2^-20 of each other (an affine
triangle has the same rho² everywhere), takes the side of its rho², counting
up to 2^-20 above the limit as magnified. The CPU's float rounding decides
there, a texture drawn at exactly one texel a pixel is magnified on the CPU,
and a step that varies changes far more than that from one pixel to the next,
so such pixels are rare. The rectangles of one side are drawn before those
of the other, so a triangle adds at most two ops.

Where the pixel to the right or below has Q 0, the extended sampler takes no
gradient, so the LOD is the bias alone; the backend gives such a pixel the
same side. Once part of a split draw has been submitted it is not handed to
the CPU, which would draw that part a second time. A pixel where Q is 0, or whose
texture coordinates are not numbers, is then left out, and a triangle whose
planes are not numbers is drawn with the filter its op has. Before that,
these cases keep the whole draw on the CPU.

Split draws need the chain complete for both samplers and no LOD controls
(base or max level, min or max LOD), and are limited to unit 0, one pass and
2D textures. Points and lines with split filters, a second texture or pass, a
cube map, and a texture above 256 texels stay on the CPU with the reason
`texture filter` or the reason of the other state.

### Wire features drawn on the CPU

User clip planes cut the geometry in eye space before rasterisation, so a
clipped draw stays on RasterIX. A draw with the stencil test, a logic op, the
polygon stipple or a 3D texture stage enabled runs on the CPU rasterizer,
lines and points included, with the fallback reason `stencil`, `logic op`,
`polygon stipple` or `3D texture` (numbers 14 to 17). `MW_DRAW_IMAGE` always
draws on the CPU and counts as a CPU draw with reason `raster image` (18). As
with other reasons, the frame goes back to RasterIX after the CPU draw.

The wire stencil buffer has eight bits in one byte per pixel and is allocated,
cleared to zero, on the first draw, clear or read that needs it; it does not
use the RasterIX stencil of the app binding. The accumulation buffer stores
four floats per pixel and is allocated on the first `MW_ACCUM` or
accumulation clear. Both are freed with the context and when the drawable is
resized. Logic ops work on the 8-bit channels before the RGB565 store.

A linear filter on a 3D texture also interpolates between slices, and
`GL_GENERATE_MIPMAP` builds its chain with a 2x2x2 box filter. A
per-texture palette expands the texture's colour-index images; changing it,
the shared palette, or the shared palette enable expands the affected
textures again.

### MiniGL 31 texture borders, vertex blending and framebuffers

The module reports support for texture border colour, vertex blending and
matrix palettes, and framebuffer objects through `MW_FEATURES`. These
features use the same wire version as earlier libraries. A library that does
not use them can still draw to the window.

Each texture has a border colour, initially transparent black. The CPU
samplers use it for `GL_CLAMP_TO_BORDER` taps in 2D and 3D. They apply the
sampled texture's channel layout before filtering. For example, a luminance
border takes its luminance from red. RasterIX has a fixed border colour.
A draw that uses a 2D texture with a nonzero border colour and a border wrap
goes to the CPU with reason `texture border colour` (19). `GL_CLAMP` continues
to sample the edge texel.

Blended draws carry four weights and four palette indices per vertex. The
card transforms up to four weighted positions and normals into eye space,
using modelview matrices 0 through 3 or a palette of 32 matrices. It keeps
the object position for object-linear texture generation. Lighting, fog,
clipping and the other texture coordinate modes run after the blend.
Positional lighting uses the Cartesian eye position, even when the weights
produce a homogeneous coordinate other than one.

A framebuffer has one colour attachment: level zero of a 2D texture or an
RGBA8 or RGB8 renderbuffer. RGB8 requires the `MW_FEATURE_RGB_RENDERBUFFER`
wire flag. It has no alpha channel: colour reads and destination-alpha
blending see alpha as one, even before the first clear. An optional depth
renderbuffer has 16 or 24 bits. The target has no stencil or accumulation
storage. Without a depth attachment all fragments pass the depth test and
no depth is written. Cube faces, 3D texture slices and higher mip levels
cannot be attached.

Framebuffer operations render on the card's CPU. RasterIX writes RGB565
colour, which cannot preserve the colour precision of RGB8 and RGBA8 or the
alpha of RGBA8. Switching targets drains pending rendering. While a framebuffer
is bound, clears and draws, including raster images, write into its
attachments; pixel reads and texture copies read from it. Window swaps,
blits and captures still use the window buffers. A texture attachment keeps
its lower-left origin and applies its channel layout and any reduced
precision to each write. Blending reads those stored values. Logic operations
convert the source to the attachment's channel widths and work on the stored
integers, including for `glDrawPixels` and `glBitmap`. An RGB5 attachment, for
example, has 5 bits per colour channel and reads alpha as one. Rendered
content is visible to sampling after the next framebuffer bind or unbind.
A draw samples the framebuffer
texture on the CPU if RasterIX would lose precision from the attachment's
stored colours. The fallback reason is `framebuffer texture
precision` (20). Explicit mipmap generation uses the current level zero,
including any framebuffer rendering, and builds the smaller levels with a
2x2 box filter. For cube maps it builds each face's chain from that face's
level zero.

### CPU draws in a RasterIX frame

RasterIX draws into an RGB565 colour target and a Z16 depth target, and the
CPU rasterizer into RGBA8 and Z24 (or its own Z16) in the same buffers. A CPU
draw while RasterIX owns the target waits for RasterIX, then converts the
whole colour and depth target to the CPU's formats; the next draw RasterIX
takes converts them back. In `[MGLP]` the conversions are the `tgt` stage.
One such round trip moves the target through memory twice, which is cheaper
than drawing the rest of the frame on the CPU, so each CPU draw is followed
by RasterIX again. After eight round trips in one frame the frame stays on
the CPU until `MW_PRESENT`, which bounds the conversion cost of a frame that
keeps switching.

### App raster pixels

BOOT and `MINIGL.ZZM` built with the appended AAR GL slots expose
`RasterPos2i`, `Bitmap`, `DrawPixels` and `IsList`. The module checks the
resident's app-host 4.3 pixel flag before publishing the extended table.
With an older resident it returns the original table size. The 68k wire-v9
protocol is unchanged.

`glRasterPos2i` transforms `(x, y, 0, 1)` through the current modelview and
projection matrices and applies the viewport and depth range. The
homogeneous clip volume and enabled user clip planes can invalidate the
position. It captures the current RGBA colour for bitmap fragments.
`glBitmap` subtracts its origin from that position and advances it by the
given x and y moves, including for zero width or height. With an invalid
raster position neither pixel call draws, and `glBitmap` does not advance.

`glDrawPixels` accepts `GL_RGBA/GL_UNSIGNED_BYTE`,
`GL_LUMINANCE/GL_UNSIGNED_BYTE` (grey expanded to RGB with alpha one), and
`GL_DEPTH_COMPONENT/GL_UNSIGNED_SHORT`. Both pixel calls use the current
unpack alignment, row length and skips. `glBitmap` also uses
`GL_UNPACK_LSB_FIRST`; depth pixels use `GL_UNPACK_SWAP_BYTES`.
Display lists capture pixel rows using the unpack state at compilation.
Raster position and colour are taken from server state at replay.

Colour and bitmap fragments use the raster depth, alpha and depth tests,
blending, scissor and write masks. Textures do not affect them. They draw
to the selected colour target and use its existing encoding, including
RGB565 on RasterIX. A partial RGB write on an RGB565 target, enabled fog
or active stencil testing reports `GL_INVALID_OPERATION` for a nonempty
transfer. An empty, valid bitmap can still move the position.

Depth uploads require depth testing with `GL_ALWAYS`, depth writes on,
all colour writes masked off (or `GL_NONE`), and stencil, alpha, blend and
fog disabled. They obey drawable clipping and scissor. The renderer retires
queued draws before writing the active depth attachment, preserving each
input sample at Z16 precision. The attachment keeps its own format when
the colour target rotates. An upload changes neither colour nor stencil
and does not use a primitive draw. Unsupported state reports
`GL_INVALID_OPERATION` before the transfer writes anything.

### App stencil

The `zorro3` (E7M) and `zorro3-aga` (C28) release builds include RasterIX EF
with the STN1 stencil capability. Zorro II and A500 release builds include
neither RasterIX nor stencil. To use stencil, install the matching
`ZZ9K/MINIGL.ZZM` with the stencil-capable BOOT image and request
`AAR_ZZ9000_GL_BIND_STENCIL4` at bind.

The module returns `AAR_E_NOSYS` if the renderer cannot provide stencil,
`AAR_E_NOMEM` if it cannot allocate the attachment,
and `AAR_E_INVAL` for a display size that a wire context would refuse (see
[context creation](minigl-v29-zz9000-transport.md#61-context-creation-bridge_create)):
0 or more than 2047 pixels wide or high, (width+4) x (height+4) above
2097152, or more than 1048575 pixels without a 2 KiB-aligned band split.
The AAR bind wrapper returns NULL on failure. Bindings without
the flag report zero for `GL_STENCIL_BITS` and leave the four stencil
function slots NULL. The 68k wire-v9 stencil is a separate CPU buffer,
described under [Wire features drawn on the CPU](#wire-features-drawn-on-the-cpu).

The attachment starts at zero and has four stencil bits in one byte per
pixel. It stays with the context when its colour targets rotate, including
direct mailbox presentation. Changing render dimensions while bound fails
with `GL_INVALID_OPERATION` and leaves the current targets intact. Unbind
and bind again to use a different size. If the renderer cannot retire work
at teardown, the module quarantines the affected allocation owners.

`GL_STENCIL_TEST` starts disabled. `glStencilFunc` clamps the reference
to 0 through 15, and the test uses the low four bits of its comparison
mask. `glStencilOp` accepts the GL 1.1 operations `KEEP`, `ZERO`, `REPLACE`,
`INCR`, `DECR` and `INVERT`. `glStencilMask` applies its low four bits to
both fragment updates and `glClear(GL_STENCIL_BUFFER_BIT)`. Clear uses the
bottom four bits of `glClearStencil`, obeys the scissor box, and works with
the stencil test disabled. The binding exposes stencil state queries;
stencil pixel readback is not supported.

Primitive draws in this binding use RasterIX, even with the stencil test
disabled. A primitive draw that would require the software renderer, or a
submission after the renderer fails, reports `GL_INVALID_OPERATION`.
RasterIX RGB565 cannot write individual RGB channels. A primitive draw or
clear that requests a partial RGB write reports `GL_INVALID_OPERATION`.
A stencil-only clear works regardless of the RGB write mask. Native pixel
transfers can access the colour and depth targets only with the stencil
test disabled and leave the stencil attachment unchanged.

The [app runtime's extension table](app-runtime.md#app-interface) describes
firmware and module build-id reporting.

## Worker, unload and reset

MiniGL polling runs on core 1. Core 0 routes the doorbell through the host;
it does not parse packets. The host prevents reentrant polling and skips the
worker while its `in_api` argument is set. When an app GL call is parked
waiting for RasterIX, the module can feed and retire its work, but defers
wire-command dispatch until that call returns.

The loader's use-reference count is separate from the registered worker.
At the final core-1 release, a v3 module can unload immediately: unregister
its services, run fini, detach the MiniGL registration, reclaim module
resources, poison the slot and release dependencies. Unload is deferred when
the module's own worker poll is still active. Core 0 only marks a zero-ref
v3 module idle; its periodic loader poll does not enter module fini or poison
core-1 code. The v2 idle timer in [modules.md](modules.md#lifecycle-references-and-faults)
does not describe this v3 release path.

Amiga reset first posts app reset and cancels new MiniGL acquisitions.
Firmware requests the module reset on core 1 and checks its acknowledgement
with a bounded deadline. The module reports the last wire activity, stops
the rendering engines, releases its app and transport owners, and resets
the wire service. It reports `FAILED` if the engines cannot be stopped.
A [deferred present](minigl-v29-zz9000-transport.md#deferred-present) that is
still pending at a reset or an unload is dropped without writing card memory,
and the module refuses an ordinary unload while one is pending.

A failed or late reset takes the cold-restart recovery path before module
code or owners can be reclaimed beside a running worker. The firmware also
checks the published RasterIX fence before returning card-pool memory;
unresolved GPU-visible allocations can be quarantined. A core-1 restart
forgets loaded or partially loaded core-1 modules without entering their
code; a later acquire reloads them from SD.

## Build and distribution

`BlitterStudio/amiberry-minigl-library` builds the module from a pinned
firmware checkout and its own front end. The firmware's `modules/minigl/module.mk`
lists the public backend and entry sources, the ten front-end inputs, slot
parameters, header requirements and Cortex-A9 hard-float build flags.
`modules/libzzm_rt` supplies the allocation and syscall bridge.

The module build excludes the Amiga library shell, external transports and
quadric implementation. ARM builds exclude the quadric header dependency.
Per-file licences and the SDK linking rules are described in
[LICENSING.md](../LICENSING.md); a binary kit must include the matching source
bundle and compatibility manifest.

`MINIGL.ZZM` and `minigl.library` are available separately from the ZZ9000 stack.
The firmware and drivers releases on GitHub and Aminet do not include either
component. Firmware works without the module; GL bind or transport acquire
reports MiniGL unavailable.

