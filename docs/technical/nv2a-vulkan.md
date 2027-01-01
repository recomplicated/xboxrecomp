# A Vulkan Rasteriser for the Pushbuffer Executor

> Part of the [Documentation Index](../INDEX.md)

> **Status: draws.** One title's menus and races draw on Vulkan, vertex
> programs and renders to texture included. Pictures go to the window with
> Vulkan. What is drawn stays on the card, or is copied back to guest memory at
> each flip or when the title looks. Step 4's
> [design](nv2a-vulkan-sync.md) is agreed and the rest follows it.

The [pushbuffer executor](pushbuffer-executor.md) decodes what a title asks
the NV2A to do and draws it on the CPU, into guest memory. This page plans a
rasteriser on Vulkan, fed by the same executor, that can carry a 3D title at
full speed. The CPU rasteriser stays, for comparison and for hosts without
Vulkan.

## Why at the pushbuffer, not at the D3D calls

A renderer can also hook the title's Direct3D entry points and draw each call
itself. That breaks down when a title writes NV2A commands of its own,
replays recorded pushbuffers (`RunPushBuffer`), or links a Direct3D whose
small functions are inlined (D3D8LTCG): the hooking renderer then has to
decode pushbuffer commands as well, and is two renderers in one. The executor
sees every command whichever way it was produced.

## Upstream

Upstream's direction is in issue #306: `Nv2aBackend` stays the contract and
grows in small PRs with synthetic tests, full renderers stay downstream for
now, and presentation is a host service (a back end produces and reads back
surfaces and does not own the window). So:

- The renderer is developed downstream, under MIT, game-neutral, in a form
  that could go upstream. It lives in a folder of its own on the toolkit
  fork.
- The contract extensions, renderer-neutral helpers and tests it needs are
  proposed upstream one at a time.
- PR #346 (a D3D11 renderer for the executor) covers much the same ground.
  This design is independent of it: its code is not read until this one
  draws, then the results are compared.

## Licensing

The practice is the toolkit's (see [NOTICE](../../NOTICE)):

- The code is this project's own, under MIT.
- A hardware rule taken from xemu is cited in a comment where it is applied
  and listed in NOTICE under "Derived algorithms". No xemu code is copied
  into MIT files.
- Nothing is taken from GPL-licensed renderers.
- The Vulkan loader is opened at run time; building needs the Vulkan headers
  (Apache-2.0 or MIT).

The combiner shader is written from the public OpenGL combiner specifications
(`NV_register_combiners`, `NV_register_combiners2`) and the NV2A's register
words, not ported from `nv2a_combiner.c`, which serves to compare output.
Where those specifications do not settle an NV2A rule, the source used is
cited like any other.

NOTICE lists `d3d8_swizzle.h` and `d3d8_combiners.h`. It does not list
`nv2a_combiner.*`, whose header says its encoding follows xemu's `psh.c`.

## What the CPU rasteriser covers

It is a partial reference. Read from the code at `ec64864`:

| Drawn | Not drawn |
|---|---|
| Triangles, strips, fans, polygons, quads, quad strips | Points, lines |
| Depth test and write, in host float buffers (4, by zeta address) | Stencil test and operations, depth in guest memory |
| Blending, alpha test, colour mask, fog | Face culling, polygon offset |
| Four stages: 2D/3D projective, cube, pass-through, clip plane | Bump-environment and dot-product stage modes (read zero) |
| Register combiners | |

The cull, stencil and clip-range registers reach a back end
(`Nv2aRenderState`), but nothing in the CPU fill reads them. A Vulkan frame
that differs from the CPU one is therefore not wrong by itself.

What the CPU rasteriser does not draw is checked by small synthetic tests
whose result is known from the state's definition (a stencil-masked quad, a
culled triangle), and by eye against frames of the Direct3D-level renderer.
Its code is not read, only its pictures.

## Decisions

Some steps carry stopgaps that later steps remove. These rules keep them from
limiting the end result:

1. **The hand-off is the batch, through `Nv2aBackend`.** A versioned,
   optional extension hands over the batch before transform: attribute
   streams, indices (or inline and immediate data), the vertex program and
   constants, all four texture stages and the combiner state. A back end
   without it keeps getting triangles as now.
2. **No GPU stall in the steady state.** A flip, a semaphore release or a
   report waits for the GPU only when the guest is about to read what was
   drawn.
3. **Decoding stays separate from recording.** The executor runs on the NV2A
   ack thread, which also answers the title's kickoffs. The hand-off can be
   queued to a render thread, even while the first version records inline.
4. **Pipelines are cached by state from the start,** keyed by what Vulkan
   bakes into one (blend, depth, stencil, topology). Combiner state goes to
   the shaders as data.
5. **Performance has a target and checkpoints.** The first title must run at
   least as fast as the Direct3D-level Vulkan renderer it would replace, at
   the same spots, on the same toolkit commit, from unlogged runs.
6. **Enhancements come later, but the caches must allow them.** Internal
   resolution above the title's own, multisampling and widescreen are goals.
   The surface cache design keeps host size apart from guest size.

Windows first. Other hosts are untested until someone can run them.

## Passes

A GPU that draws in tiles, as a tablet's does, reads a pass's images into its tiles at the
start and writes them out at the end. There (`RECOMP_NV2A_VK_TILES`) the renderer has fewer
passes, and they read less:

- The clear of a whole surface or its depths waits for the next pass and is how that starts.
  Old pixels it covers are not brought up to date first. D3D clears a swizzled surface as
  rows of a pitch: it is cleared as the surface that has its pixels.
- What was drawn is made ready to be sampled when drawing moves on to another surface, and
  copied into the cube map it is a face of, not at the draw that samples it.
- A pass has the depth buffer once a draw needs it. A surface whose pass had to be begun again
  for that has it from the start for the next 60 frames.

A Burnout Revenge race on a Mali-G68 went from 34 passes and copies a frame to 15, with the
same bytes. Replayed, a frame took 17.5 ms before and 15.9 after at 1x, 33.6 and 27.0 - 30.8 at
3x; the GPU's cycles went down by 13% at 1x and 19% at 2x (2026-12-23).

## Quirks

What a card's driver gets wrong, or is too slow at, has a name in `nv2a_vk_quirks.c`, with
what goes wrong and which cards have it. The renderer asks for the name, never for the
maker, and `RECOMP_NV2A_VK_QUIRKS` turns each on or off on any card.

- Add one only for a fault reproduced on a card, with the driver's version in its row.
- A way that is right on every card and costs nothing is no quirk: do it everywhere.
- What a card says of itself (a format, an extension) is asked of Vulkan, not listed here.

## Shaders

Ubershaders: one vertex and one fragment shader that interpret the NV2A state
from buffers. Their SPIR-V is committed as a generated header with the source
and a script to regenerate it, so a toolkit build needs no shader compiler, and
a bundled GLSL compiler is not planned.

The fragment's is specialised too (`state.glsl`): what decides its program can be
constants of the pipeline, which the driver folds. Such a pipeline takes about
280 ms to compile and a frame of the first title has 36, so a thread
compiles them, and the pipeline that reads the state draws until one is there: the same
picture, but for a level or two in a byte of a million. `RECOMP_NV2A_VK_SHADER_COMPILE=off` turns that off; with `sync`
each is compiled before its first draw, to compare.

The constants are folded here first (`nv2a_vk_shrink.c`; `RECOMP_NV2A_VK_SHRINK=0` leaves it to
the driver): it runs through the fragment shader's SPIR-V once with the state known and writes what is left,
2,100 words of 17,000 as a rule, in less than a millisecond. The first pass of a captured race,
every pipeline compiled anew (`sync`), then takes 4.2 s on an RX 480, not 34.8, and 4.1 on an RTX
3080, not 12.8 (2026-12-23). The picture has the same bytes and draws as fast.

`fixed.vert`, the fixed function, is cut down too, for the lights, matrices, coordinates and
vertex formats in use (`fixed_words()`): whole, a pipeline with it took an RX 480 up to 770 ms,
and now no longer than one without. The first pass above went from 4.4 to 3.1 s with exact
depth and from 3.2 to 1.9 without, and draws as fast. A colour may differ by a level in a byte: with exact
depth in 4 of 60 captured frames, 449 bytes at most. `program.vert`, for the title's own programs,
stays whole.
For the 44 pipelines of a Burnout Revenge race on a Mali-G68 (r38p1) that is 2 s, not 24, and
without `fixed.vert` cut down one with it took 1.1 s there.

- `nv2a_vk_pipelines.c` has all of it: one table of both kinds, one queue, one group of
  threads. What is drawn now and lacks its own goes first, then the general ones a setting
  needs, then what the scene will need once that setting is drawn. This and the numbers
  of threads are Dolphin's, as a base to measure changes against.
- One change: of what is drawn now, those that shade the most pixels are compiled first
  (`frame_shaded()` counts them for each draw that waits for its own), not in the order
  they came. A few that cover the screen take most of a frame's GPU time. With an empty
  cache an RX 480's GPU took over 12 ms a frame for 3 s at a race's start, not 6 s, with
  no more threads (one run each, 2026-12-16).
- While the title runs all but three of the logical processors compile, four at most, and
  before it starts all but two: Dolphin's "Automatic" numbers. With four on an RX 480 with
  an i7-4790 pictures reached the window over 50 ms late in 55 of 124 s of compiling, with
  two in 64 of 212, with one in 11 of 246 (2026-12-16), all at the title's own priority. They now run below it,
  which is not Dolphin's.
- To compare: `RECOMP_NV2A_VK_COMPILE_THREADS`, `RECOMP_NV2A_VK_COMPILE_PRIORITY=normal|lowest`
  and `RECOMP_NV2A_VK_COMPILE_ORDER=arrival`.
- The combiners' registers are no array: indexed by the state it is in memory,
  and was nine tenths of a frame's GPU time at a high resolution.
- The pipelines that read the state share their fragment part
  (`VK_EXT_graphics_pipeline_library`): one compile of half a second for 15.
- What makes the vertices, shades the fragments and puts them out are each a library,
  and the last call only links the three, as DXVK does. The parts are kept: NVIDIA's
  driver uses them at the draw. Until 2026-12-22 that call also
  carried the output's state. Vulkan allows it, but Mesa from 24.1 to before 26.3.3
  (its fix: e516ac4b) could lose that state: on an RX 480 all was black with 26.2.8, and
  colours and text were wrong with 26.3.2.
