# This fork

[sp00nznet/xboxrecomp](https://github.com/sp00nznet/xboxrecomp) with the
changes its recompiled games need. Since 2026-12-10 it no longer follows
upstream's releases: `main` stands on upstream v0.18.0, takes later
upstream commits one at a time, by choice, and keeps its own versions of
what upstream merged from it. This file is fork-only and never goes
upstream.

## Branches

| Branch | What it is |
|---|---|
| `main` | Upstream v0.18.0 (37b61d58), then the upstream commits picked since (below), then ours. The games pin commits on it (`TOOLKIT_COMMIT`). Rebuilt 2026-12-10 this way: tip before, tag `integration-2026-12-10`; the same tree squashed, tag `integration-2026-12-10-squashed`. Rebuilt 2026-11-28 from v0.18.0 before that (tag `integration-2026-11-28`). Called `integration` until 2027-01-01. |
| `integration` | The old name of `main`, left where it was on 2027-01-01 for build instructions that still clone it. Nothing is committed here. |
| `pr/<name>` | One upstream pull request each, cut from upstream's `main` (`origin/main` in a clone whose `origin` is upstream), often with a test our commit lacks. Rebased and force-pushed freely. |
| `integration-<date or version>` (tags) | This branch's tip before each rewrite made while it was called `integration` (a later one would be `main-<date>`), so a game pinned to an older commit can still fetch it. |

## Working rules

- New work starts on `main` (or a topic branch from it),
  where the games can test it. One concern per commit, so it cherry-picks
  cleanly onto a `pr/<name>` branch from upstream's `main`.
- Upstream is not merged as a whole. Each later upstream commit is read
  on its own, and one worth having is cherry-picked with `-x` onto
  `main` (or ported by hand when it does not apply, saying so in
  its message). The picked list below records it.
  `tools/fork/rebuild-integration.sh`, which rebased onto upstream's
  `main`, is retired.
- Before force-pushing a rewritten branch, push its tag: older pins must
  stay reachable on GitHub.
- Run `python tools/fork/test-all.py`, from any shell, once before each
  push of this branch, not after every commit (1 to 2.5 minutes, 10 the
  first time; needs `pip install pytest pytest-xdist`). It builds with
  llvm-mingw, as the games are; `--msvc` is the second opinion, and what a
  pull request upstream needs. It runs every
  test project and pytest, not only the two the root build covers. A renderer or kernel call a test does not
  stub breaks only that test's link, and nothing else notices.
- Games pin a commit on `main` (or the tip of a branch under "Work in
  flight" that says so). This file changes in ordinary commits, after the
  commits it lists; one that changes only this file needs no re-pin.
- Nothing published on `main` is amended or force-pushed, except a
  rewrite whose old tip was tagged and pushed first.
- Keep the tables below current: a row per commit, updated when a PR
  opens, merges or closes. A commit of ours that upstream merges keeps its
  row: this branch keeps its own version.

## Picked from upstream

On v0.18.0, picked 2026-12-10 from v0.19.0 with `git cherry-pick -x` (each
message names its upstream commit), in upstream's order.

| Commit | Upstream | PR | Change |
|---|---|---|---|
| 5c468071 | 9a7f1fd8 | #356 | apu: user-interactive QoS for the frame thread on macOS |
| e9a734c4 | 7b0dec4b | #356 | apu/sdl2: keep the device paused until the queue holds the low mark |
| 9441d3b3 | 875a825c | #387 | apu: queue front-end methods while it is trapped on an idle voice |
| f98191c0 | f6bd4aae | #387 | apu: cut a self-linked idle voice out of its list |
| a48096d0 | 25af649c | #387 | tests/apu_vp: front-end queue while trapped; self-linked idle voice |
| f0ed62e5 | fcf1dbb2 | #387 | apu: a method between the resume and the drain runs the queue first |
| 1f8336a7 | d7e46343 | #355 | nv2a: clamp interpolated depth to the zeta range |
| 02ff35b7 | 016ce712 | #355 | nv2a: clamp interpolated depth to the triangle's own range, not the zeta range |
| 0b3f3c1f | 0c1b2264 | #347 | translator: a switch table's padding does not cut its function short |
| 96b0983d | d19ff3fe | #397 | fix(recomp): keep reading a switch table past a null slot |
| 7c5902ca | e9122255 | #348 | lifter: narrow div/idiv, cwd, register xadd, and CF after rol/ror |
| b9123566 | a3505484 | #350 | lifter: lift pminub, pmaxub, pmulhuw and maskmovq on mm registers |
| f87f2d6f | 7709481b | #348 | conformance: drop #348's second recomp_unimpl |
| 9632c1ef | b4271776 | #348 | lifter: 32-bit div/idiv read the divisor once |
| eba25230 | 451a8847 | #353 | lifter: lift fninit, fnstenv/fldenv, fxsave/fxrstor and fxtract |
| e430b076 | 2271aabc | #345 | tools: link -lm after sources, and catch math macros that expand to builtins |
| 06c176f0 | 8d315f85 | #345 | tools: drop -l flags when clang targets the MSVC ABI |
| b2cc3838 | c5a3256c | #349 | conformance: run the snippet phase on a Linux host with gcc -m32 |
| 657b8247 | dc94e85d | #352 | templates: optional --toml path that emits a game.toml |
| 187aa348 | 48ac37f6 | #352 | tools/new_game: a quoted name stays valid TOML; bad arguments leave no copy |

Picked from open upstream pull requests, also with `-x`:

| Commit | Upstream | PR | Change |
|---|---|---|---|
| 316eb059 | 676a1171 | #491 (open) | apu: a 3D voice's right ear reaches the right speakers. Halo, the same 118 s before and after: bins 6 and 7 were 99.85% equal, now never |
| c1b75944 | 58a15594 | #481 (open) | apu: HRTF taps are read as sign-magnitude bytes. Replaced by 710bc928: on a console the byte is a sign, an exponent and a fraction |

Ours, made with the picks (they sit among them, before the table below):

| Commit | Change | Status |
|---|---|---|
| 4624b7cf | nv2a: clamp interpolated depth to the triangle's own range (016ce712's code) | upstream's code, from its merge b98867d6: the picked 016ce712 carries only its test |
| c793e14e | nv2a: the CPU rasteriser culls past the clip limits, or clamps to them | not sent (as a real Xbox does: `conformance/depth_title` v9 on the `depth-title` branch; tests/nv2a_clip_limits) |

Left out of v0.19.0, on purpose:

- #344 (XAudio2 6 x 512 buffers) and its comment d325a04c: every game's
  audio 21 ms later, for a crackle measured on one game in upstream's own
  presenter, before v0.18.0's per-frame pacing. Crackle here gets a fix in
  the pacer.
- #354 (CPU combiner fast paths): the games draw with the Vulkan renderer.
- #388 (vblank-ack checks, Ke shadow scans): speed only, not measured on
  these games, and it conflicts with the one guest CPU (203c3e0f).
- #383 `RECOMP_MUTE` and 825b0996: `RECOMP_AUDIO_MUTE` does it.
- #384 (F-key presses between frames): conflicts with the overlay menu.
- #389 (pad movies) and 8dfb06b2: pad scripts and routes do it.
- #351 (cmpxchg8b): b2599f84 lifts it, with xchg and the lock forms.
- Our own PRs as upstream merged them: ours are kept (status "merged in
  v0.19.0" below). Upstream's follow-ups to them: 0f3c1af9 and c57f570b
  ported by hand (8e00eb40, ee580359); 58cd0263 is moot, its mode is gone
  (d9cc71f8); b31a4eb7 stubs a test (nv2a_near_clip) not carried here.
- The release and credits commits (e71693bb, 246eab09).

## Status of each commit

Ours on top of the picks, 2026-12-10, oldest first. "Merged in v0.19.0"
was taken upstream and stays here as our own commit (upstream's copy may
differ and is not picked); "closed" was turned down; "not sent" is meant
for upstream but has no PR; "fork-only" stays here. "Applies to `main`
alone" means upstream's `main`, and was checked 2026-11-30 against v0.18.0. Squashed 2026-12-10: a
commit that folds in others names them, with their old hashes, in its
message (tag `integration-2026-12-10`). Not listed: this file's own commits.

| Commit | Change | Status |
|---|---|---|
| 551933b1 | pb_exec: transform inline and immediate batches in fixed-function mode | merged in v0.19.0 (#359, `pr/pb-exec-inline-ffp`) |
| 76f958d7 | nv2a: the CPU rasteriser reads AY8 textures | merged in v0.19.0 (#360, `pr/nv2a-ay8`) |
| b7e48d80 | vsh: a position written in part has 1 for its w | merged in v0.19.0 (#361, `pr/vsh-position-w`) |
| c06b1f97 | nv2a: emission and ambient from the vertex's colours | merged in v0.19.0 (#362, `pr/ffp-color-material`) |
| 39d300b8 | nv2a: texture matrices in the fixed function | merged in v0.19.0 (#363, `pr/ffp-texture-matrix`) |
| 6a321ff2 | nv2a: reflection, normal and sphere map coordinates in the fixed function | merged in v0.19.0 (#364, `pr/ffp-texgen`) |
| b60942f7 | pb_exec: the verbose switch is read once, not for every draw | merged in v0.19.0 (#365, `pr/pb-exec-runs`) |
| 257ca3cf | pb_exec: indices and inline vertices taken in runs | merged in v0.19.0 (#365, `pr/pb-exec-runs`) |
| 389f00d1 | kernel: read-only opens use the host cache despite no-buffering | merged in v0.19.0 (#366, `pr/read-only-host-cache`) |
| 8eea3316 | apu: only a trap writes FEDECMETH/FEDECPARAM | merged in v0.19.0 (#367, `pr/apu-fedec-trap-only`) |
| db32c3a4 | nv2a: the pushbuffer scan stops at the end of the window | merged in v0.19.0 (#368, `pr/pb-scan-window-end`) |
| 8fed7259 | nv2a: follow the ring's JUMP when the pushbuffer wraps | merged in v0.19.0 (#369, `pr/pb-scan-wrap-jump`) |
| feef0570 | nv2a: a batch below the threads' threshold counts one worker on Windows too | merged in v0.19.0 (#371, `pr/raster-last-workers`) |
| 7c30a96d | nv2a: the fixed function divides by w as D3D's programs do | merged in v0.19.0 (#372, `pr/ffp-position-rcc`) |
| 74512db0 | nv2a: the CPU rasteriser samples depth textures with the shadow compare | merged in v0.19.0 (#373, `pr/cpu-shadow-map`) |
| 4c6b6b53 | nv2a: a depth buffer read as a colour texture gives its depth words | merged in v0.19.0 (#374, `pr/depth-as-color`) |
| 27859f8a | nv2a: the CPU rasteriser applies polygon offset to filled triangles | merged in v0.19.0 (#375, `pr/cpu-poly-offset`) |
| 56cd08fd | nv2a: the CPU rasteriser interpolates colours and fog in perspective | merged in v0.19.0 (#376, `pr/persp-color`) |
| d96f3e07 | nv2a: trap software methods to the title's graphics interrupt | merged in v0.19.0 (#377, `pr/pgraph-trap`) |
| f4c6f5a5 | nv2a: a trap's wait answers the PFB flush as it appears | merged in v0.19.0 (#377, `pr/pgraph-trap`) |
| 2e3b2689 | kernel: room for 32 live worker stacks, not 8 | merged in v0.19.0 (#378, `pr/thread-stacks`) |
| fbf7fa73 | kernel: stop with a message when a worker gets no stack | merged in v0.19.0 (#378, `pr/thread-stacks`) |
| 3c3ff188 | kernel: RtlTryEnterCriticalSection takes the lock Enter and Leave use | merged in v0.19.0 (#379, `pr/cs-tryenter`; its guest-bytes half left here with that mode, d9cc71f8) |
| 26a0c42b | kernel: RECOMP_CS_WATCH traces one lock in either mode | merged in v0.19.0 (#379, `pr/cs-tryenter`; here only the host-lock mode is left, d9cc71f8) |
| a2eb4e0c | tests: the segment test takes the executor's runs | not sent (after #365 and #368, whose code it tests) |
| 0113aab7 | kernel: relaunch the process when the title launches its own XBE | not sent (applies to `main` alone) |
| 80ef0880 | nv2a: keep the pattern object's colour register in both walks | not sent (needs an earlier commit) |
| 406f5d3d | nv2a: the software GPU runs 2D image blits | not sent (needs an earlier commit) |
| 50fbd066 | kernel: D3D's software method 5 wakes its far-fence wait | not sent (check against #377 first) |
| 531208bc | nv2a: keep the colour clear value in PGRAPH 0x40186C | not sent (needs an earlier commit) |
| 35452891 | kernel: an event the title sets itself is an event | not sent (needs 50fbd066) |
| 13c662e6 | kernel: guest-bytes critical sections do not lose a wakeup | merged in v0.19.0 (#382); its code went with the guest-bytes mode, d9cc71f8 |
| 40094429 | kernel: RECOMP_VIDEO adds letterbox, 720p and 1080i to the dashboard's video flags | not sent (applies to `main` alone) |
| 8a026c10 | C++ exceptions: dispatch MSVC throws to their catch blocks | not sent (announce first, likely behind a switch) |
| 1a50e66a | kernel: memory model 2, in a file of its own (not called yet) | not sent (memory model 2; the opt-in proposal `pr/mem-model2` was dropped 2026-12-13, when model 2 became the only model, 080e5ce8 below) |
| ef206ae6 | kernel: RECOMP_MEM_MODEL=2 turns on memory model 2 | not sent (memory model 2) |
| 39501023 | tests: memory model 2 beside the classic model | not sent (memory model 2) |
| 038dadf6 | kernel: memory model 2 fills the contiguous window from the top | not sent (memory model 2) |
| 202e8dc1 | kernel: count the RAM the console would be using | not sent (memory model 2) |
| 37303df5 | kernel: under memory model 2, MmQueryStatistics reports the RAM really left | not sent (memory model 2) |
| 245b73f7 | docs: memory model 2, its design, the branch and what was played | not sent (memory model 2) |
| f22da833 | kernel: memory model 2 is the default on Windows | fork-only (memory model 2 on by default; the PR keeps it opt-in) |
| d36e7248 | kernel: [MEM] reports the most a title holds at once against the console's RAM | not sent (memory model 2) |
| 077431a9 | nv2a: back ends can take batches before transform | not sent (Vulkan renderer: talk on #306/#346 first) |
| a3a2d58b | nv2a: a batch back end may answer visibility tests | not sent (Vulkan renderer) |
| c4666f33 | nv2a: a clear hands the register file to a batch back end | not sent (Vulkan renderer) |
| d2b701dc | nv2a: a batch back end can ask for a fixed-function batch's positions | not sent (Vulkan renderer) |
| 7799b854 | vsh: colours of a back face and the point size | not sent (Vulkan renderer) |
| 51748e3f | nv2a: a batch back end is told when contiguous memory is freed | not sent (Vulkan renderer) |
| 76ca8633 | fb_present: let a host renderer present to the window | not sent (Vulkan renderer) |
| 2d3631b7 | fb_present: a window for a renderer that presents to it | not sent (Vulkan renderer) |
| a6975c8c | kernel: whether the title's display mode is a widescreen one | not sent (Vulkan renderer) |
| 19bc7b94 | nv2a: the vblank a paced flip is due on | not sent (frame pacing; applies to `main` alone) |
| 27a8d7b7 | nv2a: a back end may show its picture without guest memory | not sent (Vulkan renderer) |
| ab0aec1c | kernel: page protection over the contiguous window | not sent (Vulkan renderer) |
| 6d591c79 | kernel: the dashboard's widescreen setting, for a host that keeps its own | not sent (Vulkan renderer) |
| a265aea3 | nv2a: a Vulkan rasteriser for the pushbuffer executor | not sent (Vulkan renderer) |
| 96d0e9dc | nv2a_vk: run 2D image blits | not sent (Vulkan renderer) |
| 7cbf6720 | nv2a: capture a frame's commands and replay them offline | not sent (Vulkan renderer: frame capture) |
| 5b62741f | nv2a-replay: draw a captured frame on Vulkan | not sent (Vulkan renderer: frame capture) |
| 3cd4f77f | nv2a_capture: write the DMA map as it is learnt, flush each frame | not sent (Vulkan renderer: frame capture) |
| 8caa0e0c | nv2a_capture: the start after a relaunch, and 2D copies | not sent (Vulkan renderer: frame capture) |
| c753f541 | nv2a_capture: save a depth buffer's memory when first drawn into | not sent (Vulkan renderer: frame capture) |
| a9872364 | nv2a_vk: pictures to the window with Vulkan | not sent (Vulkan renderer) |
| 4a423348 | nv2a_vk: copy pictures back never, always or when the title looks | not sent (Vulkan renderer) |
| 39ee301d | nv2a: where a frame's time goes (RECOMP_PERF_LOG) | not sent (profiling; needs an earlier commit) |
| 77220914 | input: an overlay on the window can hold the keyboard and mouse | not sent (Vulkan renderer) |
| c07e2cf3 | video: xbox_FramebufferWindowFullscreen, to switch borderless fullscreen from a host renderer | not sent (Vulkan renderer) |
| 83691689 | nv2a_vk: a performance panel (F10), a settings menu (F1) and nv2a.ini | not sent (Vulkan renderer) |
| f0aae86e | tools: rebuild-integration.sh rebases the fork's branch onto upstream main | fork-only (retired 2026-12-10: the branch no longer rebases onto upstream) |
| 9885f88f | apu: the trace never makes the audio wait on stderr | closed (#370, `pr/apu-trace-buffered`; to resubmit after a MechAssault retest started with `cmd /c`) |
| 0ace1078 | xaudio2: RECOMP_AUDIO_MUTE=1 silences the output | fork-only (debug) |
| 0cf88886 | apu: RECOMP_APU_SSL_TICK=0, no sample-limit interrupt | fork-only (debug; the switch is gone since 6eb664b7) |
| fef57723 | apu: RECOMP_APU_SSL_LOG times a stream voice's segment lists | fork-only (debug) |
| 0a797d91 | apu: count the sequencer holds that run out (RECOMP_APU_SEQ_HOLD_US) | fork-only (debug; the hold is gone since 4aa7982a) |
| 1dae6d73 | apu: count the races between a title's methods and the frame thread | fork-only (debug) |
| 67f07e05 | apu: RECOMP_APU_AUDIT lists the voices periodically | fork-only (debug) |
| bdd2035b | apu: mcpx_apu_vp_dump, every listed voice with its last voice command | fork-only (debug) |
| c9f87539 | usb: part-throw sticks in pad scripts | fork-only (debug) |
| a1aa4bbd | kernel: the per-read [READ] line only under RECOMP_LOG_READS=1 | fork-only (debug logging) |
| 83348373 | kernel: KeBugCheck logs its call site and the stack above it | not sent (applies to `main` alone) |
| 2d1d0a2a | usb: report an OHCI ISR that runs 50 ms or longer | fork-only (debug) |
| e4936600 | nv2a: the DMA walk logs when it gives up and skips to PUT | fork-only (debug logging) |
| d8fcda5e | nv2a_vk: nv2a_vk_textures_written, for texels the title writes mid-frame | not sent (Vulkan renderer) |
| 303bd260 | kernel: RECOMP_ETH_LINK=0 reports no Ethernet link | merged in v0.19.0 (#381, `pr/eth-link`) |
| cbec0db8 | kernel: the extended VMA range goes from the placeholder window straight to guest_vmem | not sent (needs an earlier commit) |
| 4836cc80 | kernel: start the Vulkan renderer once every guest range is mapped | not sent (Vulkan renderer) |
| 32a7e9d8 | kernel: a frame capture can be asked for by a call and take one frame in K | not sent (Vulkan renderer: frame capture) |
| d69316d4 | nv2a_vk: F8 captures a frame, and the menu sets what a capture covers | not sent (Vulkan renderer: frame capture) |
| d1a95f00 | nv2a_vk: visibility answers keep up with a thousand queries a frame | not sent (Vulkan renderer) |
| 8fbff631 | kernel: fixed-function vertices are skinned (SET_SKIN_MODE) | not sent (fixed function, after #359-#364) |
| e60e433d | kernel: fixed-function vertices carry a fog distance (SET_FOG_GEN_MODE) | not sent (fixed function, after #359-#364) |
| eec46680 | kernel: a vertex an index list names again is transformed once | not sent (fixed function, after #359-#364) |
| 8890b8ba | nv2a_vk: fixed-function vertices are transformed on the GPU | not sent (Vulkan renderer) |
| a017863d | kernel: the CPU rasteriser keeps a stencil | not sent (CPU rasteriser, after #372-#376) |
| 4d61bbe2 | kernel, nv2a_vk: a fixed-function vertex near w = 0 is clipped, not dropped | not sent (its kernel half, with 77a84af0; the rest goes with the Vulkan renderer) |
| c657a9a4 | nv2a_vk, nv2a_replay: show the width drawn, not the pitch's padding | not sent (Vulkan renderer) |
| f35a080c | kernel: count the pushbuffer inventory only when it is printed | fork-only (debug logging) |
| 224c5858 | nv2a: nv2a_pb_flip_count, the title's flips so far | fork-only |
| bc652e0e | nv2a_vk, kernel: frame capture switches on and off in the menu | not sent (Vulkan renderer: frame capture) |
| 810591c0 | kernel, nv2a_vk: a capture's frame count is the frames it saves | not sent (Vulkan renderer: frame capture) |
| 06516acd | nv2a_replay: read the shown picture in the format it was drawn in | not sent (Vulkan renderer: frame capture) |
| 0ab7dbc4 | nv2a_pb_exec: the CPU rasteriser keeps a 16-bit surface's own format | not sent (CPU rasteriser; conflicts with #346) |
| 57d3de69 | nv2a_pb_exec: snap positions to 1/16 pixel, top-left fill rule | not sent (CPU rasteriser; applies to `main` alone) |
| 77a84af0 | nv2a_pb_exec: a near-plane clip keeps a far corner's weight | merged in v0.19.0 (#394, `pr/near-clip-weight`, with a new test, tests/nv2a_near_clip) |
| eca61470 | tests/nv2a_vk: run only the tests named on the command line | not sent (Vulkan renderer) |
| 166f75ce | nv2a_vk: one pass places overlapping surfaces on the card | not sent (Vulkan renderer) |
| 1de028ec | docs: one rule for overlapping surfaces, design and results | not sent (Vulkan renderer) |
| 308ba6e9 | nv2a: RECOMP_FLIP_INTERVAL forces the vblanks a flip is held for | not sent (frame pacing, after 19bc7b94) |
| ff5b012d | nv2a_vk: frame rate in the settings menu's Debug tab | not sent (Vulkan renderer) |
| 611c8674 | kernel: a read on an asynchronous file leaves its position alone | merged in v0.19.0 (#393, `pr/async-read-position`, rebased onto main as 1e2fc3a1) |
| 02d0d3ce | nv2a: no log line every 200 draws | fork-only (debug logging) |
| 5f5c3878 | nv2a_vk: a new surface's shadow starts as zeros | not sent (Vulkan renderer) |
| efa97a55 | nv2a_vk: no freed range is forgotten | not sent (Vulkan renderer) |
| 5024c791 | nv2a_vk: a state's own pipeline shades as the one for any state | not sent (Vulkan renderer) |
| d8c6ba91 | nv2a_pb_scan: the DMA walk samples the flip hold's vblank | not sent (changes pacing under `RECOMP_PB_WALK=dma` with `RECOMP_FLIP_PACING`; played in Burnout 3) |
| 0e206ff8 | nv2a_pb_exec: inline arrays size short attributes as they are read | fork-only (no game or capture sends such a batch: 0 in 139 local captures, 8 games) |
| d40b2857 | nv2a_pb_exec: a flip presents the frame buffer its swap named | not sent (no capture has a frame where it changes the picture) |
| eedfe6ed | nv2a_pb_exec: say when a batch is cut at the executor's limits | not sent |
| ab68a8eb | fb_present: the window takes the exe's icon | fork-only |
| e6d87a06 | nv2a: the DMA walk stops at a held flip | not sent (`RECOMP_FLIP_STOP=0` turns it off; played in Burnout 3, fixes the paired frames) |
| 19e2d918 | nv2a_vk: with touch copy-back, textures are compared again after a touch | not sent (only with `RECOMP_NV2A_VK_COPYBACK=touch`; for Fable's character build, not played yet) |
| 4a608e2e | kernel: answer the kickoff's PFB flush at every command | not sent (the only behaviour since a530b9bb; measured in Fable: the title's wasted KickOff spin 3.8 to 0.8 ms a frame) |
| 2e12b24d | kernel: decode PGRAPH trap-page writes instead of stepping them | not sent (with `RECOMP_PGRAPH_TRAP=1` only; `RECOMP_PGRAPH_DECODE=0` turns it off; measured in Fable: interrupt thread CPU down 63%, the title parked 2.4 to 0.6 ms a frame) |
| 1858d96d | recomp: --split-functions emits huge functions as chunks | merged in v0.19.0 (#392, `pr/split-functions`, which also has 6c7d7239's fixes; without the EH part, 8b40d1ed; ten-game compile table in the doc) |
| 8b40d1ed | recomp: --split-functions splits C++ EH functions, arm in the dispatcher | not sent (left out of #392: needs 8a026c10, fork-only; played in Splinter Cell and MechAssault) |
| 63bf048d | nv2a_vk: make the window's swap chain when the window opens | not sent (Vulkan renderer; played in MechAssault: smooth intro movies) |
| 6c7d7239 | recomp: --split-functions never cuts between an if and its else | merged in v0.19.0 (#392, with 1858d96d) |
| fc56e5aa | tests/nv2a_vk: stub xbox_FramebufferWindowOnOpen | not sent (with 63bf048d) |
| 4f0e2a3e | nv2a_vk: tidy the window's open on its own thread (6db0b0b2) | not sent (with 63bf048d; draw and present tests pass) |
| 9b7de193 | nv2a_vk: stop the window's GDI drawing before the present thread starts | not sent (Vulkan renderer; replaced by 2a514ffc) |
| 719ccaf4 | tests/nv2a_vk: wait for the swap chain made after the window opens | not sent (with 63bf048d) |
| c418e44e | nv2a_replay: stub the window and input hooks the renderer now calls | not sent (with 63bf048d and 83691689; replay links again) |
| 71ea1080 | tests: stub xbox_Nv2aAckKickoff in the pushbuffer walk and segment tests | not sent (with 4a608e2e) |
| 747c7b13 | tools/fork: test-all.py builds and runs every test project and pytest | fork-only |
| 0f223f26 | nv2a_vk: the widescreen setting is on unless chosen off | not sent (Vulkan renderer; played in Burnout 3: 16:9) |
| b8f7812e | nv2a_vk: RECOMP_NV2A_VK_PANEL_MS, how often the panel is summed and redrawn | not sent (Vulkan renderer) |
| 59d47a30 | tests/nv2a_vk: each draw test on its own, deterministic, side by side | not sent (Vulkan renderer) |
| 813b31f4 | tests/kernel_wait_log: each run writes a stderr file of its own | merged in v0.19.0 (#386, `pr/parallel-safe-tests`) |
| b166d988 | tools/recomp: compiled test fixtures keep their objects to themselves | merged in v0.19.0 (#386, `pr/parallel-safe-tests`) |
| 1e5b8961 | tools/conformance: split the MSVC listing into functions once | merged in v0.19.0 (#385, `pr/listing-procs`; fpdiff 45.7 s to 9.6 s, same bytes for all 1475 cases) |
| ba4dfd2f | tools/fork: test-all.py runs projects, their tests and pytest in parallel | fork-only |
| f2b43264 | tools/fork: test-all.py runs the timed tests alone, after the rest | fork-only |
| 924ac76f | disasm: build each section's bytes once | merged in v0.19.0 (#390, `pr/disasm-tail-probe-caches`; Fable disasm 754 to 315 s, same output) |
| 32dc2333 | recomp: decode each function once | merged in v0.19.0 (#391, `pr/recomp-decode-once`; recomp 17% faster, same output) |
| 53cdab5f | nv2a_vk: with no depth buffer, cut at SET_CLIP_MAX, not the format's largest depth | not sent (Vulkan renderer; brings back a title's character shadows) |
| dca8e62f | nv2a_replay: --mem writes guest memory after the replay | not sent (Vulkan renderer) |
| 1d7c546e | tests/guest_cpu: three checks test the lock's choice, not the host's timing | merged in v0.19.0 (#395); its checks went with the code the one guest CPU removed (f66ff59c) |
| e542d6a0 | nv2a_vk: RECOMP_NV2A_VK_SHOT, a picture of the window on request | not sent (Vulkan renderer) |
| e11ff460 | nv2a_vk: count the executor's slow calls in the stats line | not sent (Vulkan renderer) |
| 3b4dfa34 | nv2a: when the back end submits, a quiet time for reports and a rhythm | not sent (Vulkan renderer) |
| af5416a2 | nv2a_vk: several samples for a depth buffer a title also anti-aliases | not sent (Vulkan renderer) |
| ce8e2a10 | nv2a_vk: a depth buffer over a surface's pixels takes them as its depths | not sent (Vulkan renderer) |
| 811ad381 | nv2a_vk: exact depth, an opt-in switch for surfaces a few depth steps apart | not sent (Vulkan renderer; needs shaderFloat64 and fragment shader barycentrics) |
| b0a4ef8c | apu: an audio smoke test, marks and their signatures | not sent (upstream candidate; found Burnout Revenge's DSP reset loop) |
| 3a89f8da | nv2a_vk: the audio smoke test's Audio tab, and Pause to mark | not sent (Vulkan renderer) |
| 3613ebeb | tests/nv2a_vk: the held-flip check only counts when it looked within DUE_MS | not sent (Vulkan renderer) |
| e393c11d | nv2a_replay: --bmp-full writes the shown surface at the drawing scale | not sent (Vulkan renderer) |
| 3f9b0816 | nv2a_vk: drawn larger, flat pictures one texel to a pixel sampled as at 1x | not sent (Vulkan renderer) |
| 783e2283 | kernel: a new thread's TIB starts at its own IRQL, not the main thread's | merged in v0.19.0 (#396, `pr/tib-irql`, rebased onto main as a0e0462a with tests/kernel_thread_tib; MechAssault's KeBugCheck 0xA at a mission-end save, 0 in 4 mission ends after) |
| 796786b2 | kernel, nv2a_replay: a capture's address table by page | not sent (Vulkan renderer: frame capture; OutRun 2 slowed down while capturing, gone after) |
| ced364e0 | nv2a_vk: the F1 menu in three tabs, Basic, Advanced and Audio | not sent (Vulkan renderer) |
| d11cd92c | kernel: a thread made with CreateSuspended waits for its first resume | not sent |
| b2599f84 | recomp: xchg with memory, lock-prefixed forms and cmpxchg8b lift atomically | not sent (changes what every title lifts at its next regen) |
| a2305de6 | kernel, recomp: cli, sti and IF in EFLAGS hold interrupt routines and DPCs off | not sent |
| e3306ad4 | kernel: KeGetCurrentThread returns the calling thread's object | not sent |
| ddc459db | kernel: a thread's TLS block is exactly TlsDataSize below its top | not sent |
| 22d48790 | kernel: NtSignalAndWaitForSingleObjectEx, and release counts as the console's | not sent |
| 2a514ffc | nv2a_vk: the window draws the framebuffer itself until the first picture | not sent (Vulkan renderer; replaces 9b7de193) |
| 81532c05 | kernel: interrupt vectors, levels and the tick count as the console gives them | not sent |
| 543b5978 | kernel: the guest CPU's scheduler as plain logic (kernel_sched.c) | fork-only (the one guest CPU) |
| e17d563d | kernel: guest threads, interrupts and DPCs on one guest CPU (RECOMP_CPU=one) | fork-only (the one guest CPU) |
| 203c3e0f | kernel, recomp: one guest CPU, device waits at poll loops | fork-only (the one guest CPU) |
| f66ff59c | kernel: one guest CPU is the only model | fork-only (the one guest CPU; removes the DISPATCH gate and RECOMP_CPU) |
| d9cc71f8 | rtl: every critical section is a host lock of its own (RECOMP_CS_MODE removed) | fork-only (the one guest CPU) |
| 1f200f29 | kernel: a worker is always its own thread (RECOMP_WORKERS removed) | fork-only (the one guest CPU) |
| 7b86fd3d | kernel: vblanks are off or the 60 Hz schedule (the ~50 Hz tick removed) | fork-only (the one guest CPU) |
| fe6b6747 | conformance: the one-guest-CPU stress title, with its console reference (v9) | fork-only (the one guest CPU) |
| c34287c3 | docs: one guest CPU, design and as built | fork-only (the one guest CPU) |
| 47ff9c0e | test-all: vblank_ack runs alone after the parallel batch | fork-only |
| ff89ae2f | test-all: run nv2a_vk's tests once untimed before its ctest | fork-only |
| f7debf23 | test-all: nv2a_vk's tests four at a time | fork-only |
| f9315480 | nv2a_replay: --frames writes every frame shown, in one pass | not sent (Vulkan renderer: frame capture; supersedes `replay-every`) |
| d6a966d7 | conformance: the stress title's reference is a real Xbox (kernel 5101) | fork-only (the one guest CPU) |
| 6efe4395 | conformance: the stress-test title is now kernel_threads | fork-only (the one guest CPU) |
| bb10c829 | docs: the one-guest-CPU docs are for maintainers; the hardware is the only reference | fork-only (the one guest CPU) |
| 37bb2beb | nv2a_replay: one file a part, --full for the pictures, an option table | not sent (Vulkan renderer: frame capture; `--full` replaces `--bmp-full`) |
| 24d3f394 | nv2a_vk: fog factor per pixel, ABS modes on the distance | not sent (Vulkan renderer; as measured on a console) |
| 350c74b4 | nv2a_vk: exact depth adds a polygon offset as the console does | not sent (Vulkan renderer; as measured on a console) |
| f0e47e52 | nv2a_vk: name the pipeline key's bits; a function picks the shaders | not sent (Vulkan renderer; no change in output) |
| d92b7916 | nv2a_vk: texture_place in parts: checks, the image, each part | not sent (Vulkan renderer; no change in output) |
| 4cdc1f85 | nv2a_vk: draw in steps: vertices, primitives, depth, key, stream | not sent (Vulkan renderer; no change in output) |
| 0823bf19 | conformance: kernel_threads v11, results at the end, and its console reference | fork-only (the one guest CPU) |
| 4753eb51 | kernel: a thread's end keeps the idle CPU for a higher waiter | fork-only (the one guest CPU) |
| 8e00eb40 | nv2a: #374's depth-texture check resolves each buffer's address once | merged in v0.19.0 as upstream's follow-up to #374 (0f3c1af9), ported by hand; also covers our stencil lookup |
| ee580359 | kernel: #393's position save goes through the kernel's own file calls | merged in v0.19.0 as upstream's follow-up to #393 (c57f570b), ported by hand; fixes the POSIX build |
| 60668fbc | usb: rumble trace line gives the host time in ms | not sent |
| cc43ce9a | input: console-like rumble mapping, off by default | not sent (the starts measured on original pads; tests/input_rumble_map) |
| bba66b04 | nv2a_vk: Rumble tab in the F1 menu | not sent (Vulkan renderer's menu) |
| cb0fc165 | kernel: AvSendTVEncoderOption's option 2 is closed captions, not a mode set | not sent (found by reading; the rest of the option table still differs from nxdk's and Cxbx-Reloaded's list) |
| 1de94a5c | kernel: the vblank rate of the display mode | not sent (60/1.001 Hz in 480i and 480p, 60 Hz in 720p and 1080i, as measured on a console; `RECOMP_VBLANK_HZ`; tests/vblank_rate) |
| 7a8931a5 | kernel: vblanks on time to the microsecond | not sent (the timer thread polls the clock before each vblank, `RECOMP_VBLANK_SPIN_US`; tests/host_timer_until) |
| 90219eff | nv2a_perf: the pace's target is whole vblanks at the rate in use | not sent (tests/nv2a_perf; the panel is the Vulkan renderer's) |
| 61aec2f5 | kernel: a vblank the timer thread's work ran over is raised at once | not sent (the wait is older than the three above) |
| 78389ea0 | test-all: kernel_tick_count runs alone with the timed tests | fork-only |
| 89f11f7c | test-all: build everything, then test within one count of slots | fork-only |
| a3038c56 | test-all: no warm-up pass for nv2a_vk | fork-only (drops ff89ae2f's pass; 4c686a4f warms only stale pipeline files) |
| d32db506 | test-all: time every test, and the machine beside it | fork-only |
| deffbb18 | tests/nv2a_vk: 120 s per test | not sent (Vulkan renderer's tests) |
| 76c020f1 | test-all: a run with a failure or a slow test keeps its logs | fork-only |
| 3990c866 | test-all: samplers end with the run, the ctest limit kills its tests | fork-only |
| 47ff7176 | kernel: a signal's waiters are found before the host signal | fork-only (the one guest CPU; tests/cpu_one) |
| 5eb05d3b | tests/cpu_one: the stale-handle case retries until Windows reuses the value | fork-only (the one guest CPU) |
| dc3c5345 | nv2a_vk tests: each keeps its compiled pipelines in a file of its own | not sent (Vulkan renderer; adds `nv2a_vk_pipeline_cache_flush`) |
| 4c686a4f | test-all: run tests with a stale pipeline file once, untimed, first | fork-only |
| f7c98d35 | kernel: a signal's settle counts only the threads it woke | fork-only (the one guest CPU) |
| 6df710a7 | nv2a: the display palette, PRMDIO's DAC, is modelled and trapped | not sent (a title's gamma ramp; Splinter Cell's brightness and contrast, with `RECOMP_PGRAPH_TRAP=1`) |
| 6c7815c2 | nv2a_vk: the window shows the picture through the display palette | not sent (Vulkan renderer's present; a compute pass, only once a title sets a palette; tests/nv2a_vk's present test) |
| dbcc3dd4 | kernel: KeInterruptTime and KeSystemTime are data exports | not sent (upstream candidate; found by the local kernel lab title, an nxdk XBE that reads both) |
| 57246ebe | kernel: the clocks count from the kernel's start, in 1 ms steps, from one reading | not sent (changes every title's clocks: propose apart from dbcc3dd4. Overlaps upstream PR #184's cd40d14b, apexJCL's `guest_time.c`, whose real mode keeps the host's epoch and GetTickCount64; port into its xbox_GuestInterruptTime/TickCount if that lands. Gaps noted in comments: the variables move once per ack pass; the performance counter runs at the host's rate, the console's is 3.375 MHz) |
| 13ab687e | runtime: flush-to-zero set by LDMXCSR or FXRSTOR reaches the host's MXCSR | not sent (upstream candidate; found by the local kernel lab title v7, which measured FTZ on the console. Changes the translator: titles need a regen. Rounding control stays guest-only, as noted in the comment) |
| 4847f0f3 | docs: memory model 2 against the console's measured memory manager | not sent (memory model 2; from the local kernel lab title v8's console reference) |
| 3663722e | kernel: NtCreateFile reports created, opened or overwritten | not sent (upstream candidate; this and the next six follow the local kernel lab title v9's console reference, `docs/technical/file-calls.md`. Win32 backend only: the POSIX backend is unchanged) |
| bd95c2b1 | kernel: file calls return the console's error codes | not sent (upstream candidate; Win32 backend only) |
| df8571e0 | kernel: a file call that fails at once leaves its status block alone | not sent (upstream candidate; tests/kernel_io_apc and kernel_directory changed to the console's answer) |
| bca8bda4 | kernel: files opened as folders and folders as files fail as on the console | not sent (upstream candidate; Win32 backend only) |
| 0c391fea | kernel: directory scans end, miss and overflow as on the console | not sent (upstream candidate; Win32 backend only. Listing order stays the host's) |
| 0249f450 | kernel: an asynchronous read with no offset fails at once | not sent (upstream candidate; under `RECOMP_ASYNC_IO`) |
| aad1060a | kernel: deleting folders and shared files as on the console | not sent (upstream candidate; Win32 backend only. A file deleted while open cannot be reopened here, as it can on the console) |
| 5b013c1c | docs: what the console's file calls answer, and what is left | not sent (with the seven above) |
| d4c1f420 | apu: the voice filter as the console's | not sent (upstream candidate; this and the next four follow console measurements of the voice processor, a local nxdk lab title reading the mixbins back; tests/apu_vp checks each against the console's words) |
| f94ded74 | apu: amplitude decay at the console's rate | not sent (upstream candidate) |
| 7c848ed2 | apu: resample voices with the console's 8-point Lagrange kernel | not sent (upstream candidate; a voice starts one sample pending, so it plays 4 samples after its start) |
| 283e5050 | apu: voice pitch stops at the console's ceiling | not sent (upstream candidate) |
| 3cb53a6e | apu: release falls as exp(-t / (2 rate)) from the held level | not sent (upstream candidate; measured through the front end's VOICE_RELEASE method) |
| b2bf06e8 | apu: no idle-voice trap for a voice a title has just started | not sent (upstream candidate once checked against upstream's idle-trap code) |
| a31e914a | kernel: count the title's PGRAPH_INCREMENT writes | not sent (with the software-method traps) |
| 7d5001ba | nv2a: FLIP_STALL waits for the title's PGRAPH_INCREMENT | not sent (a stopgap: after a hold's 100 ms timeout the late increment lets the next stall through early, and the forced flip interval is ignored while the title releases its flips; `RECOMP_FLIP_INCREMENT=0` keeps the vblank count's release) |
| 4e616013 | apu: GP effects runtime and translator | not sent (upstream candidate, with the two below. A title's DSP effects run as C translated at regen from its own effects images, matched by the uploaded code's hash; the generated C is game data and stays in each game's `gen/`. `tools/apu/fximage.py` reproduces DirectSound's descrambling of the images: ask upstream before proposing it. Upstream's #412 models the stock reverb by hand instead. Developed on branch `apu-gp-fx`, merged 2026-12-12; its tips before are tagged `apu-gp-fx-2026-12-12`, `-b`, `-c` and `-d`) |
| d7755272 | apu: GP runtime diagnostics: a 10 s report, RECOMP_APU_GP_DUMP, mixbin capture | not sent |
| c04f00e5 | menu: the effects A/B switch (F9) and a DSP tab | not sent |
| 96653649 | tests: flip_protocol, every ordering of a few swaps against the flip hold | not sent (flip completion: this and the 19 below make the toolkit play only the hardware, the title's own D3D completing its flips through software-method traps and its vblank routine; `docs/technical/flip-completion.md`. Upstream candidate as one series) |
| e73c0989 | kernel: KeDisconnectInterrupt stops the routine being called | not sent (flip completion; stands alone) |
| af75e262 | kernel: the GPU thread's per-pass duties in one routine | not sent (flip completion) |
| 5acbf90d | nv2a: FLIP_STALL waits on the flip indices, kept in PGRAPH_SURFACE | not sent (flip completion; replaces 7d5001ba's stopgap. No bound on the wait, as on the console) |
| cefa09dd | nv2a: the software-method trap stops the GPU as the console's does | not sent (flip completion; the GPU goes on only when the title reopens PGRAPH_FIFO) |
| d7a71714 | nv2a: DMA_GET follows the segment walk while traps are on | not sent (flip completion) |
| b6a724a0 | nv2a: PCRTC_INTR is write-1-to-clear while traps are on | not sent (flip completion) |
| ba5e22ff | nv2a: the frame counter bump is gone | not sent (flip completion; deletes the frame counter registration: a game that used it must drop the call) |
| 7283cb00 | nv2a: software-method traps are always on | not sent (flip completion; `RECOMP_PGRAPH_TRAP` is gone) |
| 1c97900f | nv2a: the vblank acknowledgement watch is gone | not sent (flip completion) |
| 17dc3fea | nv2a: the forced flip interval is written into the swap | not sent (flip completion; `RECOMP_FLIP_INTERVAL` and the menu's frame rate now change what the title's handler reads, so the title and the GPU hold one number) |
| 65986ff1 | nv2a: the flip hold is gone | not sent (flip completion; deletes 19bc7b94's hold and what was built on it, with `RECOMP_FLIP_PACING`, `RECOMP_FLIP_INCREMENT` and `RECOMP_FLIP_STOP`) |
| 200304e9 | nv2a: the wake event set on software method 5 is gone | not sent (flip completion; deletes `nv2a_pb_set_wake_event`) |
| 7d85735c | nv2a: the fence and counter mirrors are gone | not sent (flip completion; deletes `xbox_Nv2aMirrorFence` and `xbox_Nv2aMirrorCounter`) |
| 8ed3ad6f | nv2a: the executor keeps no flip indices of its own | not sent (flip completion) |
| 0bf3e49d | nv2a: leftovers of the flip hold and the ack watch removed | not sent (flip completion, cleanup) |
| 5bdfac25 | nv2a: comments and labels say what the code does since the flip hold went | not sent (flip completion, cleanup) |
| 809a08e6 | nv2a: the GPU thread's loop in three short functions | not sent (flip completion, cleanup; no change in what runs) |
| 978aef5f | nv2a: one handler for the PGRAPH and PCRTC register pages | not sent (flip completion, cleanup) |
| 62a37dfc | docs: flip completion, the design and what was measured | not sent (flip completion; lists the six differences from the console left until a game breaks on one) |
| 106e6f9b | tests: the executor tests share one file of runtime stubs | not sent (tests only; `tests/common/nv2a_exec_stubs.h`) |
| f3c25e26 | tests: the pushbuffer walk test takes the segment scan's cases | not sent (with the next; `tests/nv2a_pb_segment` deleted) |
| b0f0497d | nv2a: the DMA-engine walk is the only pushbuffer walk | not sent (upstream candidate after flip completion, which it needs: traps always on. Deletes `RECOMP_PB_WALK` and the segment scan; every game's route replayed the same under the walk first) |
| 8c4bab15 | docs: one pushbuffer walk | not sent (with the two above) |
| 0d957c5c | nv2a: the walk is DMA_GET's only writer | not sent (upstream candidate with the walk series; closes a window where a ring reset written during the walk's last command was written over. Found by reading the code, not seen in a game) |
| 257198c2 | nv2a_pb_scan: comments say what the file is now | not sent (comments only) |
| 2626dd80 | apu: stream voices always pass an empty segment list | not sent (upstream candidate: makes #342's rule the only one, deletes `RECOMP_APU_SSL_ADVANCE` and the replay stat) |
| 24b1f294 | apu: the frame thread paces one frame at a time, only | not sent (upstream candidate: makes #341's pacing the only one, deletes `RECOMP_APU_PACE_FRAMES` and the period pacer) |
| 6eb664b7 | apu: no sample-limit interrupt | not sent (upstream candidate; deletes `RECOMP_APU_SSL_TICK` and upstream's periodic tick, 5e40efb1. Upstream said Black needs a first interrupt: ask before sending) |
| 4aa7982a | apu: no sequencer hold | not sent (with 6eb664b7, which removed the stops the hold was for; deletes `RECOMP_APU_SEQ_HOLD_US`, upstream's eb7b1f58) |
| 402b2897 | tests: the APU pacing cases share one rendered frame and one device drain | not sent (tests only, with 24b1f294) |
| fe1cdc3c | apu_vp: one helper ends a stream voice's segment list | not sent (with 2626dd80) |
| 96e1d25c | apu: FRAMES_PER_PERIOD names the eight frames of an EP period | not sent (no change in behaviour) |
| a530b9bb | kernel: the kickoff's flush bit is always answered at every command | not sent (with 4a608e2e; deletes the switch that turned it off, which nothing set) |
| 080e5ce8 | kernel: memory model 2 is the only memory model | not sent (this and the 13 below make model 2 the only model, on every host, from the local kernel lab title's console runs v8-v12; deletes `RECOMP_MEM_MODEL`. Widens the fork in upstream code: the classic model's resolvers and heap switches came from v0.18.0. POSIX now runs model 2, never built or run there) |
| 4682f02e | kernel: no RAM mirrors | not sent (deletes `RECOMP_MIRRORS`; the console has no virtual mirrors) |
| 42d8619f | kernel: the contiguous window is always filled from the top | not sent (deletes `RECOMP_CONTIG_TOP_DOWN` and `RECOMP_CONTIG_AVOID_IMAGE`) |
| 94f076e4 | kernel: freed heap memory is always given back | not sent (deletes `RECOMP_HEAP_RECLAIM` and `RECOMP_HEAP_SPLIT`) |
| 71d9d9a5 | kernel, apu, usb: one physical-number resolver | not sent (deletes `RECOMP_PHYS_RAM_ALIAS`, the named-page record and the classic model's resolvers in the APU, OHCI, the executor and the kernel) |
| dd9f5fca | docs: memory model 2 is the only memory model | not sent |
| 28f57cca | kernel: memory comments match the one model | not sent (comments; deletes `xbox_GetMappingHandle`, which had no callers) |
| 363558b8 | tests: the POSIX layout test expects the region in the arena | not sent (POSIX-only, not run) |
| 315d05b6 | kernel: no map size and no reserve allocator | not sent (deletes `xbox_SetMapSize`, which no title called, and the reservations above RAM) |
| d09d3d2e | kernel: the RAM size is the mapped size | not sent (`g_memory_size` folded into `g_xbox_total_ram`) |
| 1ae162c1 | kernel: hold the range above the arena up to the window | not sent (`XBOX_HELD_TOP`, held in 64 MB pieces) |
| 50dd64b4 | kernel, usb, nv2a: one check for mapped guest memory | not sent (`xbox_GuestMapped` replaces twelve checks; Fable's `fable` branch conflicts here once) |
| 49a8a23f | kernel: guest_to_phys returns the number | not sent |
| 6d1978ad | docs: memory-experiment names the code's functions | not sent |
| 5e708c0a | nv2a_vk: fixed-function vertices always go to fixed.vert | not sent (Vulkan renderer, with 8890b8ba; deletes the switch back to the CPU transform, which nothing set) |
| 2cc8c740 | apu: 5.1 output when the device takes it | not sent (upstream candidate with the two below, after the GP effects runtime it needs: bins 0-5 as the EP gets them; the WAV dump, meters, waveOut and SDL2 stay stereo. Developed on branch `apu-6ch`, merged 2026-12-13) |
| dbcdaaea | apu: 5.1 output by default, whatever the device | not sent (XAudio2's fold-down of 5.1 uses the console's stereo weights, read from its matrix; `RECOMP_AUDIO_CHANNELS=2` keeps stereo) |
| 962d217f | apu: float output to XAudio2, peaks kept for the host's volume | not sent (upstream candidate on its own too: stereo also goes as float) |
| 40baf4d0 | nv2a: clear the CPU depth and stencil buffers when next read | not sent (upstream candidate: the executor's CPU clears were 27% of Burnout 3's GPU thread with the Vulkan renderer drawing; test `nv2a-zclear` in `tests/nv2a_zclamp`. Developed on branch `lazy-zclear`, merged 2026-12-14) |
| 230a0394 | nv2a_vk: set dynamic state only when it changes | not sent (Vulkan renderer; the stream bound as index buffer once per command buffer) |
| 82f3a7b3 | nv2a_vk: reuse the last draw's pipeline when its key and state repeat | not sent (Vulkan renderer. With the two above, Burnout 3's race at `RECOMP_VBLANK_HZ=240` went from about 160 to 210-220 fps) |
| 417fc91b | apu: constant-address movs into the APU trap call the model directly | not sent; pending apexJCL's reply on #184 (asked 2026-12-14 whether they send it). apexJCL's d47ba85a from their `blinx2/portability` branch, not merged upstream, adapted (counts and `RECOMP_APU_TRACE_REGS` shared by both routes, `tests/mmio_direct` on every host). Burnout 3's race at `RECOMP_VBLANK_HZ=240` went from about 216 to 235-240 fps. Ready as `pr/apu-mmio-direct` on upstream main, see Work in flight |
| aa0caead | docs: one render back-end interface, the design | not sent (first of the 19 of branch `one-backend`, merged 2026-12-14; design in `docs/technical/nv2a-backend-interface.md`. Not an upstream candidate as it stands: it goes with the Vulkan renderer, see `nv2a-vk-upstream` below) |
| 830fb025 | video: the framebuffer window's D3D11 presenter goes | not sent (deletes `RECOMP_D3D_PRESENT`, upstream code) |
| 3aadbd93 | nv2a: what a back end may ask of the toolkit, in one header | not sent |
| 3d7d78e7 | nv2a: one back-end table in place of three registrations | not sent (with the two above; replaces `nv2a_backend_batch.h` and the triangle table) |
| e0deb54c | nv2a_vk: a refused draw or clear is dropped and counted (stage E) | not sent (Vulkan renderer) |
| 9190b51e | video: the host hears of each frame through one call (stage F) | not sent (`xbox_HostFrameDone` and `xbox_HostFrameDrawing` replace five window calls; the SDL window is never built here) |
| b925a42d | nv2a: a clear's bookkeeping in one place, its pixels in the back end | not sent |
| f8cd264f | nv2a-replay: count flips from the host call; the executor's flip hook goes | not sent |
| f20d2335 | nv2a: the flip's hand-over and frame dump in functions of their own | not sent |
| 9596cc46 | nv2a_vk: a batch the card cannot transform is not drawn, and counted | not sent (Vulkan renderer; none of the 60 regression captures has such a batch) |
| fb8d4085 | nv2a_vk: batch.vert no longer places fixed-function vertices | not sent (Vulkan renderer) |
| a29a915d | nv2a: nv2a_backend_decode_texture goes; nothing called it | not sent |
| 8b9c0c4b | nv2a_vk: a 2D copy of a drawn surface's rows is done on the card | not sent (Vulkan renderer. OutRun 2's race copied two small surfaces back each frame for these, with three GPU waits) |
| 0fb2a1be | nv2a_vk: the window is the presenter's from its start, never guest memory's | not sent (Vulkan renderer) |
| 80fe3cec | nv2a: the flip answers nothing, and HostFrame has no `shown` | not sent |
| a652c213 | video: the host movie player goes | not sent (deletes `RECOMP_FMV_HOST`, `RECOMP_FMV_DUMP` and the links to Media Foundation, upstream code) |
| 64247706 | video: video_player.h is host_window.h | not sent |
| 703f8ac7 | nv2a: the back-end table is its functions, for our two back ends | not sent |
| ed8de4e0 | nv2a: who draws is asked for, and Vulkan never falls back to the CPU | not sent (`RECOMP_PB_EXEC` without `RECOMP_NV2A_VK` ends the process: a port that sets only the first must add `RECOMP_NV2A_VK=0` for software) |
| 33782345 | nv2a_vk: the panel's stand-in functions build with clang and GCC | not sent (Vulkan renderer; a game's whole build with llvm-mingw needs it) |
| a56ca744 | nv2a_vk: give the driver only the constants that are set | not sent (Vulkan renderer) |
| c95af4ef | nv2a_vk: compile the general pipelines before the title starts | not sent (Vulkan renderer) |
| 663ae031 | nv2a_vk: say so in the window while shaders compile behind the title | not sent (Vulkan renderer) |
| 6f76e912 | nv2a_vk: fade 16-bit surfaces as the console rounds | not sent (Vulkan renderer) |
| fe29a8ab | nv2a_vk: no drawing scale in a state's own pipelines | not sent (Vulkan renderer) |
| aa522614 | nv2a_vk: smooth the finished picture's edges with FXAA or SMAA | not sent (Vulkan renderer; third-party shader files, see NOTICE) |
| fbd0eca8 | input: a pad's Back button, held, opens the F1 menu | not sent (Vulkan renderer's menu) |
| 272d3350 | nv2a_vk: the F1 menu takes a pad, and the title gets none meanwhile | not sent (Vulkan renderer) |
| a3dfc722 | nv2a_vk: the F1 menu's Basic tab is made for a pad | not sent (Vulkan renderer) |
| 9d15514a | nv2a_vk: with no nv2a.ini, 3x, FXAA and 16x anisotropy | not sent (Vulkan renderer) |
| a769363e | nv2a_vk: the F1 menu can quit the game | not sent (Vulkan renderer) |
| 7a116429 | nv2a_vk: say how the F1 menu is opened | not sent (Vulkan renderer) |
| 5225c474 | input: the pads are the title's only while its window has the focus | not sent (Windows played on without it; the part outside the menu stands alone) |
| e63e80fe | kernel: a relaunched title's window opens as the first one did | not sent (Windows; stands alone) |
| bc38c9bb | nv2a_vk: the F1 menu offers 2x and 4x antialiasing, not 8x | not sent (Vulkan renderer) |
| 0643478d | test-all: a short script, one command | fork-only |
| ec4e7d07 | kernel: a title is relaunched by its full path | not sent (Windows; stands alone) |
| 74ae818a | apu: a voice the title has just taken out of its list is not cut out again | not sent (stands alone; Burnout 3 hung in play) |
| fbff5180 | nv2a_vk: a picture that is late to the window is logged, with where the time went | not sent (Vulkan renderer) |
| bc16cbf0 | nv2a_vk: fewer pipelines for the same picture | not sent (Vulkan renderer) |
| 0d6073e6 | nv2a_vk: what a title waited to have compiled is always logged | not sent (Vulkan renderer) |
| b5208449 | nv2a_vk: the pipelines compiled ahead are all a quality can draw with | not sent (Vulkan renderer) |
| abc98b4c | nv2a_vk: another quality is drawn once the scene's shaders are there | not sent (Vulkan renderer) |
| ffb9f353 | nv2a_vk: the pipelines in a file of their own, with one queue | not sent (Vulkan renderer) |
| 41c05936 | nv2a_vk: general pipelines are always compiled optimised | not sent (Vulkan renderer) |
| 2c4a5100 | platform: several exit hooks, not one | not sent (stands alone) |
| 61c670e3 | nv2a_vk: compiled pipelines are saved when the title ends | not sent (Vulkan renderer) |
| 4b0963ab | nv2a_vk: the kinds of pipeline a title draws with are logged | not sent (Vulkan renderer) |
| b3d85aac | nv2a_vk: how a draw blends is set at the draw, not compiled in | not sent (Vulkan renderer; needs `VK_EXT_extended_dynamic_state3`) |
| e6015a7c | apu: PIO_FREE counts the methods that wait behind a trap | was PR #436, closed 2026-12-17 (`pr/apu-pio-free`; with `RECOMP_DISPATCH_GATE=1` upstream it can hang as our timer thread did, which e07c7ac1 fixes in our CPU model only; upstream `main` has the bug since 875a825c. Burnout 3 and Burnout Revenge hung) |
| 9b627c19 | apu: a front-end method the model does not know is logged once | not sent (stands alone) |
| adde6ceb | apu: the title can pause the voice lists, which switches the sequencer off (method 0x10C) | not sent (needs 9b627c19; measured on a console) |
| 8c5f2d4b | apu: the title's sync with the front end is answered (method 0x104) | not sent (needs adde6ceb; measured on a console) |
| ab5bac34 | apu: a self-linked voice still listed is logged, and no longer cut out | not sent (needs e6015a7c and adde6ceb; takes back f98191c0's list cut, picked from upstream #387, and 74ae818a) |
| c33cac75 | apu: a voice that uses an oscillator is logged | not sent (needs 9b627c19) |
| eab0701c | apu: the sequencer's sample counter stands still while it is off | not sent (needs adde6ceb; measured on a console) |
| e07c7ac1 | kernel: a DPC on an idle CPU takes interrupts | not sent (the one guest CPU; goes with e6015a7c, whose full queue a DPC waits on. Burnout Revenge hung) |
| b6e5f829 | nv2a_vk: the menu and notes ride on the title's pictures | not sent (Vulkan renderer; uneven pacing with the F1 menu or a note up) |
| e5b32b7a | fb_present: the pointer hides over a still picture, unless the menu is open | not sent (the window's pointer sat on the picture while playing with a pad) |
| ae35843c | nv2a_vk menu: Sharp 2D and Exact depth on the Basic tab | not sent (Vulkan renderer's F1 menu) |
| 07b5aeea | nv2a_vk: no stretched aspect ratio | not sent (Vulkan renderer; RECOMP_NV2A_VK_ASPECT=stretch is refused) |
| e28b8c64 | nv2a_vk menu: Basic in four groups, with half a row between them | not sent (Vulkan renderer's F1 menu) |
| 6ce95ea5 | nv2a_vk menu: Aspect ratio on Advanced, and Advanced made for a pad | not sent (Vulkan renderer's F1 menu) |
| 92a0bb14 | nv2a_vk: exact depth on by default | not sent (Vulkan renderer; surfaces close together flickered where they did not on the console) |
| 47de2bed | nv2a_vk: the Basic tab's settings described for a launcher | fork-only (the games' launcher window reads them through `--settings`) |
| cf254200 | nv2a_vk: an overscan crop | not sent (a player setting, 0-5% at each edge) |
| 2e0900e3 | nv2a_vk: Esc for the settings menu, F1 for sound and rumble | fork-only (the in-game menu as this fork has it) |
| 9564c3ca | nv2a_vk: one row per setting, and its variable read there only | not sent (Vulkan renderer's settings: one table, one reader) |
| afb22880 | Fullscreen, widescreen and vsync variables take nv2a.ini's words | not sent (off/on and the vsync words only, since 2026-12-30 off/on for vsync too; another word is said once and ignored) |
| 15ca71df | docs: every variable read is listed, and a test keeps it so | not sent (`tools/fork/test_env_docs.py`) |
| bb3bb026 | One settings.ini for the renderer, sound, input and mouse | fork-only (`settings.ini` is what the games' launcher writes; `RECOMP_SETTINGS`; nv2a.ini, launcher.ini and mkb.ini moved in once) |
| 9c8d5b79 | settings.ini found in a folder of any name | fork-only (with the above; UTF-8 paths through the wide calls) |
| 0522815f | nv2a_vk: the shader cache found in a folder of any name | not sent (nv2a.cache was never written outside the system's code page) |
| 56bec36d | input: White on the left bumper, Black on the right | in PR #440 (`pr/shoulders`, without the menu line) |
| a2ee6903 | input: a game's own keyboard layout, and settings.ini's [keys] over it | not sent (needs settings.ini, fork-only, for [keys]; the layout call alone could go) |
| 26e14045 | docs: a GTX 900 series at the oldest, not a GTX 745 | fork-only (the doc's paragraph is the fork's) |
| fae401c2 | kernel: data patches, a mod's bytes laid over the title's reads | not sent (game-neutral, test `tests/kernel_file_patch`; an upstream candidate once the games' Mods tab has used it; design in xboxrecomp-common `docs/mods.md`) |
| 8c354360 | nv2a: without an array, the fixed function reads the attribute's current value | not sent (measured on the console, GPU lab v15-v21; tests in `tests/nv2a_ffp_backend`) |
| b6101b84 | nv2a: attributes nobody has written read 0,0,0,0 | not sent (GPU lab v14-v19) |
| 5d5795f0 | nv2a: a draw leaves every attribute's last value current | not sent (GPU lab v20) |
| 8ed4b563 | nv2a: comments and docs for what the console measured | fork-only (the docs' measured notes cite the fork's lab) |
| c3a3752f | recomp_rs: the translator (tools.recomp) in Rust, xbrecomp | not sent (a port, the Python stays the reference: upstream fixes land there and are ported; xboxrecomp-common's `regen.sh` uses it, `TRANSLATOR=python` or `compare` for the Python) |
| 82f3d1d3 | recomp_rs: compare the Rust translator with the Python, call by call | not sent (with c3a3752f) |
| 53b46e34 | recomp_rs: check.py, the Rust translator against the Python's own tests | not sent (with c3a3752f) |
| b94aae04 | test-all: run the Rust translator's check, alone as test-all.py recomp_rs | fork-only (test-all.py is the fork's) |
| db1146b1 | disasm: a not_function address a tail jump reaches no longer hangs the detector | not sent (an upstream candidate: `not_function` seeds are upstream's, 486b8005) |
| 1123db5b | recomp_rs: the disassembler (tools.disasm) in Rust, xbdisasm | not sent (with c3a3752f; the Python stays the reference) |
| 7a47cfd8 | recomp_rs: tools.abi_analysis in Rust, xbabi_analysis | not sent (with c3a3752f) |
| 159b8b19 | recomp_rs: check the Rust disassembler and ABI analysis against the Python | not sent (with c3a3752f) |
| de818704 | apu: the mixbin capture, after the effects or with what they were sent | not sent (a debugging aid; the effects runtime is the fork's) |
| 176ac111 | menu: the sound and rumble menu (F1) takes the mouse only | fork-only (the in-game menu as this fork has it) |
| 37f29207 | sound: one choice, stereo or 5.1, for the title and the device | fork-only (settings.ini's `[sound] output`, `RECOMP_AUDIO_OUTPUT`, stereo by default; the games' launcher writes it, xboxrecomp-common f810e26) |
| 9281f98f | menu: F1 is the developer options; the DSP tab fits stereo and 5.1 | fork-only (the in-game menu as this fork has it) |
| c9d97a04 | apu_stats: check and save the channels the device gets | not sent (the 5.1 output is the fork's) |
| 8664c131 | menu: the Audio tab is Glitches, what was heard apart from its causes | fork-only (the in-game menu as this fork has it) |
| b07fe504 | docs: what six costs of the Vulkan executor's thread measured | fork-only (the fork's Vulkan renderer) |
| c361ad93 | menu: a Mods tab, the values of the mods that are on | fork-only (the in-game menu as this fork has it; the games' mods list, xboxrecomp-common e82078c, fills it) |
| 29ff797d | nv2a_pb_scan: the survey counted only when it is on | not sent |
| 9e9161b3 | nv2a_vk: textures on no surface skip the looks over every surface | fork-only (the fork's Vulkan renderer) |
| 48bde023 | nv2a capture: the pushbuffer as the walk read it, replayed through the walk | not sent (nv2a-replay is the fork's) |
| e5616795 | nv2a: immediate vertex data taken in runs of packets | not sent |
| 0b0d7bb7 | nv2a-replay: --sample, where the replay is, for a profile without a profiler | not sent (nv2a-replay is the fork's) |
| 3cebf02e | nv2a_vk: the compile threads' priority read once, not at every draw | fork-only (the fork's Vulkan renderer) |
| 92774582 | nv2a_pb_exec: an immediate vertex carries only the attributes it sets | not sent |
| 931b7488 | nv2a_pb_exec: an immediate packet that is one attribute decided once | not sent |
| 7e667812 | nv2a_pb_exec: an immediate vertex carries the normal only when it is set | not sent |
| b8354738 | tests/nv2a_vk: a scale loop that ends, and a declaration it lacked | fork-only (the fork's Vulkan renderer) |
| 6ec5454a | llvm-mingw: a toolchain file, and test-all.py builds with it | fork-only |
| 03c0cb00 | memory layout (Windows): reserve the whole guest address space first, always | not sent (upstream has the 4 GB placeholder behind `RECOMP_WIN_PLACEHOLDER`; candidate: Proton needs it) |
| 9d15aa8d | nv2a_vk: link the general pipelines from parts that are all libraries | fork-only (the fork's Vulkan renderer) |
| dfdb6910 | nv2a_vk: make a lost window surface again, not end the process | fork-only (the fork's Vulkan renderer) |
| fa5f0afa | nv2a_vk: draw the clears of a part of a multisampled image on NVIDIA | fork-only (the fork's Vulkan renderer) |
| 13f007ff | nv2a_vk: the menu and the panel in Droid Sans, compiled in | fork-only (the fork's Vulkan renderer) |
| 751dfde1 | nv2a_vk: the panel shows the pace of the pictures and what makes a frame late | fork-only (the fork's Vulkan renderer) |
| cf351fc8 | nv2a_capture: what was drawn is copied to guest memory once, as a capture starts | not sent (the frame capture is the fork's) |
| 9f90b42e | nv2a_vk: the pipeline cache is saved with RECOMP_NV2A_VK_SHADER_COMPILE=sync too | fork-only (the fork's Vulkan renderer) |
| 1d67e519 | nv2a_vk: RECOMP_NV2A_VK_PASSES logs each render pass's GPU time | fork-only (the fork's Vulkan renderer) |
| 5f953a8b | nv2a-replay: the pipelines it compiled are kept for its next run | not sent (nv2a-replay is the fork's) |
| 56fb2084 | nv2a_vk: a state's fragment shader can be cut down before the driver sees it | fork-only (the fork's Vulkan renderer) |
| 903cd992 | POSIX: more of Win32 for the kernel | not sent (upstream candidate, with the next) |
| fe9c58fb | POSIX: the whole guest window is held, each piece mapped over it in one call | not sent (upstream candidate; checked under WSL) |
| 87ab2cce | nv2a_vk: a state's fragment shader is cut down by default | fork-only (the fork's Vulkan renderer) |
| c894f7f2 | nv2a_vk: general pipelines are compiled without optimising | fork-only (the fork's Vulkan renderer) |
| 2fce24db | nv2a_vk: the fixed function's vertex shader cut down to its state too | fork-only (the fork's Vulkan renderer) |
| 909f6ff3 | nv2a_vk: exact depth where the driver only has AMD's way to the corners | fork-only (the fork's Vulkan renderer) |
| 02e6b3a1 | menu: Exact depth is gray, with why, where the card cannot | fork-only (the fork's Vulkan renderer) |
| 3eccc628 | menu: the frame rate override and frame capture are developer options | fork-only (the fork's Vulkan renderer) |
| 9d582f53 | menu: the developer options are not kept for the next start | fork-only (the fork's Vulkan renderer) |
| 831c9500 | vk: an internal resolution of 5x | fork-only (the fork's Vulkan renderer) |
| 6e2c33da | window: the screen's own pixels at any Windows scaling | not sent: `win_dpi.h` and `fb_present.c` suit upstream, the menu and shader window are the fork's Vulkan renderer |
| 9db1af0f | nv2a_vk: what is drawn over a cut-out meets its depth with every alpha test setting | fork-only (the fork's Vulkan renderer) |
| b1b319fc | nv2a_vk: larger textures, made ahead of playing, in place of the title's | fork-only (the fork's Vulkan renderer) |
| d5c861b4 | nv2a-replay: --textures, a capture's textures and how they are sampled | not sent (nv2a-replay is the fork's) |
| 6487c0c8 | texture_upscale: a larger picture's colours and alpha put right | fork-only (the fork's Vulkan renderer) |
| 4973ca54 | texture_upscale: a game's textures made larger ahead of playing | fork-only (the fork's Vulkan renderer) |
| 3778bdf7 | nv2a: remove the unused menu replay and pushbuffer test | fork-only (what it removes was not used here) |
| c775b09c | nv2a_pb_scan.c is nv2a_pb_walk.c | not sent (the fork's own file layout) |
| 5afefcaa | xbox_mem2.c is guest_phys.c | not sent (the fork's own file layout) |
| 66cbffb1 | fb_present.c is host_window.c, as its header is | not sent (the fork's own file layout) |
| 75ca6328 | xbox_memory_layout.c: what its parts share goes in a header | not sent (the fork's own file layout) |
| 9d6b2a81 | guest_jumps.c: setjmp and C++ exceptions, out of xbox_memory_layout.c | not sent (the fork's own file layout) |
| d99be380 | guest_watch.c: the watch and the watchdog, out of xbox_memory_layout.c | not sent (the fork's own file layout) |
| 934a16c3 | guest_heap.c: heap, stacks and contiguous window, out of xbox_memory_layout.c | not sent (the fork's own file layout) |
| a4e6cf8c | mmio_traps.c: the trapped device registers, out of xbox_memory_layout.c | not sent (the fork's own file layout) |
| c3cde924 | nv2a_device.c: the NV2A's registers and GPU thread, out of xbox_memory_layout.c | not sent (the fork's own file layout) |
| 8aa7b0e2 | nv2a_exec.cmake: the executor's sources listed once | not sent (the fork's own file layout) |
| 1a0d70c0 | nv2a_exec_private.h: the pushbuffer executor's state, out of nv2a_pb_exec.c | not sent (the fork's own file layout) |
| 34c79904 | nv2a_transform.c: a batch's vertices on the CPU, out of nv2a_pb_exec.c | not sent (the fork's own file layout) |
| a279fc8f | nv2a_pb_exec.c: the software back end only through its table | fork-only (the back-end table) |
| 73275bfc | nv2a_soft.c: the software back end, out of nv2a_pb_exec.c | not sent (the fork's own file layout) |
| e356403d | nv2a_soft.c: each worker thread its own decoded DXT block with llvm-mingw | sent by someone else: upstream #472 (BearddOddity), open; commented with our measurements 2026-12-26 |
| 67679eb1 | nv2a_soft.c may be deleted | fork-only (the back-end table) |
| 71e02ee4 | recomp: mov to or from a control register is an unimplemented site | not sent (candidate: `eax = cr3;` does not compile; Python and Rust) |
| 5f5ff90b | kernel: buffers in committed extended VMA pages are mapped | not sent (candidate; only under `RECOMP_EXT_VMA`) |
| 0ea635da | kernel: file I/O into extended VMA buffers goes through a host buffer | not sent (candidate; only under `RECOMP_EXT_VMA`) |
| 94507288 | kernel: RECOMP_GPU_WAIT_LOG counts what the GPU thread waits for | not sent |
| 26c55c17 | kernel: the GPU thread sleeps at a FLIP_STALL | not sent |
| 8429049e | nv2a_vk, texture_upscale: "upscaled textures" in the menu and messages | fork-only (the fork's Vulkan renderer) |
| 8a67920d | kernel, nv2a_vk: name the step that made a frame late | not sent |
| 462d47d1 | platform, nv2a: the GPU thread's log lines written by another thread | not sent |
| bd422c3a | nv2a: the GPU thread's routine log lines off by default | not sent |
| eeae6f78 | nv2a, nv2a_replay: one bring-up switch for the GPU, a frame's draws listed offline | not sent |
| 9e97b06b | kernel: [FILE] lines through the log queue, files not there only counted | not sent |
| 596cb031 | kernel: the other file lines through the log queue, paths off by default | not sent |
| b7ca5d52 | kernel: xbox_log through the log queue, no xbox_kernel.log | not sent |
| 2e403b16 | platform: host_log writes what waits at abort() too, and lines from other atexit handlers | not sent |
| 5b46fc20 | kernel, apu, usb, video: every log line through the log queue, routine ones behind RECOMP_BRINGUP | not sent |
| c7cbf370 | kernel: one [STATUS] line a minute: frame rate, memory, threads | not sent |
| 5c42c369 | kernel: the factory AV and game region settings answer as a North American console | not sent |
| d2a3f491 | kernel: a title's failed mutant releases logged only under RECOMP_BRINGUP | not sent |
| 33b3ffe9 | tests: the icall feedback round trip builds with the log queue | not sent; tests only |
| 5137eb05 | tests: nv2a_vk's test_refused writes to a file of its own | fork-only (the fork's Vulkan renderer); tests only |
| 169adbd1 | tests: the log queue written out before a test reads its log back | not sent; tests only |
| f3ec8d24 | nv2a: highlights in the fixed function's lighting | not sent (candidate: the CPU side, nv2a_transform.c; the curve is not measured on the console; apexJCL's #184 has its own) |
| 831832b6 | apu: a translated effects chain keeps the DSP's registers in locals | not sent (candidate with 4e616013, the translator it changes; same output, 18-31 % less time a chain. The games have it since 3478656a) |
| 25d14f94 | nv2a_vk: flat pictures drawn larger are read no nearer their edges than at 1x | not sent (Vulkan renderer; replaces 3f9b0816's method) |
| 3478656a | nv2a_vk menu: Sharp 2D is Fix edge bleeding, on the Advanced tab | not sent (Vulkan renderer's menu; changes ae35843c) |
| 8b1f3e68 | video: the PVIDEO overlay in a file of its own | not sent (code moved, for windows other than Windows'.) |
| a3c6d5ee | nv2a_vk: images are waited for by the stages that touch them | not sent (Vulkan renderer; same pictures, whole passes 2-6 % faster in three captures and 2 % slower in one on an RTX 3080 at 5x; OutRun 2 played, 4 % less GPU time.) |
| fb736412 | POSIX: the NV2A's trapped registers, on Arm and Linux x86-64 | not sent (candidate; the check is in memory_layout_posix.) |
| f875e19d | kernel: a duplicated handle keeps the source's access | not sent (candidate) |
| 3b30557a | kernel: NtQueueApcThread runs its routine | not sent (candidate; answers measured on the console) |
| c588561a | nv2a: programs launched outside a draw (D3D's vertex state shaders) | not sent (candidate) |
| 43aedb2b | kernel: a completion routine runs when the console runs it | not sent (candidate after 3b30557a; measured on the console, kernel lab v13. Removes `xbox_SetDeferredIoApc`, which upstream has) |
| 849e34c3 | POSIX: routines can be queued to a thread CreateThread did not make | not sent (candidate with 3b30557a) |
| 59a772fd | nv2a_vk: with the depth test off, every depth passes | not sent (the fork's Vulkan renderer) |
| 4d74175b | nv2a_vk: a window's swap chain may have up to 64 images | not sent (the fork's Vulkan renderer) |
| 629f7dee | nv2a_vk: draw on Arm's and Qualcomm's GPUs, with a table of what each needs | not sent (the fork's Vulkan renderer) |
| 153b13d9 | nv2a_vk: a title's vertex programs as shaders of their own | not sent (the fork's Vulkan renderer) |
| ba2a14c1 | nv2a_vk: fewer passes on a GPU that draws in tiles | not sent (the fork's Vulkan renderer) |
| cc65caba | Android: sound through AAudio, and what its libc lacks | not sent (candidate: `apu_aaudio.c` and the libc gaps) |
| 310e6af7 | Android: the window, a NativeActivity, and its gamepads | not sent (needs the fork's Vulkan renderer) |
| ab3d697b | nv2a_vk: the developer options open from the settings too | fork-only (the fork's menus) |
| 5c427315 | Android: the settings menu and the performance panel | fork-only (the fork's menus) |
| e738a152 | The renderer's tests and nv2a-replay build for Android | not sent (nv2a-replay and the renderer's tests are the fork's) |
| c0a79715 | nv2a_vk: on Android the picture is drawn into the window's image | not sent (the fork's Vulkan renderer; Android only by default) |
| 56b8cd69 | POSIX: TerminateProcess ends the process at once | not sent (candidate) |
| 7402ecf1 | tests: each renderer test writes a settings file of its own | not sent (the fork's Vulkan renderer) |
| a137b3e8 | The window can be opened, and waited for, before the title starts | not sent (the fork's Vulkan renderer) |
| 63da830e | platform: a signal releases the waiters it finds, even if reset at once | not sent (candidate) |
| 73490455 | kernel: a nested leave of a critical section does not wait for its waiter | not sent (candidate) |
| 997ada0e | nv2a_vk: the GPU's time survives its clock starting again | not sent (the fork's Vulkan renderer) |
| 19e3d958 | nv2a_perf: the GPU's time has the window's part too | not sent (the fork's panel) |
| 1dd2d6ae | nv2a_perf: the fixed costs are timed, and the panel shows them | not sent (the fork's panel) |
| 744001ee | nv2a_vk: the alpha test of draws that write no colour, on Qualcomm's driver | not sent (the fork's Vulkan renderer) |
| ff9e6d0d | nv2a_vk: the cull mode is set again after the depth bias goes on or off | not sent (the fork's Vulkan renderer) |
| 9f874d87 | nv2a_vk: a texture freed is no longer among those to gather | not sent (the fork's Vulkan renderer) |
| 0118aa9f | runtime: the guest registers are one thread-local variable on Android | not sent (candidate; one resolver call a function instead of one a register. common/ needs its matching change) |
| ea3467f1 | nv2a_vk: the title's writes are noted by page | not sent (the renderer part is the fork's; `guest_writes.c` and the file reads could go with it. Off by itself with copy-back `touch`) |
| 46d3d4f0 | nv2a_vk: the hash of guest memory uses NEON | not sent (the fork's Vulkan renderer) |
| 4bc2a7a7 | nv2a_capture: costs little while nothing is captured | not sent |
| 8aeaa02d | nv2a_vk: the Vulkan calls have a thread of their own | not sent (the fork's Vulkan renderer; only with copy-back `never`) |
| 65fb9e46 | nv2a_perf: the Vulkan thread's time, in the log and the panel | not sent (the fork's panel) |
| 081cff00 | nv2a_vk: no exact depth | fork-only (takes out 811ad381, 350c74b4, 909f6ff3, 02e6b3a1 and their settings) |
| a5127048 | nv2a_vk: a polygon offset's units are steps of the title's depth | not sent (the fork's Vulkan renderer) |
| 8d0ce9d2 | nv2a_vk: depth from w, by the scene's projection | not sent (the fork's Vulkan renderer; in place of exact depth, always on) |
| 1da4322c | nv2a_vk: the settings are a sheet down the left side, the same everywhere | fork-only (the fork's menus) |
| e150e12e | nv2a_vk: plainer names and descriptions in the settings menu | fork-only (the fork's menus) |
| 5d89eb4c | runtime: calls without a function are kept in missing-calls.txt | not sent (candidate) |
| 643cf906 | nv2a_vk: the developer options list calls without a function | fork-only (the fork's menus) |
| 8429e636 | nv2a_vk: nothing is submitted while the window's swap chain is made again | not sent (candidate, with the renderer) |
| 9c68d3c6 | nv2a_vk: vsync is on or off | fork-only (the fork's menus) |
| 7154343e | nv2a_vk: the Vulkan thread looks for 10 us before it sleeps, not 50 | not sent (the fork's Vulkan renderer) |
| 805a9399 | kernel: a poll of the GPU's progress word sleeps | not sent (candidate, with the one guest CPU) |
| b8a236f9 | tests, nv2a_replay: a stand-in for xbox_CpuDeviceEvent | not sent (with 805a9399) |
| f082c17a | test-all.py: the workspace is on E:, Visual Studio is the Build Tools | fork-only |
| dd73b799 | test-all.py: the CMake and Ninja the releases use | fork-only |
| abf1ce4f | nv2a_vk: a title's blurs are drawn as at its own size | not sent (the fork's Vulkan renderer) |
| fc296f7f | input: Back + Start on a pad open the settings menu, not Back held | fork-only (the fork's menus) |
| ed09aa59 | nv2a_vk: upscaled textures are no longer called experimental | fork-only (the fork's menus) |
| d318e3e7 | nv2a_vk: settings.ini says whether there is any antialiasing | fork-only (the fork's menus) |
| 07731aff | nv2a_vk: a new player gets fullscreen, 2x and 8x anisotropy, and no FXAA | fork-only (the fork's menus) |
| 710bc928 | apu: 3D voices are filtered as an Xbox filters them | not sent (candidate: corrects #481 and the taps' scaling; console evidence in ogxbox-audio-lab, hrtf v2) |
| 13b42bf3 | apu: mixbins saturate after every voice, and a volume ramp starts at the old gain | not sent (candidate) |
| 037bf1a0 | apu: a 3D voice's other sends are not filtered | not sent (candidate) |
| 46438520 | apu: a 3D voice without a filter plays into its own bins | not sent (candidate; console evidence in ogxbox-audio-lab, hrtf v3 and v4) |

## Work in flight

Branches not merged into this one.

| Branch | Where | What |
|---|---|---|
| `jt-table-holes` | local only | switch tables read past zero slots between arms, in the translator's two readers, with a limit of four in the lifter's. Not needed: upstream's #347 and #397, picked here (0b3f3c1f, 96b0983d), cover it. Measured 2026-12-27 at 0ea635da: Fable's generated C is byte for byte the same without it, and with it no other game's changes |
| `pr/apu-mmio-direct` | local only (worktree `C:/xb/wt/pr-apu-mmio-direct`) | 417fc91b as a PR on upstream main e71693bb (459e3fb0, author apexJCL; main's `RECOMP_APU_TRACE` shared by both routes, a pytest tying the lifter's window to `APU_TRAP_BYTES`; test-all passed). Pending apexJCL's reply on #184: they may send it themselves. Body draft `C:/workspace/pr-drafts/apu-mmio-direct.md` |
| `nv2a-ack-thread` | fork | the ack thread sleeps between kickoffs (`RECOMP_ACK_SLEEP`) |
| `disasm-speed` | local only | three speedups of the Python disassembler (`tools/disasm`), same output. Not landed: the Rust port, `xbdisasm`, is far faster |
| `parallel-translate` | local only (worktree `C:/xb/wt/parallel-translate`) | the Python translator's `--split` batches on worker processes (`--jobs`). Parked: the Rust port is faster on one thread |
| `exp/rust-disasm` | local only (worktree `C:/xb/wt/rust-exp`) | the Rust port's history (as `rs_lift`) and two disassembler trials; its `src/bin` programs were never committed (the root `.gitignore` ignores `bin`) |
| `nv2a-vk-upstream` | fork | the Vulkan renderer rebuilt on upstream v0.18.0, interface changes first and the renderer as new files. Not proposed: the present interface needs upstream's answer on #306, and #346 is a competing hardware renderer |
