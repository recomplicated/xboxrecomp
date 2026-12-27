# One render back-end interface

Status: being built on branch `one-backend`, 2026-12-14. Stages A to F done
and checked (see [As built](#as-built)); G not started. The nine games booted
on stages A to E (35 s each, and one recorded route each); none has run
with F.

The pushbuffer executor (`src/kernel/nv2a_pb_exec.c`) decodes what a title
asks the GPU to do. Something then has to draw it and show it. Today that
"something" is spread over three registrations, a built-in CPU rasteriser
the executor falls back to draw by draw, and three ways to put a picture in
the window. This page says what is there, what was measured, and the one
interface that replaces it, in stages that each stand alone.

The fork no longer shapes this code to be sent upstream as it is. Upstream
issue #306 asked how the back-end contract should grow; our two questions
there (a second table or a growing batch; who presents) are unanswered.
This design answers them for the fork. What upstream decides later can
still be met by an adapter.

## What is there today

**Drawing: three registrations.**

| Registration | Header | What it carries | Who uses it |
|---|---|---|---|
| `Nv2aBackend` | `nv2a_backend.h` | Triangles the executor has already transformed and clipped, stage 0, one colour; `clear`, `draw`, `flip`; with `present_sync` | Tests only (`tests/nv2a_ffp_backend`). The Vulkan renderer registers an empty one to get `present_sync`. |
| `Nv2aBatchBackend` v5 | `nv2a_backend_batch.h` | The batch as the title sent it; `draw`, `clear`, reports, `idle`, `memory_freed`, `blit`, `poll` | The Vulkan renderer, `nv2a-replay`, tests |
| `nv2a_backend_set_present` | `nv2a_backend.h` | The flip, for a back end that shows the picture itself | The Vulkan renderer |

**Drawing: the fall-through.** `raster_batch_drawn()` offers each batch to
the batch table. If that returns 0 the batch goes to `Nv2aBackend.draw` if
one is registered, and otherwise to the executor's own CPU rasteriser, which
draws into guest memory. A back end that refuses one batch therefore has to
treat all of guest memory as newer than its own surfaces (the Vulkan
renderer's `refused()`).

**Reach-arounds.** The renderer includes or declares, outside the two
back-end headers: guest memory (`xbox_GetMemoryOffset`, `xbox_GuestMapped`
by `extern`, `guest_guard.h`), a register pointer (`xbox_Nv2aRegPtr`), the
swizzle helpers in `src/d3d`, capture, the performance counters, host time,
eight window functions and `xbox_DisplayIsWide`, and for its menu the
input, audio and rumble services. It is started by
`nv2a_vk_init_from_env()`, called from `xbox_memory_layout.c` under an
`#ifdef`.

**Showing: three ways.**

| Path | Switch | When |
|---|---|---|
| GDI, from guest memory, on a 16 ms timer (`host_window.c`) | `RECOMP_FB_WINDOW` alone | No back end shows the picture itself |
| D3D11 swap chain, from guest memory (`gpu_present.c`) | `RECOMP_D3D_PRESENT=1` | As above; skipped once a back end has the window |
| The Vulkan renderer's swap chain on the same window (`nv2a_vk_present.c`) | `RECOMP_NV2A_VK=1` | Every game we build |

At each flip the executor told the window where the frame buffer is
(`xbox_FramebufferWindowSet`, `SetAA`, `FrameStats`), whoever showed it.

## What was measured

- **The fall-through is not taken.** With the Vulkan renderer, across the 60
  regression captures (five titles) and one recorded route in each of five
  more titles, no draw and no clear went to the CPU rasteriser: its
  triangle and pixel counts stayed 0 over 16.5 million draws.
- **One guest-memory path is taken.** One title samples a texture in a
  format the card cannot make (colour code 0x0C) that overlaps a drawn
  surface; the renderer copies the surface back and decodes from guest
  memory. Logged once per reason, so how often is not known. This is the
  guest-memory contract below, not the draw fall-through.
- **Built-in rasteriser work on the Vulkan path cost time.** Its depth and
  stencil clears were 27% of the GPU thread in one profiled race (fixed
  since by clearing them when next read, 40baf4d0). Anything else the
  executor does only for its own rasteriser is the same kind of cost.
- **`RECOMP_D3D_PRESENT`** is set by nothing and cannot be reached while
  the Vulkan renderer has the window.

Not measured: titles outside these ten, and levels the routes do not visit.

## The design

### 1. One table

One structure, at the level of the batch as the title sent it. It replaces
`Nv2aBackend`, `Nv2aBatchBackend` and `nv2a_backend_set_present`.

```c
typedef struct Nv2aBackend {
    uint32_t version;           /* NV2A_BACKEND_VERSION */
    uint32_t size;              /* sizeof, as the back end was built */
    uint32_t caps;              /* NV2A_BACKEND_CAP_* */

    void (*draw)(const Nv2aRawBatch *b);
    void (*clear)(const Nv2aTarget *t, const Nv2aRenderState *rs,
                  const Nv2aRawClear *c);
    void (*blit)(const Nv2aBlit *b);

    /* The frame is done; a back end with a window of its own shows it. */
    void (*flip)(const Nv2aPresent *p);

    /* Guest memory must hold what was drawn in [va, va + bytes) before this
     * returns: something outside the back end is about to read it. */
    void (*sync)(uint32_t va, uint64_t bytes);
    void (*memory_freed)(uint32_t va, uint32_t bytes);

    void (*report_clear)(void);
    int  (*report)(const Nv2aReport *r);
    void (*idle)(void);
    void (*poll)(void);
    void (*shutdown)(void);
} Nv2aBackend;

int nv2a_backend_register(const Nv2aBackend *backend);
```

- **Exactly one back end is registered at a time.** Registering replaces
  the one before; NULL puts the software back end back.
- **`draw` and `clear` return nothing.** There is no fall-through. A back
  end that cannot draw a batch on the card draws it its own way or drops
  it, counts it, and says so once per reason. This is the one behaviour
  change: today a refused batch is drawn by the CPU rasteriser. The
  measurements say it does not happen; the count and the log line are how
  we find out if it ever does.
- **`flip` is `set_present` and `Nv2aBackend.flip` in one.** It returns
  nothing (since the window rule in section 5): who draws the window is
  settled when the back end starts, and a reader of the pixels asks with
  `sync`.
- **`sync` is `present_sync` with a range.** A frame dump asks with it for
  the surface it is about to read.
- **Threads and lifetimes** are written at each callback in the header, as
  they are in `nv2a_backend_batch.h` today. `memory_freed` stays the one
  callback that may arrive on any thread.
- **`version` and `size`** let a table built against an older header be
  refused, or read as far as it goes.

### 2. The CPU rasteriser is a back end

The executor's own drawing becomes the software back end: an `Nv2aBackend`
like any other, registered when nothing else is. The executor then only
decodes and hands over.

- It stays in the toolkit. The tests use it as the reference the Vulkan
  renderer is compared with, `nv2a-replay --mode draw` uses it, and it is
  what runs where there is no Vulkan device.
- Two steps, so the first is small:
  1. **One dispatch.** `raster_batch_drawn()`, the clear, the blit and the
     flip call the registered table and nothing else. The software back
     end's functions are the code that is in `nv2a_pb_exec.c` today, still
     in that file, still reading the executor's state.
  2. **Its own file.** The rasteriser moves to `nv2a_soft.c` and reads only
     the batch it is handed and the services below. This is the large
     step and can wait; nothing else depends on it. (Done 2026-12-26 but for
     the reading: it still draws from the executor's state, through
     `nv2a_exec_private.h`. See "The software back end's own file".)
- Whatever the executor does only for the rasteriser (depth buffers, its
  texture cache, its counters) moves behind the software back end's
  callbacks, so it costs nothing when another back end draws.

### 3. Services, one header

What a back end may ask of the toolkit, in `nv2a_backend_services.h`. No
`extern` declarations and no other toolkit headers in a back end.

| Service | Today |
|---|---|
| Guest memory: base, "is this range mapped", the page guard | `xbox_GetMemoryOffset`, `extern xbox_GuestMapped`, `guest_guard.h` |
| CPU transform of a batch's vertices, positions before transform | `nv2a_batch_transform`, `nv2a_batch_positions` |
| Swizzle | `src/d3d/d3d8_swizzle.h` |
| Writing a visibility report | `nv2a_batch_report` |
| A register's current value | `xbox_Nv2aRegPtr` |
| Capture, performance counters, host time | `nv2a_capture.h`, `nv2a_perf.h`, `platform/host_time.h` |

The window, input, audio and rumble services the renderer's menu and
presenter use are host services, not back-end services: section 5.

### 4. The guest-memory contract, written down

One rule in the header: **guest memory holds what was drawn in a range
before anything outside the back end reads it.** The pieces that exist
today are the ways to meet it, and stay:

- the copy-back modes (`always`, `touch`, `never`) say when the back end
  writes without being asked;
- `sync` is the ask;
- the page guard is how `touch` hears of a read;
- `memory_freed` tells the back end that guest memory changed under it;
  `blit` asks it for a 2D copy, which it does on the card or in guest
  memory (the Vulkan back end: on the card between whole surfaces of rows).

No behaviour changes here. `RECOMP_NV2A_VK_COPYBACK` stays as it is.

### 5. Showing the picture

- **`RECOMP_D3D_PRESENT` and `gpu_present.c` go.** Nothing reaches them.
- **The executor stops driving the window.** It tells the host about the
  picture through one call with no platform types, and the host decides
  (decided 2026-12-14, the user; it replaces the first plan, where the
  software back end's `flip` handed the window its frame):

      typedef struct {
          uint32_t va, pitch;   /* the finished frame in guest memory; va 0: none */
          uint32_t aa_sy;       /* 1 or 2; 0 keeps the last */
          uint32_t format;      /* the surface's colour format; 0 keeps the last */
          uint32_t draws;       /* in this frame, for the title bar */
      } HostFrame;
      void xbox_HostFrameDone(const HostFrame *f);     /* once per flip */
      void xbox_HostFrameDrawing(const HostFrame *f);  /* a surface drawn into */

  The flip calls `xbox_HostFrameDone` once, right after the back end's
  `flip()`. The host's window shows the frame from guest memory unless a
  back end owns the window; then the host only notes where it is. No back
  end calls the window for this, and the software back end has no window
  code: its `flip` is absent, so its frames are the host window's.
- **Playing on Vulkan, only Vulkan shows pictures** (the user, 2026-12-14).
  The Vulkan presenter claims the window when it starts, at the back end's
  init and before any frame (`xbox_FramebufferWindowSetExternal(3)`); from
  then the host's window takes no frame at a flip and draws nothing of
  guest memory, in every copy-back mode. Until the swap chain is ready the
  window shows nothing; one that cannot be made stops the process ("cannot
  show the pictures"). Tools have no window: they ask for the pixels with
  `sync` (`nv2a-replay`: `nv2a_vk_store()` before it reads the picture).
  `xbox_HostFrameDrawing` keeps the window's start where it was in time:
  at a clear (the executor passes the surface only before the first flip,
  so a clear-only intro is shown as it is written) and at `AvSetDisplayMode`.
  They replace `xbox_FramebufferWindowSet`, `SetAA`, `FrameStats`,
  `Present`, `Start` and the executor's `nv2a_pb_exec_shown_format()`,
  which the window read for 16-bit pixels.
- **Left for a later step on purpose:** the Vulkan presenter still borrows
  the window's handle for its swap chain.
- **The Vulkan presenter keeps the hand-off it has**: the host owns the
  window, input, the movie overlay and fullscreen; the presenter takes the
  handle and presents into it. The eight window functions it uses are
  named as the host's present service in `host_window.h`.
- **Later, not in this work:** the software back end's frame shown through
  the same Vulkan presenter, which would let the GDI painting go.

### 6. Switches

| Switch | Fate |
|---|---|
| `RECOMP_D3D_PRESENT` | Removed (stage A) |
| `RECOMP_NV2A_VK` | Stays: `1` Vulkan, `0` software, and a title that draws must have one of them (see [As built](#as-built)). |
| `RECOMP_PB_EXEC`, `RECOMP_FB_WINDOW` | Unchanged |
| `RECOMP_NV2A_VK_COPYBACK` and the renderer's settings | Unchanged |

A removed switch leaves the docs entirely, with no struck-through row.

## Stages

Each stage is its own commits on a branch from `integration^`, and each
leaves every test passing and every picture the same.

| Stage | What | Size |
|---|---|---|
| A | Remove `RECOMP_D3D_PRESENT` and `gpu_present.c` | Small |
| B | The services header; no `extern` and no stray includes in `src/nv2a_vk` | Small, no behaviour change |
| C | One dispatch: the new `Nv2aBackend`; the software back end as a table in `nv2a_pb_exec.c`; the Vulkan renderer and `nv2a-replay` on the one table; `flip` and `sync` in it | Medium |
| D | The old transformed-triangles path out: `Nv2aBatch`, `Nv2aVertex`, `Nv2aSurface`, `nv2a_backend_register_with_present_sync`, `nv2a_backend_set_present`, `nv2a_backend_register_batches`. `tests/nv2a_ffp_backend` rewritten on the one table: what it checks about the transform becomes checks of `nv2a_batch_transform`; what it checks about ordering and exactly-once delivery stays, against a fake back end | Medium, mostly tests |
| E | No fall-through: Vulkan's `refused()` drops, counts and logs; the count is in the statistics line and in `nv2a-replay`'s output | Small, the behaviour change |
| F | The executor stops driving the window (section 5) | Small |
| G | The rasteriser in its own file (section 2, step 2) | Large, optional |

Stages A, B and F do not depend on the others. C comes before D and E.

## How each stage is checked

- `tools/fork/test-all.py`: every test project and pytest.
- The regression captures: 60 of 60 the same, with a replay built from the
  branch.
- `nv2a-replay --mode draw` on a few captures: the software back end still
  draws the same picture as before the stage.
- Once, after stage E and before anything is merged: one recorded route in
  each of the ten titles, with `RECOMP_NV2A_VK_STATS=1`, reading the new
  refused-draw count. It must be 0 everywhere, or the stage is not done.
- The lab title's result lines, unchanged.

## As built

Branch `one-backend`, from `integration^` 417fc91b. Each stage's checks:
`tools/fork/test-all.py` at its last commit, the 60 regression captures on
Vulkan with a replay built from it (`run-suite.ps1 -Replay`, against the
references, never retaken), and all 60 captures drawn by the software back
end (`nv2a-replay --mode draw --expect`) against pictures taken at stage A,
whose replay builds from the same sources as 417fc91b's. The software
pictures are taken with `RECOMP_RASTER_THREADS=1`: with its threads the CPU
rasteriser varies a few pixels from run to run on five night-vision
captures (9 to 21 pixels, the same exe four times, four pictures), which
is older than this work. Every stage A to F passed all three: test-all
92 projects, 0 failures (B's `nv2a_vk` once its include path was fixed in
the commit); 60 of 60 captures the same; 60 of 60 software pictures the
same.

**A.** `gpu_present.c`, `gpu_present.h` and `RECOMP_D3D_PRESENT` are gone;
the window paints with GDI alone and sleeps 16 ms a pass, as it did whenever
D3D11 was not up. `xbox_video` no longer links `d3d11`, `dxgi`, `dxguid`
or `d3dcompiler`: only `gpu_present.c` used them.

**B.** `src/kernel/nv2a_backend_services.h`. Beside what section 3 lists it
has `nv2a_guest_writable()`, the executor's own rule for where a surface
may be written (mapped, not the image, not a stack), which the renderer
had a copy of, and the window's bounds as `GUEST_WINDOW_BASE` and
`GUEST_WINDOW_SIZE` in `guest_guard.h` (checked against `XBOX_CONTIG_*`
where `kernel.h` is at hand). `nv2a_vk.c`, `nv2a_vk_tex.c`, `nv2a_vk_tex.h`
and `nv2a_vk_vtx.h` include it and no other toolkit header. Not done, as
section 3 leaves them to the host: the presenter (`nv2a_vk_present.c`,
`nv2a_vk_settings.c`) still includes `kernel.h` for `xbox_DisplayIsWide`
and `xbox_SetVideoWidescreen`, the display palette's
`nv2a_mmio_hook.h` and the exit hook; the menu's `.cpp` files still
declare the input, audio and rumble calls themselves, with the stand-ins
the replay tool links. The window functions are marked in
`host_window.h` as the host's present service.

**C.** `nv2a_backend.h` is the one table, version 6 (the batch back end's
ended at 5), with `size` and `caps` (`NV2A_BACKEND_CAP_SMALL_BATCHES`).
The executor copies a registered table, so a caller may build it on the
stack; it calls `shutdown` of the one it replaces. The software back end is
`s_soft` in `nv2a_pb_exec.c`: `soft_draw`, `soft_clear` and `soft_blit` are
the code that was there, still reading the executor's state. The executor
does a cleared or drawn surface's bookkeeping (the shown surface, the clear
count) for any other table the way the software back end does it for
itself (for clears, one function for every back end since the tidy-up after
F). The flip calls `flip`; a frame dump calls `sync(va, bytes)`
with the dumped range, where the Vulkan renderer used to
store all of guest memory. Until D the old registrations went through a
compatibility table in the executor; until E a Vulkan refusal called the
software back end from inside the renderer.

**D.** The old registrations and the transformed-triangles path are gone
(`nv2a_backend_batch.h` with it). `tests/nv2a_ffp_backend` runs on a fake
table whose `draw` reads its vertices from `nv2a_batch_transform()`; the
commit lists what each test checks now and the three checks that went with
their interfaces (the strip-winding run, refusals reaching the triangle
back end, `present_sync` ordering). The dispatch now keeps the small-batch
cap for `DRAW_ARRAYS` and `DRAW_ELEMENTS` as well, as the header always
said; it held only for inline and immediate batches.

**E.** The Vulkan renderer's `refused()` only counts: no store of every
surface, no opened guards, no software draw. `bind_target()` already said
the target's format once. The count is a line of its own in
`RECOMP_NV2A_VK_STATS`'s report ("refused draws and clears since the
start") and in `nv2a-replay --mode vulkan`'s statistics, where it is 0 on
all 60 captures. `nv2a_backend_software()`
and the CPU-batch copy-back cause went with it. The executor's own depth
and stencil buffers (`zbuf_clear`, `stencil_clear`) still noted clears
whatever back end drew; the tidy-up after F moved them into the software
clear.

**F.** Built as section 5 now says (the user's decision of 2026-12-14:
`flip` returning 0 keeps meaning "the host shows guest memory", told to the
host through one call). `HostFrame`, `xbox_HostFrameDone` and
`xbox_HostFrameDrawing` are in `src/video/host_window.h`; both windows
(`host_window.c`, and `host_window_sdl.c` for POSIX) implement them, and the
old setters, `Present`, `Start` and `nv2a_pb_exec_shown_format()` are gone
from the header and the executor (internal to each window now). Who calls:
the executor's flip (`xbox_HostFrameDone`, once per flip, `va` 0 when the
title has no surface yet), its clear (`xbox_HostFrameDrawing`, with the
surface only before the first flip) and `AvSetDisplayMode` in
`kernel_bridge.c` (`xbox_HostFrameDrawing`, format and AA 0: not known
there). `nv2a-replay` takes the shown surface from the same two calls. The
tests that stood in for the window take the two calls instead
(`NV2A_STUBS_OWN_HOST_FRAME` replaces `_OWN_START` and `_OWN_PRESENT`); new
checks: the dump-sync test sees a frame its back end showed reach the
host as `shown` and not be copied (gone with `shown`, below), and the
`host_window` test shows an
X1R5G5B5 picture from the format the call carries. Not done: the SDL window
was syntax-checked with gcc only (no SDL on this machine), not built or run;
no game has run with stage F.

**After F, a tidy-up** (four commits, no interface change):
`clear_done()` does a clear's bookkeeping (the count, the log lines, the
drawn surface, the host told) after whichever back end cleared, and
`soft_clear()` only writes pixels; every clear is counted now, depth-only
ones too. The CPU depth and stencil clears are the software clear's.
`nv2a_pb_exec_on_flip()` is gone: its one user, `nv2a-replay`, counts flips
in `xbox_HostFrameDone`. The flip's hand-over to the back end and the host
is `flip_hand_over()`, the flip dump `flip_dump()`. Checked as a stage: the
three checks passed on the last of the four commits only.

**The Vulkan renderer's CPU fallback** (after the tidy-up, five commits): it
transformed on the CPU, through `nv2a_batch_transform` and
`nv2a_batch_positions`, the batches the card could not. Counted first, by
reason, it took none on the 60 regression captures; such a batch is now
dropped and counted (`Nv2aVkStats.dropped_by`), and the CPU path of a
Vulkan draw, `nv2a_vk_cpu_vertices()` and `batch.vert`'s fixed-function
placing are gone. The two services stay: the back-end tests' fixture and
`nv2a-replay --mode transform` use them, and the Vulkan renderer no longer
does. `nv2a_backend_decode_texture`, a service nothing called, is gone too.

**Only Vulkan shows pictures on Vulkan** (two steps). Until then, with
copy-back always and the swap chain not yet made (the first few hundred ms),
the Vulkan flip said "not shown" and the host's window drew that frame from
guest memory; and before the presenter's first picture the window drew the
title's memory with GDI in every mode. First, the presenter claims the
window when it starts, not at its first picture, and the host takes no
frame while a renderer owns the window. Then the flip's answer went:
`Nv2aBackend.flip` returns nothing (`NV2A_BACKEND_VERSION` 7) and
`HostFrame` has no `shown`; the host's own rule decides, by who owns the
window. Nothing that reads a Vulkan frame relied on the answer:
`nv2a-replay` stores before it reads the picture, and the Vulkan tests read
with copy-back always or after `nv2a_vk_store()`. Tests: the Vulkan back end
owns the window from init through a flip with copy-back always and no swap
chain, and hands the host nothing to draw; the `host_window` test takes no
frame while a renderer owns the window. The software back end's frames are
the host window's, as before.

**Only our two back ends.** What the table carried for a back end built
elsewhere is gone: `version`, `size`, `caps`, `shutdown`, the NULL
callbacks and the copied slots. The table is its ten functions, all filled
in (the software back end's `flip`, `sync`, `memory_freed`, `report_clear`,
`idle` and `poll` do nothing, its `report` leaves the answer to the
executor), and is kept by address. `nv2a_backend_register()` cannot fail,
and no longer takes NULL: `nv2a_backend_software()` names the software back
end. Every batch is handed over, points and lines too; the software one
draws neither. Registration itself stays, for the tests' own tables,
`nv2a-replay --mode transform` and the software/Vulkan comparison.

**Vulkan asked for is Vulkan or nothing.** With `RECOMP_NV2A_VK` set and no
Vulkan to be had (no driver, no device that will do, no window output, a
build without the renderer) the process ends at start with one line that
says why; it used to go on with the software back end. `RECOMP_NV2A_VK=0`
asks for that one. With `RECOMP_PB_EXEC` set and `RECOMP_NV2A_VK` not, the
process ends too: there is no default. `nv2a_vk_init()`, which the tests and `nv2a-replay` call,
still returns 0 and changes nothing.

**The software back end's own file (2026-12-26).** `nv2a_soft.c` holds all of
it, and nothing else names it but whoever registers it: the memory layout for
`RECOMP_NV2A_VK=0`, `nv2a-replay --mode draw` and the tests. The CPU transform,
which `nv2a_batch_transform()` offers any back end, is `nv2a_transform.c`. No
back end is registered at the start: `nv2a_backend_none()` draws nothing and
says so once. The table has one more field, `reads_executor`, for the two
things the executor does differently for a back end that draws from its state.
The file may be deleted: `nv2a_exec.cmake` builds it only if it is there, and
everything else then builds and runs on Vulkan alone. `RECOMP_NV2A_VK=0` ends
the process with a message, `nv2a-replay` starts on Vulkan, and the tests of
what the CPU draws are left out.

## Not in this work

- Making Vulkan the default drawing path, or removing `RECOMP_NV2A_VK`.
- Showing the software back end's frames through the Vulkan presenter.
- Anything sent upstream. An adapter from this table to whatever #306
  settles on can be written when it settles.
- Performance work on the per-draw hand-off (state by reference with
  revisions instead of a filled batch): it fits this interface and is a
  separate change with its own measurements.