- Without that extension each is compiled whole. An RX 480's driver (26.12.1,
  2026-12-15) took 11 to 13 s for one, three times on the way to a race, each time
  with the picture stopped: the fragment's program, again for each set of colour
  channels it writes (all, no alpha, only alpha). With any of those compiled, 15 other
  states took 12 to 160 ms. Unoptimised it is 1.6 to 1.8 s.
- How a draw blends and the channels it writes are set at the draw
  (`VK_EXT_extended_dynamic_state3`, `dyn_output()`), and are no part of a pipeline. The
  driver then compiles one program for all of them, not one for each set of channels. On
  that RX 480 nothing more was compiled at a draw, 48 pictures of random blending were the
  same and a layer took as long to draw (2026-12-16). The list is 35 pipelines, not 498,
  in 25 s, not 53. So the extension is required: without it any list had gaps of 8 s.
- They are always compiled without optimising: before the title starts, for a setting
  changed while it runs (the old one is drawn until they are there) and where a draw lacks
  one. So the next start with that setting finds them in the cache's file. Until 2026-12-23
  they were optimised, as Dolphin's are: at 4x the RX 480 took 26 ms a frame with them at one
  spot, not 58, and a state's own took it a second each. Cut down, most take 0.2 s, and the
  general ones are soon out of the picture: in 8 minutes of play from empty caches many draws
  waited for their own in 2 of 383 stretches of 1.3 s. The first start, 57 pipelines at 3x
  (with the exact depth there was then), took 11 s, not 65; the next one 0.03. `RECOMP_NV2A_VK_GENERAL=optimized`
  is as before.
- A state drawn later whose program was compiled in the same run takes that card 10 ms.
  Where the program came from the cache's file it took 8 s, once: the title waits for it,
  as the file gives back whole pipelines and not their programs.
  Unoptimised it was 1.2 s.
- Those few programs are the same for any title, so a title's run compiles them
  before it starts, with a window that says so (`nv2a_vk_progress.c`): those the
  settings can draw with, each vertex shader with each fragment shader
  (`quality_list()`, checked by the `nv2a-vk-listed` tests). With the driver's cache
  empty an RX 480 with an i7-4790 took 27 s when they were optimised (2026-12-16). Closing the window ends the
  title and saves none: with 12 of 76 saved, its next start took as long as the first. `RECOMP_NV2A_VK_PREPARE=0`
  turns it off.
- Where fragment shaders are not shared (no `VK_EXT_graphics_pipeline_library`) the list
  also has what ten titles drew with in play, on recorded routes and in 60 captured frames:
  lines, points, surfaces of one and two channels, pictures without a depth buffer and
  scenes of 16 bits. That is 35 pipelines, or more with antialiasing.
- To see what a title lacks: `RECOMP_NV2A_VK_STATS=1` writes each kind of pipeline it draws
  with once, and whether it was on the list. On a card with that extension add
  `RECOMP_NV2A_VK_PARTS=0`, or most are missing as they are not needed there.
- A change of antialiasing or alpha test is compiled behind the title.
  Then the title's draws are looked up as the new setting will draw them (`next_draw()`),
  and what they lack is compiled, their own pipelines too. The change is drawn once
  15 frames lack nothing, or after 30 s of a scene that never settles.
- What is missing all the same the title waits for, as a draw left out can spoil a picture
  it uses for long: `[NV2A-VK] the title waited` says which pipeline and how long.
- While anything is compiled behind a title's run for longer than 0.3 s, the window
  says "Compiling shaders..." at the top left, with how many of how many after a
  change (built with Dear ImGui).
- Compiled pipelines are kept in `nv2a.cache` beside the executable
  (`RECOMP_NV2A_VK_PIPELINE_CACHE=<path>`, or 0), written three seconds after the
  last one, after a long compile before the start, and when the window is closed or the title
  ends or relaunches. A driver looks a pipeline up by every byte it is given, those of
  constants no shader reads too: while the general ones were given unset ones, an
  RX 480 compiled them again at each start. With the file, its second start takes
  12 ms for what took 8 to 17 s the first time.

## Steps

0. **Baselines.** A separate build on the toolkit commit this branch is based
   on. Two measurements are taken later, because they need a person at the
   pad or a frame to replay:
   - *where the CPU rasteriser's time goes*, from step 2's replay: see
     [Measured](#measured);
   - *the Direct3D-level renderer's frame times* at the spots of rule 5: the
     race start is [measured](#on-vulkan), traffic and crashes are not.
     Burnout 3 is known to reach a race on the CPU
     rasteriser, far too slowly to compare the two live.
1. **Contract extension**, with a fake-backend test. The CPU rasteriser's
   behaviour does not change.
2. **Capture and replay.** One frame's commands and the guest memory they
   read, saved locally (game data: never committed) and replayed offline
   through both rasterisers with an image diff. A capture taken while
   another renderer draws lacks whatever the frame reuses from earlier ones:
   the executor then draws nothing into guest memory.
3. **First Vulkan path.** CPU-transformed vertices, combiners, four stages,
   blending, depth, stencil and culling. Shown by a readback into guest
   memory at each flip, which stalls
   the GPU: a stopgap steps 6 and 7 remove, and nothing may depend on it.
4. **Cache and sync design review**, from what step 3 measured: renders to
   texture, target reads, CPU writes to surfaces. The
   [design](nv2a-vulkan-sync.md) proposes an order for steps 5 to 7.
5. **GPU vertex stage,** the CPU transform kept as a fallback. Done; the
   fallback was removed on 2026-12-14 (see step 5).
6. **Texture and surface caches** with guest write tracking, and readback on
   demand.
7. **Presentation and reports.** Readback cost measured against a no-copy
   path, then decided; reports from occlusion queries.
8. **The rest:** anti-aliased surfaces, remaining formats and primitives,
   performance, then the enhancements of rule 6.

## Step 3 as built

`src/nv2a_vk`, off by default. Build with `-DXBOXRECOMP_NV2A_VK=ON` (and
`XBOXRECOMP_VULKAN_INCLUDE`, the Vulkan headers); run with
`RECOMP_PB_EXEC=1 RECOMP_NV2A_VK=1`. It needs a Vulkan 1.3 device with
descriptor indexing and `VK_EXT_extended_dynamic_state3` (a GTX 900 series or an RX 400 at the
oldest, with a driver from 2023); without one the process ends with one line that says
why, and a message for the player if it has a window. `RECOMP_NV2A_VK=0` asks for the CPU rasteriser.
A draw or a clear into a target the card cannot draw is not drawn at all:
it is counted (`RECOMP_NV2A_VK_STATS`, and `nv2a-replay --mode vulkan`) and
the target's format is said once.

- **Guest memory stays the truth.** A drawn surface is copied back at the
  flip, before a batch samples it, and before another surface that overlaps
  it is used (since 6a at the flip, and otherwise only where the card cannot
  do it). What the title writes into a surface is merged by comparing with
  a copy of what was last read or written. Depth and stencil stay on the GPU.
- **Colour surfaces are BGRA8 on the host,** converted on the way in and out
  (since 6a in the title's own format).
- **Textures are decoded on the CPU** and looked up by a hash of their guest
  bytes, taken at most once a frame each.
- **The vertices come from `nv2a_batch_transform()`,** multiplied back by w so
  that Vulkan clips and interpolates. Since step 5 only those without a vertex
  program did, and since 2026-12-14 none do (see step 5).
- **Pipelines** are keyed by topology, blending, colour mask, depth attachment
  and depth clamp; the rest is dynamic state or data.

Regenerate the SPIR-V header with the `nv2a-vk-spirv` target of
`src/nv2a_vk/shaders` (needs a glslang library).

Where its rules come from: `NV_register_combiners`, `NV_register_combiners2`
and `NV_texture_shader` for what the combiners and stage programs compute;
envytools' register database (`nv10_3d.xml`, `nv20_3d.xml`) for the bit
layouts; xboxdevwiki's NV2A/Pixel_Combiner page for what the NV2A adds. Three
rules come from no document:

- Window positions with w > 0 are cut to 1/16 pixel. Since measured on the
  console (GPU lab v5, `fill.edges`: positions truncate to 1/16 pixel before
  set-up). Direct3D's own viewport offset of 0.53125 is half a pixel plus half
  of such a step, and without the cut a full-screen copy samples one texel row
  outside its source.
- `SET_TEXTURE_SET_BUMP_ENV_MAT` is Direct3D's 00, 01, 11, 10, from one title's
  plain (0.5, 0.5) scaling arriving as 0.5, 0, 0.5, 0.
- The window clip rectangles are applied as their bounding box, scaled by the
  anti-aliasing factor.

What this step left out is in [step 8](#step-8-so-far), or still
[not done](#not-done). Facing is decided by Vulkan after clipping, which the
executor page says differs from the NV2A for a triangle that reaches behind the eye.

It has never run under the Vulkan validation layers
(`RECOMP_NV2A_VK_VALIDATE=1` asks for them) and only on one NVIDIA GPU.

`tests/nv2a_vk` checks texture decode without a GPU, and through the executor:
clears, coverage, depth, stencil, culling, blending, alpha test, colour masks,
5:6:5 and swizzled targets, textures, render to texture, CPU writes, lines,
points, and 400 random combiner programs against `nv2a_combiner.c`. Those all
agree but for one input: the evaluator adds a negative spare0 to the secondary
colour as it is, where `NV_register_combiners` maps both with
`UNSIGNED_IDENTITY` first.

## Step 5 as built

`shaders/program.vert` interprets the vertex program: the instruction words,
the 192 constants and the raw vertex data go into the stream buffer and the
shader reads them from there. `nv2a_vk_vtx.c` finds which attributes a program
reads and copies the range of them a batch uses (one by one where the indices
are few and far apart). Positions then take the same path as before.

The fixed function is the CPU's but for the position: `shaders/batch.vert` takes
the title's through the composite matrix with the operations a program of D3D's
ends with (DP4s, RCC, MAD). A title may draw a light's pass with a program where
the depths equal a fixed-function pass's: with the positions from the CPU,
divided there, they differed in a part of the pixels.

On the CPU still, batch by batch: the rest of the fixed function, positions that
are already pixels, programs that write constants, attributes outside guest
memory.

Since then `shaders/fixed.vert` runs the whole fixed function on the GPU, and
since 2026-12-14 nothing is transformed on the CPU. A batch the card cannot
transform (a program that writes constants, attributes with no plan for the
card, a vertex range outside guest memory, no transform) is not drawn: it is
counted by reason (`Nv2aVkStats.dropped_by`, `RECOMP_NV2A_VK_STATS`,
`nv2a-replay --mode vulkan`) and the first of each reason is said once. On
the 60 regression captures there were none before the fallback went.
`batch.vert` now draws only a clear's rectangle: of some colour channels, or of a
part of a multisampled image on NVIDIA's cards.

Operations are `NV_vertex_program`'s and `NV_vertex_program1_1`'s. The
instruction words, and what those documents do not say, are
`nv2a_vsh_interp.c`'s. One rule differs from that interpreter: 0 times infinity
or NaN is 0, as the extension asks.

`tests/nv2a_vk` runs 967 random programs on both and finds no difference, every
vertex format at every alignment, arrays, inline and immediate data, and the
extension's corner cases. The captured frame with the two differs in 92 pixels,
by 2 of 255 at most.

## Step 6a as built

Section 2 of the [design](nv2a-vulkan-sync.md): what the GPU drew is sampled
on the GPU. Case by case it is as designed, with these differences:

- **A rectangle, a copy of the surface being drawn into, cube faces and mip
  levels are one thing:** the texture has an image of its own in the title's
  texel format, and each face and level of it is a surface's pixels, copied on
  the card when that surface has changed, or guest memory's, uploaded when
  those have. Only one whole surface is sampled as it is.
- **Texel formats are views.** A 5:6:5 surface sampled as A1R5G5B5, or
  A8R8G8B8 as A8B8G8R8, is the same image through another format or channel
  order. What no format covers (R6G5B5, palettes, YUV, signed channels, DXT)
  takes the way through memory.
- **Two records may cover the same memory** in two layouts. Binding one hands
  the pixels over with a draw, sampling one takes a copy; only equal ranges,
  tightly packed, and the same pixel format. Other overlaps go through memory.
- **5:6:5 is made of a pixel by the card, at each draw.** How is the device's
  choice: the one tested cuts the low bits of eight, as copying back used to.
- **X1R5G5B5's spare bit** is written by clears and left alone by draws.

A texture or rebinding that goes through guest memory instead, as before 6a, is
logged, once for each texture format.

`tests/nv2a_vk` has each case with its picture, and that only the flip waits;
the way through memory; and 12,000 random draws, clears, samples, flips and
writes by the CPU over overlapping surfaces of 8-bit channels, the same as
by way of guest memory, byte for byte.

## Step 6b as built

Sections 3, 5 and 6 of the [design](nv2a-vulkan-sync.md), without `touch`
(6c):

- **`RECOMP_NV2A_VK_COPYBACK=never`,** the default, or `nv2a_vk_copyback()` for a
  title's own (the variable wins). `always` waits at each flip as before.
- **Frames in flight** (`never` only): two, each with its command buffers, its
  half of the upload buffer and its list of things to destroy.
  `RECOMP_NV2A_VK_FRAMES_IN_FLIGHT=1` or 3 to compare. The flip submits and goes
  on, waiting only when the GPU is as many frames behind.
- **The picture** is not copied to the host: the flip records a copy on the
  card for [the window](#the-window), which only this back end draws.
- **What reads guest memory itself gets it, with a wait:** textures the card
  cannot make, palettes, vertex arrays in a drawn surface, frame dumps. A capture (`RECOMP_FRAME_CAPTURE`) asks once, for all of it, as it
  starts and after each gap: what its own frames draw, the replay draws. With `touch` it
  cannot read the closed pages, so `always` is in its place while capture is on.
- **A 2D copy** (`blit`) whose source is whole rows of the newest surface over
  it, of rows and not swizzled, copied whole rows of the same pitch to memory
  apart from it with no depth buffer under either, is copied on the card with
  no wait. The destination becomes a surface of the source's shape, newer than
  guest memory (made if it has none, refused if one there has another shape),
  so it is drawn, sampled and copied back as any drawn surface. Any other 2D
  copy goes through guest memory as before: what was drawn under either
  rectangle is copied back first. `RECOMP_NV2A_VK_STATS` and `nv2a-replay`
  count both, and the reasons of those over drawn surfaces; the first of each
  reason is said with its shapes.
- **What the title's CPU writes** is found by comparing with stale memory, so
  a write of what was there already does not show. Three rules narrow it: a
  surface it rewrote more than half of is its, whole; so is a surface it wrote
  to and then uses as something else; and freeing contiguous memory forgets
  the surfaces in it.

`tests/nv2a_vk`: twenty flips without a wait; CPU pixels over a
picture, and a whole one; a picture sampled in the next frame; a texture loaded
over an old surface; freed memory; vertices out of a drawn surface; and 7,200
random operations ending in the same memory as with `always`; a drawn surface
copied whole on the card and sampled, with nothing copied back, and part of
one copied through guest memory.

## Step 6c as built

Section 4 of the [design](nv2a-vulkan-sync.md): `RECOMP_NV2A_VK_COPYBACK=touch`
hands the title's CPU what the GPU drew when it looks. Flips are 6b's. Not the
default: no title that reads its own pictures has been played with it.

- **`src/kernel/guest_guard.[ch]`** is the protection, for any renderer: both
  views of the contiguous window guarded, a third that is not, one owner thread
  that decides, and the others' requests to it. The rasteriser reads and writes
  guest memory through the third view.
- **Who answers.** The executor's thread, at every word of the pushbuffer it
  walks, each pass of its loop, and while it waits for a title's trap handler.
  The other things it waits for are the GPU and a thread, which touch no
  guarded page. When that thread itself touches a guarded page (a batch the
  executor draws, a dump) it copies back inside the fault.
- **Nobody answers for two seconds:** everything is opened, said on stderr, and
  the title goes on with old pixels. What it wrote meanwhile is found by
  comparing once the owner is back.
- **`guest_guard_access()`** goes before a guest pointer is given to Windows:
  `NtReadFile`, `NtWriteFile`, the memory kept over a quick reboot,
  `MmSetAddressProtect`, `MmQueryAddressProtect` and the video overlay's check.
  A title's own read-only pages become writable once a surface was on them.
- **A guarded surface is not compared:** until a write opens it, guest memory
  is what it was. Nor is a clear of it written to guest memory. Both are less
  work than `never` does.
- **A surface outside the window** is copied back at each flip, said once.
- **The list** of the design is printed as it grows, with
  `RECOMP_NV2A_VK_STATS=1`: the first time each place in the program touches
  each surface, in it or beside it on the page, with the function's name where
  the title's crash reporter has loaded symbols. The line each second counts
  touches.

Windows only, as designed: elsewhere `touch` says so and is `always`.

`tests/nv2a_vk`: every other test again with `touch`; a read and a write through
each view, in a frame and after it; writes of what stale memory held; three
surfaces and something else on one page; freed memory; a surface outside the
window; vertices out of a drawn surface; another thread reading, and writing, in
the middle of frames; a file written from and read into a drawn surface, refused
by Windows without `guest_guard_access` and not with it; an owner that does not
answer; and 12,000 random operations with the CPU reading and writing at any
time, which sees and leaves the same bytes as with a flip and a copy back after
each. Not tested: a file through `NtReadFile` in a title, a trap handler that
looks.

## Step 7 as built

Visibility tests only, section 5 of the [design](nv2a-vulkan-sync.md). Showing
the card's image without a copy is left: no measurement calls for it so far.

- **The contract** (`nv2a_backend.h`): `report_clear`, `report`
  and `idle`. A back end that takes a report answers it later, from any thread,
  with `nv2a_batch_report()`. What the executor's own drawing counted is added.
- **Counting:** batches drawn while `SET_ZPASS_PIXEL_COUNT_ENABLE` is on are in
  occlusion queries, with exact counts where the device has them. A query ends
  with the rendering it is in, so one test may be several.
- **Answering:** a thread waits for the submission (a timeline semaphore), adds
  the queries up and writes the report. The executor does not wait.
- **Submitting:** a flip does, and so does `idle`, which the executor calls when
  it has carried out all the title sent and a report was taken. That is what a
  title waiting for its answer has come to. The design had each `GET_REPORT`
  submit; a title with many tests a frame would pay for each.
- A frame may be up to 16 submissions, each with its own command buffers; past
  that one waits.
- Reports into memory the title freed are dropped.

An answer arrives when the GPU has it, as on the console, and may be two frames
late. A title that reads a report after a fence or a semaphore, without looking
whether it is done, would find it unfinished: those are released when recorded.
Direct3D's own `GetVisibilityTestResult` looks.

Burnout 3 asks one test a frame, for the sun, and reads an earlier one without
waiting; until it is there it keeps the last answer.

`tests/nv2a_vk`: counts worked out by hand, with depth, alpha test, masks,
clears, changes of target and flips between; the frame going on after a
submission; titles that wait at once, 40 times a frame; 3,000 tests and 5,000
queries in flight; freed memory. Not tested: a test whose batches the executor
draws in part (the contract's side is), a device without exact counts, and a
title that waits (Burnout 3 does not).

## Step 8, so far

**Dithering** (`SET_DITHER_ENABLE`), into surfaces of five and six bits a
channel. The shader picks one of the two values nearest to the colour, as
OpenGL has it, by a 4x4 ordered pattern. The NV2A's own pattern was not found;
envytools has the NV1's and NV3's, which are for five bits. OpenGL dithers
after the blend, the shader before it: the same when adding, weaker otherwise.

Burnout 3 makes one such picture a frame: the finished frame at 320x240 in
5:6:5, which it then blends over the 640x480 one. With dithering 70,473 pixels
of the captured frame change, 44 by 2 of 255 and the rest by 1; the frame takes
as long. Its other dithered draws are into 8:8:8:8, where there is nothing to
do.

**Fog**: the vertex shaders hand on the fog distance and `batch.frag` works
out the factor per pixel, as a console does (measured on one: EXP and EXP2
within 1.2 of 255 of the formula on the interpolated distance, neither linear
in it). The ABS modes take the absolute value of the distance, not of the
factor. An infinite distance and NaN travel as two values past any real one.

`tests/nv2a_vk`: 52 greys into 5:6:5 and 1:5:5:5, adding, 8:8:8:8, and off.

**What was left out.** A second public source was found for this: the results
of `nxdk_pgraph_tests` (github.com/abaire), pictures taken on an Xbox 1.0, with
the tests that draw them (MIT; the pictures CC0). Nothing of either is in the
toolkit; a rule taken from them says so where it is. The register layouts are
envytools' (`nv10_3d.xml`, `nv20_3d.xml`), the stage programs
`NV_texture_shader`'s.

- *Both faces' colours* (`SET_TWO_SIDE_LIGHT_ENABLE`), of programs and of the
  executor's own lighting. *Specular colour* on or off, and its alpha.
- *Fill modes*, front and back, with the polygon offset of each; a quad or
  polygon as lines has no diagonals. *Line width* and *point size*, a program's
  own too, *point sprites*, *smooth lines* (Burnout 3 draws its wires so).
- *Border texels* of a swizzled 2D texture's first level; of the others only
  the texture itself is read, and the size it has in memory is right.
- *Logic operations.*
- *Floating-point depth.* The images stay D32F, a depth in them is the title's
  over the largest of its format. Of the 24-bit one's, those below 4 are 0.
- *Stage programs 9 to 18:* dot products looked up in 2D, 3D and cube textures,
  mirrored at them, or as a depth; and the dependent reads. A draw that sets
  its depth has a fragment shader of its own, as such a one is tested late.
  Three bits of `SET_DOT_RGBMAPPING` for each stage from the first one that
  can have it, in four: envytools begins a stage earlier, titles' programs do
  not.
- *Depth buffers as textures,* compared as `SET_SHADOW_COMPARE_FUNC` says, with
  a linear filter four at a time: a copy made on the card, or guest memory
  where the GPU drew none. The four are gathered at the corner they share: at a
  light's plane through the centres of texels the GPU may round to other ones than
  the weights are for.
- *W-buffers* (`SET_CONTROL0`'s `Z_PERSPECTIVE_ENABLE`), as Splinter Cell's scenes
  are. The image holds 1 over each depth, which is linear across a triangle as a GPU
  has it, so early tests and several samples work as before; comparisons and the
  clear are turned round, and who samples it gets depths. `SET_CLIP_MIN` and `MAX`
  are tested for each pixel: as clip distances they made the depths of two passes
  with different limits differ, where a title draws one where the other's are equal.
  The first draw after a clear of all of a buffer decides its kind.
- *No colour surface:* depths and stencils alone, with no colour attachment.
- *Texels of 32 bits as another kind* (at every scale; `shaders/depths.frag` for
  depths sampled as colours, `shaders/place.frag` for colours as depths): a
  Z24S8 buffer sampled as A8R8G8B8 or another order of those, its stencil in the
  lowest byte, and pixels that were drawn sampled as 24-bit depths. Splinter Cell
  finds how far a pixel is from its depth buffer's upper two bytes, and shrinks a
  shadow map through a colour surface. Where a depth buffer and a surface share
  memory, the one drawn into last is meant; a depth buffer last drawn into more
  than 60 frames ago is not sampled as colours, as the title may have put a texture
  there since. A depth buffer drawn with after an A8R8G8B8 surface was drawn into
  its memory takes that surface's pixels as its depths first (`shaders/zeta.frag`),
  and as its stencils where the card has `VK_EXT_shader_stencil_export` (otherwise
  they stay as they were); only where the two have one pitch and neither is
  swizzled. OutRun 2 copies its depths into a small surface that way, and tests its
  tyre smoke against them.
- *Volumes of DXT blocks,* in `NV_texture_compression_vtc`'s order. No title has
  shown one.

None of it is used in the Burnout 3 scenes looked at but the smooth lines and
the specular switch, so the rest is tested by `tests/nv2a_vk` alone. The rules
were broken in the code one by one, and the tests failed each time but one: a
linear filter on a sampler of depths, which only a validation layer would see.
None has been run here yet.

**Larger pictures** (`RECOMP_NV2A_VK_SCALE`, 1 to 5, or `nv2a_vk_scale()` at any
time; `fit` for as many as fill the picture in the window, once
that has kept its size for 30 flips): every image the GPU draws into is so many
times as wide and high, and everything else keeps the title's sizes. Copies to and from
guest memory pass through an image of the title's size. An image larger than the card
can have (`maxImageDimension2D`: 4096 title pixels at 5 are 20480, an RX 480 has 16384)
is not made; from the next flip on the scale is the largest it has room for. Three things need more
than a factor:

- A vertex of a flat picture (w = 1) on the centre of a pixel of the title's
  goes to the centre of a drawn one. Direct3D 8's pictures without the half
  pixel begin there, and would otherwise lack their first rows and columns.
- Visibility counts are divided, rounded up.
- A mip level one texel wide may be drawn larger than that level of an image
  that is larger by the scale; its part is cut.

The rest differs as it must: a thin line or an ordered dither is a smaller one,
averaged where the title's CPU reads it back. `tests/nv2a_vk` draws, samples,
counts and copies at 2 to 5, and repeats the textures drawn by the GPU at
2 and 3.

**Antialiasing** (`RECOMP_NV2A_VK_AA`, `nv2a_vk_samples()`, off, 2, 4 or 8). A
surface has a second image, of several samples, beside the one everything else
uses, and which of them is newest is known. Drawing in depth goes to the samples.
Anything else that looks at the surface has them resolved first, once; anything
that changes the other image has its pixels spread over the samples before they
are next drawn to.

- *In depth* is a draw that depths or the stencil decide, or that writes them, and
  a clear of either. A picture drawn without depths goes to the resolved image,
  with no depth buffer, so a title's two-dimensional parts keep their pixels and
  full-screen passes cost what they did. A title that goes back and forth does so
  eight times a frame; the rest of that frame stays with the samples.
- *Which depth buffers:* 320x200 or larger, not square, and not of a surface the
  title itself has anti-aliased. Others are a texture's: environment maps, shadows.
  Neither is one drawn into without a colour surface, until there is one, nor one
  drawn into only for a surface the title anti-aliases, until a plain surface uses
  it: then both draw into its samples (a title may draw a pass at its own 2x2 into
  the scene's buffers). One that grows from a small to a large one, or becomes one
  of these, loses its depths, as at a change of scale.
- *Edges on the centre of a pixel* of a flat picture go through the edge of one, as
  they go through the first drawn one's centre in a larger picture: it is covered
  whole or not at all. Its coordinates are half a drawn pixel on.
- *Visibility counts* weigh a query by its samples. *Depths as textures*, as depths
  or as colours, are one sample of each pixel.
- *Cut-outs* (`RECOMP_NV2A_VK_ALPHA_TEST_AA`): an alpha test for more or less, without
  blending, keeps or drops a whole pixel (`pixel`). Or (`sharp`, the default) a
  fragment shader of its own keeps as many samples as the pixel's part of the edge,
  from how fast alpha changes there (`fwidth`), or (`soft`) as many as alpha says;
  where alpha does not change, it is the test. Or (`sample`) the fragment's program
  runs for each sample, with its varyings there; a flat picture's (w = 1) stay the
  pixel's, or text drawn pixel for pixel would blur. The alpha written stays the
  title's.
- *Supersampling* (`ssaa2` to `ssaa8`, `nv2a_vk_shade_samples()`): every batch that
  goes to the samples has its fragment's program run for each of them, as `sample`
  does, and a texture's level of detail finer by as much. Cut-outs keep their modes:
  with `soft` and `sharp` a sample stays if it is one of those its own alpha covers,
  with `pixel` a cut-out is shaded once for a pixel. Their textures keep the pixel's
  level of detail in every mode, as alpha is another one in a finer level: with that,
  Halo's bushes were fuller than without supersampling.
- *A part of the samples cleared* is drawn as a rectangle on NVIDIA's cards, not
  cleared with `vkCmdClearAttachments`: their driver may lock the card up on that
  (Dolphin's `BUG_BROKEN_MSAA_CLEAR`). It counts as a part when the depth buffer is
  larger than the surface.
- A card with fewer samples uses what it has; without memory for them they are off,
  said once.

Burnout 3's scene is one 640x480 surface with a depth buffer, about 400 draws, some
160 of them alpha tested, all but 16 to 19 without blending. Nothing drawn after it
looks at depths. So a frame has one resolve, and nothing is spread.

`tests/nv2a_vk` (`test_many`): partly covered pixels, pictures over them and depths
after those, sampling in between, the title's own pixels, counts, stencil, turns,
masked clears, depths as textures, growing, cut-outs each way, and 2x and 3x
pictures with each number of samples.

**Faster.** Runs of indices and inline vertices go to the executor whole
(`nv2a_pb_exec_run()`: more than half of Burnout 3's words are index pairs), and
the hash that finds changed textures takes eight lanes of 16 bytes at a time,
four times as fast.

### Fading a 16-bit surface

A title's trails are a surface of its own that it fades a little each frame:
black drawn over it, the surface taken times a constant (destination factor
CONSTANT_ALPHA). Vulkan leaves to the card how the result becomes five or six
bits. An RX 480 takes the nearest level, so the lowest one times 0.525 stays
where it is and the trails leave a ghost for good. An RTX 3080 cuts off, and
they reach black.

A GPU conformance title on the console gave its rule, the same at all 237,568
values tried: the level is widened to 8 bits with zeros, its product with the
factor rounded to the nearest of 8 bits, and the source and the product are
each cut to the surface's bits before they are added. `faded()` in
`batch.frag` does that from a copy of the surface, on every card, as the 3080
is also up to two levels off in one blend. On the RX 480 a fade of 160x120
pixels takes about 0.04 ms. `RECOMP_NV2A_VK_FADE=0` leaves it to the card.

Only for what was measured and where a copy is enough: 5:6:5 and 1:5:5:5, ADD,
source factor ONE, a constant as the destination's, no dithering, one triangle
or quad (no pixel drawn twice), one sample to a pixel. Anything else blends as
the card does. The console's dithering of a fade leaves some pixels at the
lowest level; its pattern is not known.

### Blurs at a larger scale

A title makes a glow in small pictures: the scene shrunk to a half or a quarter, then read
at four points one to three texels apart, once across and once down. At its own size the
linear filter fills what is between the points. At a scale of 3 a texel is a third as large,
the gaps stay, and a light becomes several copies of itself. So these passes are drawn as at
the title's size, in the larger picture: every pixel of one of the title's is the same
(`find_blur()`, `title_texels()`; `RECOMP_NV2A_VK_TITLE_BLUR=0` to compare).

- *Which:* six vertices or fewer, without a depth test, into a picture narrower than the one
  last shown, that read one drawn surface in three stages or more, or one four times as wide
  and high, or the picture of another such pass. What reads such a picture afterwards, of
  any size, filters between texels as large as the title's.
- *Where it is read:* at the centre of the title's pixel. That is the middle of ours, but for
  a flat picture with its corners on the centres of pixels, which `emit()` moves so that its
  first row is not lost: there it is the first of ours. It says which in the depth it
  gives, as nothing tests it. A quarter of a texel off is enough to lose a white line to a
  threshold just below white.
- *What is read of the scene:* one of our pixels for each of the title's, next to the middle
  at an even scale. Their mean would take a thin light below the threshold.
- *Dithering* goes by the title's pixels too, or one pixel in four would always have the
  same step of the pattern and the picture a tint.
- *Left as it was:* a picture shrunk less than that in one read, which may be a copy of the
  screen to draw with. Splinter Cell's glow starts with one, 640 to 512, and so is near its
  look at 1x but not the same.

Measured as the mean difference to 1x where it changes a picture, both smoothed, at 3x: in
Burnout 3 3.4 to 1.2 of 255, in Fable 6.0 to 1.7, in OutRun 2 2.9 to 0.9, nearer in all 16
captures, and at 2x and 4x. On an RTX 3080 held at 450 MHz it adds 0.1 to 0.3 ms to Burnout
3's 2.4 to 3.0 ms a frame, and 0.1 to 0.6 to Splinter Cell's 2.8 to 7.5.

### Textures made larger

Experimental, off by default (`texture_upscale`, `RECOMP_NV2A_VK_TEXTURE_UPSCALE=on`);
F7 switches it. A program of its own makes the larger pictures, ahead of playing; the
renderer only looks for their files. The files are the title's own pictures: never pass them on.

#### The renderer (`nv2a_vk_upscaled.c`)

- Which textures: 2D, without border texels or signed channels, 16 to 1024 texels a side,
  linear ones too. A texture's name is made of its contents, colour format, levels and size,
  whatever they are the moment it is drawn. This costs little: every texture is hashed for
  changes anyway, and the names on disk are in a table.
- A thread reads the files, a batch of up to 32 MB at a time; 8 MB a frame go to the card.
  The title's texture is sampled until the larger one is whole, a few frames later.
- The larger one has one level more, twice the size; the title's own stay below it.
- On the card it keeps at most 1 GB or a quarter of the memory; the ones unused for longest
  go first.
- It writes and deletes nothing in the folder (`upscaled` beside the executable). A damaged
  file is left alone, and the title's own texture drawn.
- `RECOMP_NV2A_VK_STATS=1` says how many were read, and how many are still to come.

#### The program (`tools/texture_upscale`)

The game's repository has its `main()`, which knows where the textures are in the game's files;
all else is in the toolkit:

| File | What it does |
|---|---|
| `prebuild.h`, `files.h` | what the game's part calls |
| `prebuild.c` | the program: its arguments, and what is made already |
| `find.c` | the game's files, and the textures in them, each once |
| `make.c` | textures decoded, sent through the network, put together |
| `net.c`, `net.comp` | the network, on the card |
| `colours.c` | the colours and transparency put right afterwards |
| `set.c` | the files written |
| `weights.py` | makes `upscale.bin`, the network, which is not in this repository |

The network is Real-ESRGAN's small one in its weak denoise version (realesr-general-wdn-x4v3),
which keeps the grain of roads and walls. It makes a picture 4 times as large, averaged down
to 2. Transparency goes through it as well, where it varies: enlarged without the network, it
blurs lettering.

It is 34 convolutions of 64 channels, done with 36 products for 16 texels, not 144
(Winograd), over a sheet full of textures at a time. A picture has 36 texels around it there: its
own edge's or, where it repeats, its other side's. The network reaches 34, so neighbours on a sheet
do not show, but for the rounding of half floats: a file made again beside others can differ in a
bit.

#### The rules for a picture (`colours.c`)

- **Colours**: the network shifts them by a few levels. What is off over a few texels is put
  back. Correcting every texel brings the title's roughness back too, and looks like a sharpening
  filter.
- **Alpha** stays between the least and the most of the title's texel and the eight around it.
  The network frays leaves otherwise, and leaves 1 or 2 where the title has 0. That passes an
  alpha test against 0 and writes depth, and what is drawn behind it later is missing.
- **Faint alpha**, 16 and less beside clear texels, goes to 0, as much of it as it takes to cover
  no more than the title's texture does. A fence's wires are drawn thicker otherwise; soft
  shadows keep their edges.
- **Left alone**: a game's program can name textures to leave as they are. Those whose shades
  mean something to the title (a meter's bars, each as bright as it is full), and soft light (light
  maps, glows), where the network draws shapes that are not there.

#### Which set is current

A file names what made it, and one of another maker is made again. `set.txt` beside them says how
many the game has: a launcher counts the files against it to see whether the set is whole. Its
second line, written once all are there, is the version of what made them: the network, how its
pictures are used, how textures are found, those left alone. The program says its own with
`--version`, so a launcher can tell a set that is out of date.

### Not done

Logged once when a title uses it: stage program 8 (BRDF), dot mappings 5 to 7
(hemispheres), border texels of volumes, cube maps and mip levels, points scaled by
distance in the fixed function, depth buffers sampled with another layout, as
another depth format or, of 16 bits, as colours; w-buffer draws over other depths,
which are lost. Silent: linear texture-coordinate generation, edge flags, smooth polygons,
back-face highlights of the fixed function, depths in guest memory (the title's CPU finds none); in a
w-buffer, depths of less than 1, the polygon offset's slope by the host's rule, and
other draws' depths exact only where flat, without their range. The software
renderer has no w-buffer.

## Surfaces close together

A title's far plane is at the depth 16,777,215, where a float's steps are whole ones. Walls
and what is painted on them, a step to four apart, then swap from pixel to pixel: each
object's matrix was rounded, and its depths with it. What a perspective projection draws is
at `a + b / w`, `a` and `b` the same for a whole scene, so the vertex shader takes the depth
from `w` alone, in one multiplication and two subtractions (`vertex.glsl`).

- `nv2a_vk_projection.c` finds `a` and `b`: it runs the title's own transform, the program or
  the fixed function, in double on a few made-up points, for at most 16 draws a frame. Those
  of one scene are averaged, by how near the eye each object's origin is. Up to four are
  kept, the same for all of a frame, or the passes over one surface would differ.
- The one nearest the title's own depth is taken, if it is within eight of a float's steps.
  Else (2D, an orthographic shadow map, a projection just met) the title's is.
- A wall placed by the world's origin, thousands away, is off by more: 30 steps and up. Some
  corners of a sign then had the one depth and some the other, and its letters sank into it.
  So a draw's first vertex says how far that is, and the limit grows with it. Not one limit for
  the scene: an object with an origin of its own may be meant to be a little nearer.
- A depth within the near and far planes stays there: a HUD drawn on the near plane is
  otherwise cut away.
- A polygon offset's units are added there too, in steps of the title's depth, as a console
  does; its factor is Vulkan's. On a float depth, or on one side only, both are Vulkan's.
- Not for a w-buffer, lines or points.

Until 2026-12-30 depth was worked out in double and interpolated in the fragment shader, a
setting. That was right for every pixel, but took as long as the rest of a frame, and no
phone's GPU could do it. In 64 captured frames at 3x, 14,011 pixels differed from it with
neither, 8,355 with this, of which 1,399 and 39 lay in patches of 3x3 or more; what is left
is single pixels.

## Settings

`src/nv2a_vk/nv2a_vk_settings.c`: scale, antialiasing, cut-outs, anisotropy,
the picture's aspect ratio, the console's widescreen setting, the window's filter
and vsync, fullscreen, and the performance panel's mode, in the `[video]` section
of `settings.ini` beside the executable (`src/platform/xr_settings.h`, which keeps
the sound, input and mouse settings in their own sections; lines it does not know
are kept). Only what was chosen is written, and the defaults: with no such
section yet, and after the menu's Defaults, a scale of 3, FXAA and an anisotropy of 16,
the rest as built in. A section without one of them leaves it as built in (1, off, the
title's). A setting's environment variable takes the file's words, nothing else
(another is reported once and ignored), and
wins over the file; what is chosen while the title runs wins over both, and is
saved. Tools and tests, which call
`nv2a_vk_init()` themselves, read none; scripted runs set `RECOMP_SETTINGS=0`.
Both have what is built in, not those defaults.
Widescreen is what the title is told when it starts, so it is the next start's.
It is on unless chosen off (with no file too); `RECOMP_VIDEO_WIDESCREEN=off` gives 4:3
for one run.

- **Anisotropy** is the title's, or at least the chosen one for a texture with
  mip levels, linear in and between texels, whose levels the title does not
  clamp to the first. What is nearest (text, pixel art, depths) stays so.
- **The menus** (`nv2a_vk_menu.cpp`, in a build with `XBOXRECOMP_IMGUI`): the
  settings, Basic and Advanced, with Esc or a pad's Back held for
  `RECOMP_PAD_MENU_MS`; and the developer options, Glitches, DSP, Rumble and Frames (the
  frame rate override and frame capture), with F1 or from the Advanced tab. Nothing in those is saved: it lasts until
  the title ends or starts itself again. Esc shuts either, F1 its own. One is open at a time,
  drawn in the panel's Dear ImGui context, by the thread that presents. The
  window's thread hands it the messages (`xbox_FramebufferWindowOnInput()`); the
  title sees no key, mouse or pad while the settings are open, and no mouse with the
  developer options, which take nothing else (`xbox_InputSetOverlay()`): the game
  can be played beside it.
- **The settings are a sheet down the left side** (`sheet()`), the same on every platform and
  for every input, so that the game stays in view: the tabs, one column of rows (`setting()`),
  what the chosen row is for, buttons for the defaults, the developer options and Quit
  game, and what a pad or the keyboard does. Those hints are for what was used last,
  a pad or the keyboard; a finger has none, unless there is a pad, whose they are then
  (`hints_for()`; on Android `xbox_AndroidPadThere()`). The pads are polled (`xbox_InputMenuPad()`): D-pad or left
  stick to move and to change a value, A for the next one or to press a button, the bumpers (Q, E)
  for the tabs, B to go back. The defaults and Quit game ask first (`question()`). A finger that moves scrolls the rows and presses none. A `*` is an environment
  variable that is set.
- **A change is made at once.** Internal resolution, antialiasing and vsync, which the picture
  stops for, wait half a second after the last press, or until another row, another tab
  or the menu's end (`settle()`).
- **How it is opened** is said at the bottom of the picture for six seconds
  (`nv2a_vk_menu_hint()`): for a pad at the first button pressed on one, for the
  keyboard at the first key, once a run each, until the menu was opened that way
  (`menu_opened` in `settings.ini`). Not with `RECOMP_SETTINGS=0`. While Back is
  held, from a third of `RECOMP_PAD_MENU_MS` on, a bar there shows how far it is.
  A button pressed on a pad without the focus, which nobody gets
  (`src/input/input_focus.h`), is answered there too.
- **Text** is 14 pixels high whatever the window's size, and more only on displays
  higher than 1440: the menu and the panel cover a part of the picture. The settings' is a
  quarter larger. On a handheld (Android, and under gamescope, SteamOS's gaming mode) a row of
  the settings is as high as a finger needs, 48 dp, of which the screen holds 10 to 18
  (`finger_rows()`; 13 under gamescope, which does not say how large its screen is), and the
  panel's text is a share of the screen's height. Beside the settings it is no wider
  than what they leave.
- **On Android** the system's Back, as Esc, opens and closes the settings
  (`host_window_android.c`), a touch is the mouse with its left button, and with frame
  capture on and no menu a touch is F8. The menus have the same tabs and rows; Fullscreen's is
  gray. The defaults are as built in: 1x, no smoothing, the title's
  anisotropy.

`tests/nv2a_vk` does all of it, the menu by key and mouse messages, in a window
off the screen.

## The window

`src/nv2a_vk/nv2a_vk_present.c`, the only way these pictures are shown, on
Windows. A host or a card that cannot leaves the CPU rasteriser to draw; the
tools and the tests draw without a window.

- **Display scaling** (`src/platform/win_dpi.h`): the process says it handles it before
  a window is made, so the swap chain has the screen's own pixels at any scaling.
  Otherwise Windows gives a 4K screen at 200% as 1920x1080 and stretches the result.
- **The flip** records a copy of the surface into one of six images on the card.
  A picture no surface holds is uploaded from guest memory. With `never` and
  `touch` the flip goes on ([6b](#step-6b-as-built)); with `always` it copies
  everything drawn back to guest memory and waits for the GPU.
- **Only Vulkan shows pictures.** The flip answers nothing: the window is
  this back end's from its start, so the host's window never draws a frame
  from guest memory, in any copy-back mode, before the swap chain is ready
  too. Tools and tests have no window; they ask for the pixels with
  `nv2a_vk_store()` (`sync`), or read the card (`nv2a-replay --full`).
- **A thread** waits for the vblank the flip will be held until (`Nv2aPresent`'s
  `due`), then copies the image into the window's swap chain, in its aspect ratio
  and centred, and presents it. Flips are not evenly spaced, as the executor
  reaches them ahead of the hold; what is shown is. A flip that is late is shown
  at once, and with no vblanks or no pacing, all are.
- **The aspect ratio** (`RECOMP_NV2A_VK_ASPECT=auto|4:3|16:9`, or
  `nv2a_vk_aspect()` at any time): `auto` is 16:9 when the title set a widescreen
  display mode (`xbox_DisplayIsWide()`), else 4:3. Direct3D 8's mode tables hold
  each mode twice, with bit 28 for the widescreen one (seen in six titles'
  executables; in one, set when the console's setting is on). Movies are
  stretched to it as on the console. `RECOMP_PRESENT_FILTER=point` scales the
  picture to the window without filtering.
- **On Android** the swap chain's images are only as large as the picture needs
  (`nv2a_vk_present_size()`), half the screen at least, and the system enlarges them.
  Filling 2560x1600 kept a Mali-G68 at its top clock: a race at 2x ran at 48-57 fps, and
  at 52-60 without. The images are made again when the picture's size changes.
  `RECOMP_PRESENT_SIZE=window` fills the screen, as `RECOMP_PRESENT_FILTER=point` does.
- **Drawn, not copied, on Android** (`nv2a_vk_window_draw.c`): one draw scales the picture
  and looks its colours up in the display palette, in a pass that also clears the bars and
  holds the panel. Elsewhere those are a compute pass, a clear, a blit and a pass for the
  panel, which a phone's GPU pays for in memory traffic. Two things differ: the palette comes
  after the scaling, and after the edge smoothing. `RECOMP_PRESENT_DRAW=1` does it on any
  card, `=0` turns it off. Its barriers name the compute stage too: relying on the
  smoothing's own barriers, to and from the transfer stage, a Mali-G68 showed blocks of the
  next picture in this one.
- **Post-process antialiasing** (`RECOMP_PRESENT_SMOOTHING=fxaa|smaa`, off by default;
  `nv2a_vk_smooth.c`): FXAA 3.11, one compute pass, or SMAA 1x, three, over the
  finished picture at the size it was drawn, after the display palette and before it
  is fitted to the window. Text and menus are in that picture and are smoothed too;
  the video overlay is not. It works with any scale and antialiasing, and
  needs no shaders but its own one or three, made at its first picture. It has only the
  finished pixels: what is thinner than one still breaks up and shimmers, which MSAA
  mends. SMAA leaves text closer to what it was than FXAA does. At 1280x960 on an RTX
  3080: FXAA 0.04 ms, SMAA 0.09 ms; on an RX 480, 0.09 and 0.29.
- **Its queue** is the card's second graphics queue, so the executor never waits
  for the display; with one queue, a lock.
- **Vsync** is `RECOMP_PRESENT_VSYNC`, `on` or `off`. On, the default, is Vulkan's fifo:
  each picture at a refresh of its own, so a slower display has the thread wait and
  pictures passed over. Off is `immediate`: all at once, torn; where the system has none,
  `mailbox`, the newest at each refresh, else fifo. Changing it makes the swap chain again,
  as a new size does, and nothing is submitted meanwhile: AMD's Windows driver frees the
  old images inside `vkCreateSwapchainKHR` once the card is idle, and with the queue kept
  full that froze the picture for up to 45 s (RX 480, 2026-12-30).
- **Until the swap chain is ready** the window shows nothing: the presenter
  claims it when it starts, before any frame
  (`xbox_FramebufferWindowSetExternal(3)`), and the host's window then draws
  none of the title's memory. If Vulkan cannot use it, or the card is lost
  later, that is said and the process ends. A window closed with
  `RECOMP_CLOSE_KEEPS_RUNNING=1` only ends the pictures.
- **A lost surface** (`VK_ERROR_SURFACE_LOST_KHR`) is made again with its swap
  chain, tried at every look until it succeeds, and the last picture is shown again. It
  is said in the log.
- **The performance panel** ([below](#the-panel)) is drawn over the picture by the
  same thread. It is drawn again twice a second when no
  picture comes, and at once when F10 changes it.
- **The video overlay** (PVIDEO): while there is one, the picture is copied to
  host memory at 640x480, the window's code draws the overlay over it, and that is
  shown (bit 1 of `SetExternal(3)`). The thread looks for its frames every 8 ms, so it
  needs none of the title's pictures. It costs the thread a wait for the GPU and
  the executor nothing. A 5:6:5 picture's colour key may be off by one.
  Tested with a made-up overlay only.

Presenting is a host service upstream (above); this stays an option of the fork.

Burnout 3's intro and menus, 24 s, muted, windowed, 144 Hz display, time between
presents as RTSS measures it (2026-11-23):

| | median | 1st - 99th percentile | within 1 ms of 16.67 | over 25 ms |
|---|---|---|---|---|
| D3D11, each picture once | 16.62 | 1.66 - 32.19 | 19% | 204 of 1430 |
| Vulkan | 16.68 | 15.38 - 17.87 | 95% | 0 of 1440 |

`nv2a-vk-draw-test present` (`nv2a-vk-present` in ctest) opens a window and reads
back what it is given: size, bars, aspect ratios, formats, the video overlay,
overload, resizing, minimising, the wait for the vblank, a closed window and,
with `XBOXRECOMP_IMGUI`, the panel.

## Where a frame's time goes

`nv2a_perf.h`, part of the executor, so it needs no Vulkan. A frame is from one
flip to the next, as the thread that carries out the title's commands reaches
them; the wait at a flip for the title to complete it (`FLIP_STALL`) is at the
start of a frame.

| In the `[PERF]` line | Is |
|---|---|
| work | that thread busy, split into commands, draws, vertices and textures |
| beside it | memory checks: comparing or hashing guest memory, to see whether the title wrote to a surface, a texture or a depth buffer; uploads: what it wrote put on the card again; submits: handing the GPU its work. Up to 2026-12-29 they were counted in the work |
| once only | pipelines and textures made: not for every frame to do |
| waits | for the title to send more, for the held flip, for the GPU, copying back (with the wait for the GPU to have drawn what is copied, not counted again under the GPU), for the title's interrupt to answer a software method |
| gpu | the card busy, by its own clock, not a part of the above; and how much of it went to the window: scaling, edge smoothing, the panel and the menu |

Work, what is beside it, once only and waits add up to the frame, to the clock's precision: they
are timed, each without what happens inside it. The split of the work is not
timed, since it changes thousands of times a frame: the code stores where it is
and a thread looks every half millisecond.

Which one limits the frame rate: the title if the thread mostly waits for it,
the GPU if it waits for that, the pacing if it waits for the flip, else the
work. The title works while this thread does, so the wait for it is not the time
it takes.

With it off, a pass over the captured frame takes 0.35 ms less than before (14.3
against 14.7, two frames), because the clock is no longer read at each draw. On,
it costs nothing that shows (14.3). The same picture, byte for byte.

A frame may be several submissions, for visibility tests. Each has its own two
timestamps; before, a frame was timed from its first to its last command, with
the time between two submissions. The window's come from the presenting thread, for the
frame whose picture it shows. The two queues can overlap, so the busy stretches of both
go into one list and a moment counts once, for the one told of first. A picture shown
again, with the title stopped, is no frame's.

Not done: the software rasteriser's work is under "draws" whole, and a
title that spins, waiting, is not told from one that works.

### The panel

`nv2a_vk_panel.cpp`: the same numbers over the picture in the [Vulkan
window](#the-window). F10 goes from off to a line, the first graph, and all four
graphs; `RECOMP_NV2A_VK_PANEL` starts in one. The log does not need it, nor it the log.

It is drawn with Dear ImGui, which the toolkit does not carry:
`-DXBOXRECOMP_IMGUI=<its folder>` (1.92 or later; tried with 1.93.0) builds it,
on Windows, and the project must have C++ enabled. The thread that presents does
all of it, so it costs the renderer a copy of the kept frames, locked, at each
picture.

| | |
|---|---|
| FRAME TIME | a line, the time between pictures handed to the window: level when the pace is even, a peak for a late one, a dip for one too many. |
| CPU / GPU TIME | the render thread (work and what is beside it, once only, copying back) and the GPU, the window's part too. They work at the same time: the one over the line is what makes the frame late. The numbers are the average of two seconds, and below them what the render thread's went to; what is missing from its total is under STALLS. A third line is [the thread that makes the Vulkan calls](nv2a-vulkan-thread.md), where it is on: "submits" is then its work. The GPU's clock may be low when it has little to do (phones and tablets): its time then says little of what it could do |
| LATE FRAMES | a bar for each late frame, as high as it was late, in the colour of [what was to blame](#which-step-made-a-frame-late); how many of each, and the last one in words |
| STALLS | one side had to stop for the other, or for something made in the middle of a frame: copying back, waiting for the GPU, shader compiles, new textures, waiting for the Vulkan thread. Empty is good. It has the frames that were on time all the same, too. A bar a frame, one stall on the other, up to half the target; the numbers are the most in a frame shown |

They share their time, a frame to a pixel (5.6 s at 60 fps): under a peak of the
first is its cause. The late frames are four frames behind, a gap at the right: the
card's time and the window's come later. A picture sent again or never shown moves the
first by a pixel against the others.

The rate is that of the title's pictures in the window (`nv2a_perf_shown`), which
are more even than the flips; "dropped 2" is two frames never shown.
The line, the jitter and the hitches are those of every picture handed
over (`nv2a_perf_sent`), an old one sent again too: it takes a refresh from the
title's next. With the menu's extra pictures of before b6e5f829 put back, the
times between the title's own hardly showed it (jitter 0.4 ms, then 0.65), those
between all did (0.4, then 6). It is the time of handing over, not of being on the
screen. The other graphs are of the executor's frames, from one flip to the next.
At the same time, RTSS and the panel agree:
15.8 - 17.5 ms (1st - 99th percentile) against 15.2 - 18.1 (least and most).

"limit" is what keeps frames from coming faster: with three or more late in two
seconds, what most of them are blamed on; else pacing if flips are held over
5% of the time, else GPU readback if it takes over 10%, else the GPU if it is waited
for that long, else the Vulkan thread, else the game if one of them is waited for that
long, else the render thread.

### Which step made a frame late

`nv2a_late.h`. A frame here goes from one flip's completion to the next. One that
misses its vblank by a little waits for the whole next one, so most of a late frame
can be waiting, and a sum of where its time went says "pacing". Blamed instead is the
step furthest over what it takes in the frames that were in time (the middle one of
the last 120), and a second one if it is over by 40% of that. If none is over by a
millisecond the frame was no slower than usual, there is no room: then the longest.

| Blamed | Steps |
|---|---|
| game | the render thread out of work: the title's code runs, or all its threads wait; or a software method waits for its interrupt |
| disk | the same, a thread of the title's in a file call |
| render | the render thread's own work |
| loading | shader compile, texture load, GPU readback |
| GPU | the render thread waits for the card; or the card alone took 1.25 frames |
| flip | ready 0.5 ms or more before its vblank and completed after it, split into our vblank late, the title's routine late (its code held the interrupt up), the routine itself, the render thread's waking |
| Vulkan | the render thread waits for the thread that makes the Vulkan calls; or that one came to the frame's picture half a frame later than usual |
| window | in time so far, and the presenting thread took half a frame longer than usual |
| stopped | the title's thread or the render thread should run and got under a tenth of the processor: other programs, or a lock |

A frame is late at 1.5 times its target, which is what a quarter of the last 60 stay
under, in whole vblanks. A title that goes from 60 to 30 pictures a second is called
late for about a second and a half.

The title's time is split by looks each half millisecond at the one guest CPU
(`xbox_CpuLook`), without a lock. While files are written each look also has the next
loop's end in the title's code say where it is, an address of the title's: a title that
spins shows the same one all the time. Not told: what happens after a picture is handed to the window.
"stopped" is not told under Wine, whose thread cycles are not the processor's.

`RECOMP_LATE_LOG=1`, or "Late frame log" in F1's Frames tab, writes a text file for
each stretch with late frames into `late-frames` beside the executable: from 5 s
before the first to 2 s after the last, 12 s at most, every frame's steps and what
both threads were doing. Pause saves the last 10 s whether or not anything was late.
All is kept in memory and written 2 s later by a thread of its own. The newest 60 are
kept, and every marked one.

### Tested

`tests/nv2a_late`: one step too long at a time, and who is blamed. `tests/nv2a_perf`: with a clock set by hand. `tests/nv2a_vk`: that the GPU's time
reaches the right frame, all submissions of it, and what is made, copied and
waited for; and, in its window, that each picture shown is told, and the panel's
lines and bars.

## Measured

### On the CPU

A capture of two frames of a Burnout 3 race start (2026-11-23, replayed
offline on an idle 16-thread host, best of six passes, per frame):

| | ms | Runs on |
|---|---|---|
| Walk and state | 4.2 | one thread |
| Vertex transform | 23.6 | one thread |
| Triangle setup and fill | 152 | the worker pool |
| Total | 180 | |

1266 batches, 129,000 vertices. Fill is 85% of the frame, so step 3 comes
before step 5 as planned; but with the transform still on one CPU thread a
frame takes 28 ms before any Vulkan work, so step 5 is what reaches 60 fps.
One spot: other scenes will differ.

The replayed frame looks like the Direct3D-level renderer's picture of the same
moment, apart from thin wires, green traffic lights and some car and railing
detail. The wires are its line batches, which the CPU rasteriser does not draw
and the Vulkan one does; the car is probably the culled faces and the
reflection below; the rest is not explained. The frame uses no stencil,
polygon offset or reports, culls about half its batches, renders to six 128x128
swizzled targets (probably the faces of the cube map it samples) and to 320x240 and 64x32
ones, and samples DXT1, DXT4/5, P8, 5:6:5 linear and cube textures.

### On Vulkan

The same capture and host, an RTX 3080, per frame, CPU and GPU one after the
other:

| | ms |
|---|---|
| Total (best pass) | 41 |
| of it: vertex transform | 23.8 |
| copying surfaces back, with the wait for the GPU | 8.0 |
| textures (hashing 9.4 MB, decoding 3.5 MB) | 1.8 |

The GPU is waited for 16 times a frame and 21 surfaces are copied back, 14 of
them before the flip: the six cube faces, the reduced and blended copies of
the picture, each sampled right after it is drawn. 12.6 surfaces are uploaded
again and 7.1 textures decoded. The first pass takes 767 ms, most of it
creating pipelines.

The picture differs from the CPU's in the lines, the culled faces, the car's
bump-mapped reflection, interpolation with perspective of fog and colours, and
texture levels: one sign's texture fades out in its smaller levels, and the
CPU samples level 0 only. With level 0 forced and those set aside, what is
left is sub-texel edges (mean difference 2.5 of 255).

Live (Burnout 3, windowed, muted, 2026-11-23): 60 fps in the menus, 21-22 fps
in the first seconds of a race.

The Direct3D-level renderer at the same race start (same host and toolkit
commit, flip pacing and host vsync off, 1x, no anti-aliasing, 4:3, anisotropy
as the title asks, one run, frames counted each second): 123 fps over the
first 9 s, about 110 in the first three; 137 over the next 30 s of driving,
two crashes included. The target at that spot is about 8-9 ms a frame,
against 45 live on Vulkan now. The run also wrote the renderer's small
thumbnails. Dense traffic and longer crashes are not measured yet.

For step 4: the mid-frame copies cost more in stalls than in copying. Sampling
a drawn surface without leaving the GPU would remove most of the 16 waits.

With step 5, the same capture, best of 12 passes:

| | Vertices on the CPU | on the GPU |
|---|---|---|
| A frame, ms | 41-42 | 15.6-15.9 |
| of it: vertex transform | about 24 | 0 |
| copying vertices, programs and constants | | 0.4 |

1244 of the 1266 batches run on the GPU; 2.5 MB of vertices are copied where 16
were written. The GPU's own clock says 3.3 to 4.4 ms a frame.

Live, the same menu presses as above (2026-11-23, windowed, muted, paced,
statistics on): 43 to 45 fps over 50 s of driving, against 21-22. The GPU ran at
360-465 MHz and needed 6 to 7.5 ms there; it waits for the CPU and the CPU for
it, so neither figure is a limit.

With 6a, the same capture, best of 40 passes of both builds in turn:

| | Step 5 | 6a |
|---|---|---|
| A frame, ms | 15.9-16.2 | 11.4-11.5 |
| Waits for the GPU | 14 to 16 | 1 |
| Surfaces copied back before the flip | 14 | 0 |

(The waits and copies of step 5 are step 3's, which it did not change.) In a
frame 98 texture stages sample a drawn surface, for 12 rearrangements and 6
copies. Of the 11.5 ms, 3 are the one wait for the GPU and 1.3 the copying of
13 surfaces after it. The GPU's own clock says 2.8 ms.

The picture differs from step 5's in 24540 pixels, 24497 of them by 1 of 255 and
none by more than 4. By way of guest memory, 110 differ, the same 43 of them
by more than 1: those come from the formats, the others from sampling 5:6:5 as
it is instead of expanded to bytes.

Live, as above: 59 fps, which is the pacing (60), where step 5 had 43 to 45.
For a few seconds in one place it was 30, not looked into; with 6b's `never`
that was not seen again.

With 6b, the same capture, 100 passes, the mean (a pass no longer ends with the
GPU's work):

| | ms a frame |
|---|---|
| `always` | 12.7 |
| `never`, 1 frame in flight | 11.3 |
| `never`, 2 | 8.1 |
| `never`, 3 | 8.1 |

The picture is the same, pixel for pixel. With two frames the GPU is never
waited for: the CPU's 8 ms are the limit, the GPU's clock says 2.8.

Live, as above, `never`: 59 fps paced, and about 120 without pacing
(`RECOMP_FLIP_PACING=0`, a switch since removed), where the Direct3D-level renderer ran at 123 to 137
at a race start. Not the same second of the race: the two were not driven alike.

With 6c, the same capture, four runs of 100 passes of each mode in turn (the
replay's memory is mapped twice since, so that pages can be guarded):

| | ms a frame, mean | Copied back, a frame |
|---|---|---|
| `always` | 11.6 to 11.9 | 13 |
| `never` | 7.4 to 7.8 | 0 |
| `touch` | 7.2 to 7.4, one run 8.1 | 0.5 |

The half a surface is the replay itself, which puts a surface's bytes into
memory at the start of each pass. The picture is the same, pixel for pixel.

Live, `touch`: in three scripted runs, some eight minutes with the menus and a
race start among them, the title touched none of its pictures. (Frame dumps find
the way through the menus, and what a dump has copied back may be read unseen.)
In the race, without dumps, nothing was copied back or waited for. 59 fps paced. Without pacing 118, within half a frame, for half a
minute: that flat it is some other limit, not this renderer's speed, and so may
the 120 above be.

Played by hand, `touch`, about seven minutes: no touch, nothing copied back, no
wait but for the flip's, 60 fps paced with less only where it loads.

With step 7, a little over two minutes of racing in a window: up to one report a
frame, when the sun is in view, and the sun's visible fraction, 0 in every frame
before, between 0 and 0.9. Three reports in ten are submitted before the flip.
No flushes, 60 fps paced. The capture takes as long as before.

With step 8 so far, the same capture, milliseconds for a pass (two frames),
unlogged:

| | Best | Mean |
|---|---|---|
| Before logic operations | 7.6 | 7.95 |
| With all that was left out | 7.8 | 8.08 |
| Runs of indices | 7.25 | 7.5 |
| The faster hash | 6.2 | 6.5 |
| Larger pictures, at 1 | 6.1 | 6.35 |
| at 2 | 9.1 | |
| at 3 | 14.4 | |
| at 4 | 21.8 | |

The last four steps at 1 have the same picture, pixel for pixel.

Live it does not show: at a car standing still, unpaced, 232.6 fps against 230.8
before (one run each, other programs busy). There the title's own thread is the
limit: 98% of a core, about a quarter of it in the exceptions that carry its
writes to the audio registers, while the thread that draws sleeps 13% of the
time. The larger pictures have been looked at from the replay, not in the window.

A pass is timed without what goes before it, the capture's memory put back, while
the GPU still works on the pass before. So where the GPU is the limit these times
are too low.

Antialiased, a capture of the idle spot in widescreen (2026-11-24), the GPU's own
milliseconds for a frame (`RECOMP_NV2A_VK_STATS`, RTX 3080, specialised):

| Scale | Off | MSAA 4x, `sharp` | `sample` | MSAA 8x, `sharp` | `sample` | SSAA 2x | SSAA 4x | SSAA 8x |
|---|---|---|---|---|---|---|---|---|
| 1 (640x480) | 1.4 | 1.4 | 1.4 | 1.4 | 1.4 | 1.4 | 1.4 | 1.4 |
| 2 (1280x960) | 1.5 | 1.5 | 1.5 | 1.6 | 1.6 | 1.5 | 1.6 | 1.6 |
| 3 (1920x1440) | 1.5 | 1.6 | 1.6 | 1.8 | 1.8 | 1.6 | 1.8 | 2.0 |
| 4 (2560x1920) | 1.6 | 1.8 | 1.8 | 2.0 | 2.1 | 1.8 | 2.0 | 2.6 |

How it got there, at 4:

| | Off | SSAA 4x | SSAA 8x |
|---|---|---|---|
| The registers an array | 18.9 | 37 | 61 |
| No array: what draws until the rest is compiled | 5.7 | 10.6 | 16 |
| Specialised | 1.6 | 2.0 | 2.6 |

Live at that spot, unpaced, at 4 with SSAA 8x, 16x anisotropy and widescreen:
227 to 231 fps with 2.7 ms of GPU, where the Direct3D-level renderer does 129 with
the same settings (one run each). The title's own thread is the limit. At 1 it
hid all of this: compare at high settings too.

## Costs on the executor's thread (2026-12)

A review of the renderer for speed named six costs. They were measured and one
fix was tried, without a gain to show for it; another has landed since (below).

### Findings

| | Where | Cost |
|---|---|---|
| 1 | `texture_for`, `part_update` | every sampled texture is hashed again once a frame |
| 2 | `touched` | a touch of any guarded page has every texture hashed again |
| 3 | `texture_for` | the depth buffers and surfaces are walked for every textured stage of every draw, before the cache lookup |
| 4 | `nv2a_vk_pipeline_for` | the shortcut compares the whole `GpuDraw`, so state that chooses no pipeline misses it |
| 5 | `surface_memory`, `unchanged` | without page guards, each switch of render target compares the whole surface with guest memory |
| 6 | `stream`, `draw_open` | a full stream buffer waits for every frame in flight |

### Measured

Recorded routes in four titles (Burnout 3, Burnout Revenge and OutRun 2 in a
race, copy-back `never`; Fable in game, `touch`), timed with `__rdtsc()`
probes under `RECOMP_NV2A_VK_STATS` (80613a2f, local branch `nv2a-vk-probes`).
The executor worked 3.5 to 8.7 ms a frame (`RECOMP_PERF_LOG`), and every spot
held its paced rate. Milliseconds a frame, the probes' own time included:

| | Burnout 3 | Revenge | OutRun 2 | Fable | What it found |
|---|---|---|---|---|---|
| 1 | 0.28 | 0.21 | 0.26 | 0.31 | 95 to 241 textures, 4.4 to 5.8 MB, none changed |
| 2 | 0 | 0 | 0 | 0 | only on Fable's loading screens, about 0.01 |
| 3 | 0.25 | 0.20 | 0.20 | 0.19 | 1,000 to 1,800 calls, 820 to 1,130 of them plain cache hits |
| 4 | 0.13 | 0.08 | 0.11 | 0.25 | 65 to 85% of draws miss, most of those find the same pipeline |
| 5 | 0.19 | 0.21 | 0.31 (to 0.68) | - | 9 to 17 compares, 3.9 to 6.7 MB, none changed |
| 6 | - | - | - | - | never filled; Fable's flushes were readbacks while loading |

Not measured: other titles, a title that often touches drawn pages, a scene
that fills the stream buffer.

What a fix would have to solve:

- 1: knowing which pages the title wrote.
- 5: comparing once a frame would miss what the title writes into a surface
  between two switches of one frame.

### Tried: 3

`texture_for` called `texture_drawn`, `title_owns` and `store_range` only for a
texture overlapping the range from the lowest surface to the highest
(`g.drawn_lo`, `g.drawn_hi`), and `texture_depth` returned early outside the
lowest and highest depth buffer.

Burnout 3's race, one run each without the probes: 3.86 to 3.95 ms of work a
frame with it, 3.83 to 3.93 without. No change, so it was dropped. How many
calls it skipped was not counted, so this does not tell a skip that saves
nothing from one that was seldom taken.

### Done since: part of 3, with a coverage map

`covered` tells from a count of surfaces per 64 KB of guest addresses whether a
texture may lie on any, and `texture_for` skips those three calls when it lies
on none. Burnout Revenge's split screen on an RX 480 and an i7-4790: textures
2.05 -> 1.45 ms a frame. The walk of the depth buffers stays.

### Done since: 1 and 5, by noting the title's writes

`src/kernel/guest_writes.[ch]` makes the pages of what was compared or hashed
read-only, in both views of the contiguous window. The first write to one faults;
the handler notes it, opens the page and the write goes on, waiting for nobody.
`memory_hash` and `memory_same` look again only at what a page of was written to
since. A page written to again and again stays open, and so is looked at each
time, for some 64 frames (`HOT`, `COOL`).

- `RECOMP_NV2A_VK_WRITTEN`: `1` on, `0` off, `check` looks all the same and says
  `WRITTEN: a write to ... was not noted` for a change without a fault. On by
  default.
- Copy-back `never` and `always`. `touch` protects the same pages itself.
- The renderer's own writes to guest memory go through the watched view and are
  noted like the title's. A system call that writes to guest memory needs
  `guest_guard_access` before it, as for `touch`. The pages can be made read-only
  again before the call is done: `xbox_NtReadFile` then reads the rest into a
  buffer of its own and copies it (`tests/kernel_guest_writes`).
- Off Windows the title's SIGSEGV handler has to call `xbox_PosixMmioFault`.
- Memory outside the contiguous window is hashed as before, and so is all of it
  where the system's pages are not 4 KB.

`tests/nv2a_vk` runs what the CPU writes and the random operations with it too
(`nv2a-vk-written.*`).

The memory checks of a frame, off and on, ms; recorded routes, one run each, copy-back
`never`:

| | Off | On |
|---|---|---|
| Windows, RTX 3080, ten titles | 0.29 to 1.02 | 0.00 to 0.38 |
| Proton, i7-4790 and RX 480, the same ten | 0.71 to 2.50 | 0.00 to 0.89 |

With `check` no write was missed in them. Open: one title, whose own threads wait for
each other in loops, missed 6 to 9 vblanks a run with this and the thread of
`nv2a-vulkan-thread.md` on, 5 to 7 with both off (five runs each); why is not known.

On a Galaxy Tab S9 FE+ (Mali-G68), 43 seconds of the same race at scale 1:

| | on, four runs | off, two runs |
|---|---|---|
| Memory checks, ms a frame | 0.62 to 0.64 | 2.91, 2.92 |
| Render thread, ms a frame | 11.2 to 11.9 | 13.7, 14.1 |
| Frames per second | 56.9 to 59.4 | 54.6, 56.4 |

Part of the gain goes back into the work, which then finds less of the memory in
the caches (a guess: not measured). Two runs of each, the mean:

| | Checks, on / off | Render thread, on / off |
|---|---|---|
| another title, same tablet | 0.78 / 2.08 | 9.2 / 10.0 |
| the first title, Adreno 740 | 0.40 / 1.78 | 10.0 / 10.6 |

7 to 10 pages a frame were written to first in the race, 40 to 77 in other
scenes. `check` found no write that was not noted in the whole demo loop.

## Deferred

Title-side hooks that depend on Direct3D calls (widescreen for a title that has
none, HUD placement) need a pushbuffer-level replacement. That comes much later, with the
enhancements of step 8.
