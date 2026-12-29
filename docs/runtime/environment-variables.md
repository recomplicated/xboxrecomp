# Environment Variables

> Every `RECOMP_*` switch the runtime and tools read, what it does, and what it defaults to.
>
> **Read this when:** a title needs a bring-up switch, a log is asking you to set one, or you want to know what a variable you found in a script does.
>
> Part of the [Documentation Index](../INDEX.md)

Almost everything here is **off by default**. A switch that changes behaviour is a per-title opt-in: set it for the title that needs it and leave it unset for the rest, so one title's fix never moves another's output. Debug switches only print or dump; they never change what the title does.

How to read the tables:

- **Default** is what happens with the variable unset. "off" means the variable has to be present (or non-zero, where the entry says so). "on" means it is active until you set `0`.
- **Where** is the source file that reads it, so the code is one search away.
- Values are text. A flag is "set" when the variable exists, unless the entry says `1` or non-zero is required.

## Bring-up and diagnostics

Start here when a title does not run. See [Step 6: Iterative Debugging](../pipeline/06-debugging.md) for the workflow these belong to.

| Variable | Default | What it does | Where |
|---|---|---|---|
| `RECOMP_WATCHDOG_SECS=N` | off | Dumps registers, PUT/GET and the guest stack when the title stops making progress for N seconds. | `guest_watch.c` |
| `RECOMP_WATCH=<va>` | off | Names the guest code that writes a value at an address (a callback slot, a "ready" flag). Wrap the address in `[` `]` to watch the word it points to. | `guest_watch.c` |
| `RECOMP_WATCH_LEN` | off | Length in bytes of the watched range. | `guest_watch.c` |
| `RECOMP_WAIT_LOG=1` | off | One `[WAIT]` line for each single-object wait that timed out or lasted 500 ms or more. | `kernel_sync.c` |
| `RECOMP_LOG_READS=1` | off | One `[READ]` line per file read: offset, length and the first bytes delivered. | `kernel_bridge.c` |
| `RECOMP_WATCH_DEPTH` | 14 | Frames printed per watch hit; identical consecutive return addresses are folded. | `guest_watch.c` |
| `RECOMP_WATCH_RAW` | off | Also prints the raw stack frame, to see which object the writer was working on. | `guest_watch.c` |
| `RECOMP_KERNEL_WATCH=<va>` | off | Reports a guest address whenever a kernel bridge call changes it. | `kernel_bridge.c` |
| `RECOMP_KERNEL_WATCH_ALL` | off | With the above: prints every sample, so a value that was already wrong at the first call shows. | `kernel_bridge.c` |
| `RECOMP_KERNEL_LOG_BUDGET=N` | 0; 200 with `RECOMP_BRINGUP` | How many of the title's first kernel calls are logged. | `kernel_bridge.c` |
| `RECOMP_IRQL_TRACE` | off | Prints the first IRQL transitions; a lower from a level the raise did not set is a calling-convention bug. | `kernel_hal.c` |
| `RECOMP_UNIMPL_TRAP=1` | off | Stops at the first untranslated instruction that is actually reached, instead of logging it. | `templates/new-game/src/recomp_manual.c` |
| `RECOMP_STUB_LOG=1` | off | Prints each unresolved stub the first time it runs, with return address and `esp`. Read by the generated stubs file. | `tools/recomp/translator.py` |
| `RECOMP_TRACE_BUDGET=N` | 400000 | Lines of the call trace kept; a larger file is better than a hole. | `recomp_trace.c` |
| `RECOMP_TRACE_PROFILE=N` | 20000000 | Prints the call profile every N calls (and at exit). | `recomp_trace.c` |
| `RECOMP_TRACE_ARGS=N` | off | Adds N stack arguments to each trace line. | `recomp_trace.c` |
| `RECOMP_TRACE_DEREF` | off | Follows pointer arguments one level in the trace. | `recomp_trace.c` |
| `RECOMP_CS_TRACE_CRT[=all]` | off | Traces critical-section activity (CRT sections only, or all). | `kernel_rtl.c` |
| `RECOMP_CS_WATCH=<va>` | off | Traces one critical section by address. | `kernel_rtl.c` |
| `RECOMP_POKE=va[:val][,...]` | off | Holds guest globals at a value. A bring-up probe, not a fix. | `nv2a_device.c` |
| `RECOMP_PEEK=<va>[,...]` | off | Prints guest words when the title hangs or ends early. | `guest_watch.c` |
| `RECOMP_TRAP_NULL` | off | Protects the null page so a null dereference faults. | `xbox_memory_layout.c` |
| `RECOMP_FORCE_RETURN` | off | Turns on the early return of functions generated with `--force-return`; without it they behave normally. | `xbox_memory_layout.c` |
| `RECOMP_MISSING_FILES` | list | By default, one `[FILE] missing` line for each game file that is not there and a summary at exit. `all` also prints every failed open and every path the title uses; `0` turns the report off. An open that fails for another reason always prints. | `kernel_missing.c` |
| `RECOMP_MISSING_FILES_LIST=<path>` | off | Writes the missing-file list to that path on exit. | `kernel_missing.c` |
| `RECOMP_CMDLINE=<text>` | off | Command line handed to the title, as a launcher would (`+map intro`). | `kernel_bridge.c` |
| `RECOMP_RELAUNCH=0` | on | A title's reboot into its own XBE (Unreal Engine titles load each level so) starts this executable again with the launch data page; `0` turns that off. | `kernel_bridge.c` |
| `RECOMP_LAUNCH_DATA`, `RECOMP_SAVED_DATA`, `RECOMP_MENU_TOLD` | set by the runtime | Handed to the executable it starts again: the launch data page, the memory ranges a title keeps across it, and which of the menu's hints were shown. Not for setting by hand. | `kernel_bridge.c`, `nv2a_vk_menu.cpp` |
| `RECOMP_CXX_EH_TRACE` | off | Logs how a C++ exception the title throws finds its handler. | `kernel_bridge.c` |

## Memory and kernel

Opt-ins that change how the kernel layer behaves. Each fixes a class of titles; none is a default. See [Xbox Kernel Replacement](../technical/kernel-replacement.md) and [Memory Layout Reproduction](../technical/memory-layout.md).

| Variable | Default | What it does | Where |
|---|---|---|---|
| `RECOMP_SAVE_DIR=<dir>` | off | Root for the title's `UDATA`, `TDATA` and cache folders; created if missing. Absolute. Saves left in the game folder are then not used. | `kernel_path.c` |
| `RECOMP_EXT_VMA` | off | Honours a title's reservation at a fixed address above the arena (256 MB). | `guest_vmem.c`, `xbox_memory_layout.c` |
| `RECOMP_TITLE_KEVENTS=1` | off | Host events for every event a title builds inline instead of through `KeInitializeEvent`. Without it, only those the title sets with `KeSetEvent` (and the D3D wake event) get one. | `kernel_bridge.c` |
| `RECOMP_CPU` | gone | Guest threads always take turns on one guest CPU (`docs/technical/one-guest-cpu.md`); `parallel` and the guest lock (`RECOMP_GUEST_LOCK`, `_QUANTUM`, `_CPU_TRACE`, `RECOMP_GUEST_CPUS`) are gone. Set, it prints one line and is ignored. | `kernel_cpu.c` |
| `RECOMP_CPU_SETTLE_MS=N` | 2 | Milliseconds a guest thread that signals an object waits for the threads it woke to come back from their host waits, so a higher one runs before it goes on. | `kernel_cpu.c` |
| `RECOMP_CPU_DUMP=1` | off | Every 5 s, prints each guest thread's state on the guest CPU. | `kernel_cpu.c` |
| `RECOMP_ASYNC_IO` | off | Reports a read on an asynchronous handle as still in flight, and fails one with no offset at once, as the console does (`docs/technical/file-calls.md`). The data is read synchronously either way. | `kernel_bridge.c` |
| `RECOMP_CPUID_NO_SIMD` | off | Hides SIMD from `cpuid`. | `kernel_hal.c` |
| `RECOMP_AC97_READY=1` | off | Reports the AC'97 codec ready and routes the APU aperture to the emulated APU. | `xbox_memory_layout.c`, `templates/new-game/src/main.c` |
| `RECOMP_DSP_ACK=va[,...]` | off | Guest addresses to acknowledge as the DSP's doorbell. | `nv2a_device.c` |
| `RECOMP_ETH_LINK=0` | link up | `PhyGetLinkState` reports no cable. With a link and no network card model, a title that waits for DHCP at boot sits through its timeouts. | `kernel_xbox.c` |

## Graphics: pushbuffer executor

The executor is itself opt-in: set `RECOMP_PB_EXEC=1` to execute the pushbuffer. See [Pushbuffer Executor](../technical/pushbuffer-executor.md).

| Variable | Default | What it does | Where |
|---|---|---|---|
| `RECOMP_PB_EXEC` | off | Executes the title's pushbuffer. Needs `RECOMP_NV2A_VK` to say who draws. | `nv2a_pb_walk.c`, `xbox_memory_layout.c` |
| `RECOMP_BRINGUP=1\|<ms>` | off | What a new title does: a report every 10 s, or every so many milliseconds (100 or more). Without it the log has how the run is set up, what went wrong and one `[STATUS]` line a minute. Kernel: the first 200 calls, the calls made most, threads, events, waits, locks two threads wanted, how late vblanks came, `[CPU]` and `[IRQ]`. Memory: `[MEM]` peaks, `[HEAP]`, `[CONTIG]`. Sound: interrupts, DSP doorbells, what the effects cost. GPU: submissions, whether `DMA_PUT` moves and `DMA_GET` follows, the frame buffer on screen (`PCRTC_START`), what the walk read, fps, draws and clears; and, once each, every method seen and every one nothing here uses. Without `RECOMP_PB_EXEC` it only reads the pushbuffer. | `bringup.h` |
| `RECOMP_VBLANK[=paced]` | no vblanks | Raises vblanks at the display mode's rate, as measured on a console: 60/1.001 Hz in 480i and 480p, 60 Hz in 720p and 1080i (and, unmeasured, the 50 Hz and VGA modes). `0` or empty is off; any other value is on (the ~50 Hz tick `1` once selected is gone). | `kernel_bridge.c` |
| `RECOMP_VBLANK_SPIN_US=N` | 750 | With `RECOMP_VBLANK`: the timer thread polls the clock for the last N microseconds before each vblank (0 to 5000), so the vblank lands within microseconds of its time; `0` is the plain sleep, up to the host timer's step late (0.5 ms on Windows). Any other value is refused with a `[NV2A]` line and 750 is used. | `kernel_bridge.c`, `vblank_rate.c` |
| `RECOMP_VBLANK_HZ=N` | the mode's | With the above: the vblank rate, 10 to 240 Hz to three decimals, whatever the display mode. For A/B runs. | `vblank_rate.c` |
| `RECOMP_FLIP_INTERVAL=0-3` | 0 | Every swap asks for so many vblanks (1, 2, 3: 60, 30, 20 fps) instead of what the title pushed; `0` as asked. The number is written into the swap before the title's own code reads it, and a change takes effect at the next swap. A title that counts frames for its game time then runs fast or slow. Also the Vulkan renderer's developer options (F1; Frames, Frame rate override), not kept for the next start, a title's restart of itself included (this variable is), and `nv2a_pb_flip_interval_set()` from a title's own code. | `nv2a_pb_exec.c` |
| `RECOMP_FFP_FLIP_NORMALS` | off | Lights the side of a fixed-function mesh that faces the viewer. Not hardware behaviour. | `nv2a_transform.c` |
| `RECOMP_CLIP_NEAR_Z` | on | `0` turns off the near-plane clip. | `nv2a_soft.c` |
| `RECOMP_SWIZZLED_RT` | on | `0` stops rendering into swizzled render targets. | `nv2a_pb_exec.c` |
| `RECOMP_NO_COMBINERS` | off | Skips the register combiners. | `nv2a_soft.c` |
| `RECOMP_NO_VSH` | off | Skips vertex programs. | `nv2a_transform.c` |
| `RECOMP_RASTER_THREADS=N` | auto | Worker threads for the software rasteriser, on Windows and POSIX. | `nv2a_soft.c` |
| `RECOMP_TEX_BILINEAR=1` | off | CPU rasteriser blends the four nearest texels instead of taking the nearest. | `nv2a_soft.c` |
| `RECOMP_TEX_ANISO=8\|16` | off | Anisotropic filtering on the CPU rasteriser; implies `RECOMP_TEX_BILINEAR`. Slower. | `nv2a_soft.c` |
| `RECOMP_STRIP_ALT_WINDING` | off | Odd triangles of a strip keep the strip's winding, as on hardware. | `nv2a_soft.c` |
| `RECOMP_PB_CONST_FAST=0` | on | Sends every `SET_TRANSFORM_CONSTANT` word through the general dispatcher. | `nv2a_pb_exec.c` |
| `RECOMP_RASTER_TEST` | off | Bring-up aid: draws a magenta triangle after every clear, to prove the rasteriser and presenter work. | `nv2a_soft.c` |
| `RECOMP_FFP_TRACE` | off | Matrix and first vertices of the first fixed-function batches. | `nv2a_soft.c` |
| `RECOMP_VSH_TRACE=N` | 0 | Prints N vertex-program batches. | `nv2a_soft.c` |
| `RECOMP_VSH_DUMP` | off | Vertex-program constant traffic. | `nv2a_vsh_interp.c` |
| `RECOMP_VSH_DECODED=0`, `RECOMP_VSH_CHECK=1` | decoded | Vertex programs run from their decoded form; `RECOMP_VSH_DECODED=0` runs the instruction fields instead, `RECOMP_VSH_CHECK=1` runs both and compares them. | `nv2a_vsh_interp.c` |
| `RECOMP_PGRAPH_DECODE=0` | on | The title's writes to a software-method trap's page are decoded; `0` single-steps them instead. | `nv2a_device.c` |
| `RECOMP_TEX_DUMP=<prefix>` | off | Writes each distinct texture as a BMP, first use only. | `nv2a_soft.c` |
| `RECOMP_TEX_DUMP_EVERY=N` | 0 | Dumps every Nth texture bind instead. | `nv2a_soft.c` |
| `RECOMP_FB_DUMP=<prefix>` | off | Writes the draw surface as a BMP every 10 s, or at `RECOMP_BRINGUP`'s interval. | `nv2a_pb_exec.c`, `host_window.c` |
| `RECOMP_FB_DUMP_FLIPS` | off | `1` dumps every flip; any other value names a file whose existence turns dumping on. | `nv2a_pb_exec.c` |
| `RECOMP_NV2A_VK` | none | Who draws: `1` Vulkan, `0` the CPU rasteriser (`nv2a_soft.c`; a build without it ends at start). With `RECOMP_PB_EXEC` set and this not, the process ends at start with a line that says so. Vulkan takes a build with `XBOXRECOMP_NV2A_VK` ([design](../technical/nv2a-vulkan.md)). Needs `RECOMP_PB_EXEC=1`. If Vulkan cannot start, the process ends with one `[NV2A-VK]` line that says why. Windows. | `nv2a_vk.c` |
| `RECOMP_NV2A_VK_STATS=1` | off | With the above: what a frame took, every 60 flips. Times every draw, which costs about 0.2 ms a frame of 1,300. Also lists why surfaces went to guest memory and why overlapping ones were not combined on the card, the draws and clears refused (into a target the card cannot draw: not drawn) since the start, the batches not drawn since the start because the card cannot transform their vertices, by reason, and the 2D copies done on the card and in guest memory since the start (why, for those over drawn surfaces: said once each), and each kind of pipeline drawn with, once, and whether it was compiled ahead. | `nv2a_vk.c` |
| `RECOMP_NV2A_REPORT_QUIET_US=<us>` | 25 | With the above: a visibility answer the title asked for goes to the card once the pushbuffer has had nothing new for this long (the title is probably waiting for it), not each time the walk catches up. `0`: each time, as before ([why](../technical/nv2a-vulkan-submits.md)). | `nv2a_pb_exec.c` |
| `RECOMP_NV2A_SUBMIT_AGE_US=<us>` | 2000 | With the above: what is recorded goes to the card once it is this old, so the card starts early and no answer waits much longer. `0`: only at the flip and for answers. | `nv2a_vk.c` |
| `RECOMP_NV2A_SUBMIT_DRAWS=N` | off | With the above: also once it holds N draws. | `nv2a_vk.c` |
| `RECOMP_NV2A_VK_CHECK=1` | off | With the above: each pass that places overlapping surfaces on the card is compared with the way through guest memory, at scale 1 only, and the first difference logged ([design](../technical/nv2a-vulkan-overlaps.md)). Waits for the GPU at each pass: for tests and replays. | `nv2a_vk.c` |
| `RECOMP_NV2A_VK_COPYBACK=always\|touch\|never` | never | With the above: when what the GPU drew reaches guest memory, for a title whose CPU reads its own pictures. `always`: at each flip. `touch`: when the title's CPU looks (page protection; elsewhere than Windows it is `always`). `never`: only where the toolkit needs it. While frame capture is on (`RECOMP_FRAME_CAPTURE`, or the menu), a title's own `touch` is `always`. | `nv2a_vk.c` |
| `RECOMP_NV2A_VK_WRITTEN=0\|1\|check` | 1 | With copy-back `never` or `always`: what the title writes to guest memory is noted by page, instead of found by comparing and hashing all of it each frame. `check` looks all the same and says what was missed | `nv2a_vk.c`, `guest_writes.c` |
| `RECOMP_NV2A_VK_RECORD_THREAD=0\|1\|always` | 1 | With the above: the calls that fill, submit and show Vulkan's command buffers are made by a thread of their own ([how](../technical/nv2a-vulkan-thread.md)). `1`: with copy-back `never` only, as a copy back waits for it each time. `always`: whatever the copy-back, for tests. | `nv2a_vk_record.c` |
| `RECOMP_NV2A_VK_SCALE=1-5\|fit` | 1 | With the above: the GPU draws pictures so many times as wide and high; `fit`, as many as fill the window, up to 5. Fewer where an image would be larger than the card can have. | `nv2a_vk.c` |
| `RECOMP_NV2A_VK_AA=off\|msaa2\|msaa4\|msaa8\|ssaa2\|ssaa4\|ssaa8` | off | With the above: samples of a pixel, where the title draws with a depth buffer as large as a picture ([which](../technical/nv2a-vulkan.md#step-8-so-far)); with `ssaa` each of them is shaded. | `nv2a_vk.c` |
| `RECOMP_NV2A_VK_ALPHA_TEST_AA=pixel\|soft\|sharp\|sample` | sharp | With the above: an alpha test without blending, as cut-out leaves and fences have. `pixel`: one for a pixel, as on the console. `soft`: alpha says how many samples are covered. `sharp`: the edge is a pixel wide. `sample`: one for each sample. With `ssaa` too. | `nv2a_vk.c` |
| `RECOMP_NV2A_VK_SHADER_COMPILE=off\|async\|sync` | async; `sync` with the quirk `general-shaders`: Arm's compiler takes minutes over the pipelines that read the state | With the above: pipelines with the title's state compiled in, many times as fast on the GPU ([why](../technical/nv2a-vulkan.md#shaders)). `async`: compiled by other threads; pipelines that read the state draw until then. `sync`: each compiled before its first draw, to compare. `off`: none. | `nv2a_vk.c` |
| `RECOMP_NV2A_VK_PARTS=0` | on | With the above: every pipeline is compiled whole, as on a card without `VK_EXT_graphics_pipeline_library` (an RX 480): to test that list ([how](../technical/nv2a-vulkan.md#shaders)). | `nv2a_vk.c` |
| `RECOMP_NV2A_VK_GENERAL=quick\|optimized` | quick | How the driver compiles the general pipelines, which draw until a state's own is there: without optimising, which is soon done but draws slower, or with ([how](../technical/nv2a-vulkan.md#shaders)). | `nv2a_vk.c` |
| `RECOMP_NV2A_VK_SHRINK=0` | on | The shaders of a state's own pipeline are given to the driver whole, to compare, not cut down to what the state leaves of it ([why](../technical/nv2a-vulkan.md#shaders)). | `nv2a_vk.c`, `nv2a_vk_shrink.c` |
| `RECOMP_NV2A_VK_QUIRKS=<name>,-<name>...` | what the table has for the card | Turns the renderer's ways round a driver's faults and slow parts on, or with `-` off, to run one card's code on another or to see whether a newer driver still needs it: `cull-at-bind`, `stencil-masks`, `depth-writers`, `part-clear`, `masked-alpha`, `general-shaders`, `tiles`, `cut-passes` ([which cards](../technical/nv2a-vulkan.md#quirks)). Turning one off where it is needed can hang the card. The log's `quirks:` line has those in use. | `nv2a_vk.c`, `nv2a_vk_quirks.c` |
| `RECOMP_NV2A_VK_OWN_PROGRAMS=0\|1` | 1 with the quirk `general-shaders`, else 0 | With the above: each of the title's vertex programs as a shader of its own, not interpreted by one shader for all. On a Mali-G68 a frame of 1,000 draws went from 28 to 13 ms of GPU time. Not used with exact depth, nor by a pipeline that reads the state. | `nv2a_vk.c`, `nv2a_vk_vsh.c` |
| `RECOMP_NV2A_VK_TILES=0\|1` | 1 with the quirk `tiles`, else 0 | For a GPU that draws in tiles: fewer passes, begun with a clear where the title clears, without a depth buffer nothing uses ([why](../technical/nv2a-vulkan.md#passes)). The same picture. | `nv2a_vk.c` |
| `RECOMP_NV2A_VK_PASSES=N` | off | With the above: every Nth frame, a `[PASS]` line for each render pass: its GPU time, target, draws, and the line of `nv2a_vk.c` that ended it. That frame waits for the GPU. | `nv2a_vk.c` |
| `RECOMP_NV2A_VK_BLEND_AT_DRAW=0` | on | With the above: how a draw blends is compiled into its pipeline, as on a card without `VK_EXT_extended_dynamic_state3` (a Mali-G68), to test that on another. | `nv2a_vk.c` |
| `RECOMP_NV2A_VK_BC=0` | on | With the above: DXT textures are unpacked by the CPU, as for a card without BC formats (a Mali-G68), to test that on another. | `nv2a_vk.c` |
| `RECOMP_NV2A_VK_PREPARE=0` | on | With the above: the pipelines that read the state are not compiled ahead, before the title starts, but each at its first draw ([why](../technical/nv2a-vulkan.md#shaders)). | `nv2a_vk_pipelines.c` |
| `RECOMP_NV2A_VK_COMPILE_THREADS=N` | the logical processors less 3, from 1 to 4 | With the above: how many threads compile while the title runs ([why](../technical/nv2a-vulkan.md#shaders)). | `nv2a_vk_pipelines.c` |
| `RECOMP_NV2A_VK_COMPILE_PRIORITY=normal\|lowest` | below normal | With the above: those threads' priority, to compare. | `nv2a_vk_pipelines.c` |
| `RECOMP_NV2A_VK_COMPILE_ORDER=arrival` | the most pixels first | With the above: compiled in the order they came, to compare. | `nv2a_vk_pipelines.c` |
| `RECOMP_NV2A_VK_ANISO=title\|2\|4\|8\|16` | title | With the above: at least this anisotropy, for textures with mip levels that the title filters. | `nv2a_vk.c` |
| `RECOMP_NV2A_VK_FADE=0` | on | With the above: the card rounds a title's fade of a 16-bit surface by a constant its own way, instead of the fragment shader as the console does ([why](../technical/nv2a-vulkan.md#fading-a-16-bit-surface)). | `nv2a_vk.c` |
| `RECOMP_NV2A_VK_EXACT_DEPTH=off\|on` | on | With the above: depth worked out in double in the vertex program and interpolated exactly in the fragment shader, for surfaces a few depth steps apart that flicker through each other with the GPU's float depth. Triangles without a polygon offset or a w-buffer; costs GPU time; needs doubles and fragment shader barycentrics. | `nv2a_vk.c` |
| `RECOMP_NV2A_VK_FIX_EDGE_BLEEDING=off\|on` | on | With the above: at a scale of 2 or more, text and icons drawn one texel to a pixel take nothing in at their edges from what lies next to them in the title's picture. | `nv2a_vk_edges.c` |
| `RECOMP_NV2A_VK_TEXTURE_UPSCALE=off\|on` | off | With the above: the title's textures at twice their size, those there are files for, made ahead of playing ([how](../technical/nv2a-vulkan.md#textures-made-larger)); F7 switches it. Experimental. | `nv2a_vk.c` |
| `RECOMP_NV2A_VK_UPSCALED=<folder>` | `upscaled` beside the executable | With the above: where those files are. `0`: nowhere, as with `RECOMP_SETTINGS=0` when this is not set. | `nv2a_vk_upscaled.c` |
| `RECOMP_NV2A_VK_ASPECT=auto\|4:3\|16:9` | auto | With the above: the picture's aspect ratio in the window. `auto`: 16:9 when the title sets a widescreen display mode, else 4:3. | `nv2a_vk.c` |
| `RECOMP_NV2A_VK_OVERSCAN=0-5` | 0 | Percent of the picture's width and of its height left out at each edge, as a TV's overscan hid them, the rest enlarged to the window; the shape stays. In tenths of one. In `settings.ini` as `overscan`. | `nv2a_vk_present.c` |
| `RECOMP_SETTINGS=<path>` | `settings.ini` beside the executable | Where what a player chooses is kept: the renderer's settings menu, F10 and F11 in `[video]`, the launcher's switches in `[input]` and `[sound]`, the keyboard's keys in `[keys]` ([lines](../../src/input/README.md#a-games-own-keys-and-keys)), the mouse layer's tuning in `[mouse]` ([what is kept](../technical/nv2a-vulkan.md#settings)). Without `[video]`: 3x, FXAA, 16x anisotropy (on Android 1x and neither). `0`: nowhere, none is read and those are off, for scripted runs. `nv2a.ini`, `launcher.ini` and `mkb.ini` beside the executable, which held them before, are moved into it when it is first read. A setting's variable in this page takes only the words the file takes, and wins over the file; another word is reported once and ignored. | `xr_settings.c` |
| `RECOMP_NV2A_VK_PIPELINE_CACHE=<path>` | `nv2a.cache` beside the executable | With the above: where compiled pipelines are kept. `0`: nowhere, as with `RECOMP_SETTINGS=0` when this is not set. | `nv2a_vk_pipeline_cache.c` |
| `RECOMP_NV2A_VK_PRESENT_DUMP=<prefix>` | off | With the above: every 120th picture, as the window gets it, to `<prefix>NNNN.bmp`. | `nv2a_vk_present.c` |
| `RECOMP_NV2A_VK_SHOT=<file>` | off | With the above: each line appended to the file is a path, and the next picture the window gets is written there as a BMP, to every path asked for since the last (the last one shown again if the title has drawn none for 100 ms). The file appears once it is whole; a thread of its own writes it. Nothing is read back until a line comes; lines from before the process started are skipped. Lines are appended only, each a path under 260 characters; shots still being written at exit are lost. For tools that drive a run. | `nv2a_vk_present.c` |
| `RECOMP_NV2A_VK_FRAMES_IN_FLIGHT=1-3` | 2 | With `touch` or `never`: frames recorded while the GPU works on earlier ones. | `nv2a_vk.c` |
| `RECOMP_NV2A_VK_VALIDATE=1` | off | With the above: asks for the Vulkan validation layer, where one is installed. | `nv2a_vk.c` |
| `RECOMP_FRAME_CAPTURE=<path>` | off | Frame capture on from the start: while `<path>.go` exists at a flip, or after F8 in the Vulkan renderer's window (on Android, a touch anywhere with the menu shut), saves the next frame's commands and the memory they read to `<path>-<n>.nvcap`, for [`nv2a-replay`](../technical/nv2a-replay.md). The developer options (F1, Frames; on Android the settings menu's Frames tab) switch it on and off while the game runs, with `capture` beside the executable as `<path>` when this is not set. Game data. | `nv2a_capture.c` |
| `RECOMP_FRAME_CAPTURE_FRAMES=N` | 1 | Frames a capture saves, in one file; with `RECOMP_FRAME_CAPTURE_EVERY=K` they are over (N - 1) * K + 1 of the title's frames. The developer options (F1, Frames) set it too. | `nv2a_capture.c` |
| `RECOMP_FRAME_CAPTURE_EVERY=K` | 1 | The frames saved are one in every K of the title's (10 one in every 30: 9 seconds at 30 fps); each after a gap starts with the state again. The developer options set it too. | `nv2a_capture.c` |
| `RECOMP_NV2A_VK_PANEL=off\|line\|graph\|full` | off | Starts with the performance panel off, as a line, with the frame time graph, or with all graphs; F10 changes it, or on Android the settings menu. With `RECOMP_NV2A_VK`, on Windows and Android, in a build with `XBOXRECOMP_IMGUI` ([what it shows](../technical/nv2a-vulkan.md#the-panel)). | `nv2a_vk_panel.cpp` |
| `RECOMP_NV2A_VK_PANEL_MS=<ms>` | 500 | How often the panel sums its numbers and is drawn again with no new picture. The draw test sets 20, so it does not wait on it. | `nv2a_vk_panel.cpp` |
| `RECOMP_PERF_LOG=<s>` | off | A `[PERF]` line every s seconds: where the frames' time went ([what it says](../technical/nv2a-vulkan.md#where-a-frames-time-goes)). Any rasteriser. | `nv2a_perf.c` |
| `RECOMP_LATE_LOG=1\|<folder>` | off | A text file for each stretch with late frames, into `late-frames` beside the executable or the folder: [which step made them late](../technical/nv2a-vulkan.md#which-step-made-a-frame-late). Pause saves the last 10 s. | `nv2a_late.c` |
| `RECOMP_GPU_WAIT_LOG=<s>` | off | `[GPUWAIT]` lines every s seconds: how long the GPU thread waited for a submission, a flip and a trap, how long those waits last, whether D3D's PFB flush came just before a submission, and what its looks on every turn found. | `nv2a_wait_stats.h`, `nv2a_device.c` |
| `RECOMP_GPU_SLEEP=0` | on | The GPU thread sleeps while it waits at a `FLIP_STALL` for the title to complete the flip, woken by that write; D3D's PFB flush is answered at the title's own poll meanwhile. `0`: it looks again without a pause, a host core for as long as the title runs. | `nv2a_device.c`, `kernel_guest_cpu.c` |

## Video output

| Variable | Default | What it does | Where |
|---|---|---|---|
| `RECOMP_FB_WINDOW` | off | Opens a window showing the frame buffer. | `host_window.c`, `host_window_sdl.c` |
| `RECOMP_FB_VA=<va>` | follows the draw surface | Pins the window to one guest address. | `host_window.c` |
| `RECOMP_FB_WINDOW_DUMP_EVERY=N` | 0 | With `RECOMP_FB_DUMP`: dumps what the window shows every N frames. Not once Vulkan has the window (`RECOMP_NV2A_VK_PRESENT_DUMP`). | `host_window.c` |
| `RECOMP_WINDOW_SCALE=1..8` | 2; on Windows as large on a scaled screen (4 at 200%) | Client-area scale, in the screen's own pixels. | `host_window.c`, `host_window_sdl.c` |
| `RECOMP_FULLSCREEN=off\|on` | off | Starts fullscreen (Win32 and SDL presenters). | `host_window.c`, `host_window_sdl.c` |
| `RECOMP_HEADLESS` | off | No window and a dummy audio driver. | `host_window_sdl.c`, `apu_sdl2.c` |
| `RECOMP_CLOSE_KEEPS_RUNNING=1` | off | Closing the window only closes it instead of exiting the process. | `host_window.c` |
| `RECOMP_PRESENT_VSYNC=mailbox\|fifo\|adaptive\|immediate` | fifo | How the Vulkan window waits for the display ([which](../technical/nv2a-vulkan.md#the-window)); `immediate` does not wait. The SDL presenter knows only `immediate` (vsync off) and the rest (on). | `host_window_sdl.c`, `nv2a_vk_present.c` |
| `RECOMP_PRESENT_DRAW=0\|1` | 1 on Android, else 0 | The Vulkan window's picture is drawn into its image, scaled and through the display palette at once, in place of a pass, a clear and a blit ([why](../technical/nv2a-vulkan.md#the-window)). | `nv2a_vk_present.c` |
| `RECOMP_PRESENT_FILTER=point\|linear` | linear | How the Vulkan window scales a picture to its size. | `nv2a_vk_present.c` |
| `RECOMP_PRESENT_SIZE=picture\|window` | picture | Android: `picture` gives the system an image only as large as the title's picture needs, at least half the screen each way, and the system enlarges it; `window` fills the screen itself, to compare. Always `window` with `RECOMP_PRESENT_FILTER=point`. | `nv2a_vk_present.c` |
| `RECOMP_PRESENT_SMOOTHING=off\|fxaa\|smaa` | off | Smooths the edges of the finished picture, text too ([how](../technical/nv2a-vulkan.md#the-window)). Also in the settings menu (Esc), as Edge smoothing. | `nv2a_vk_smooth.c` |
| `RECOMP_VIDEO_WIDESCREEN=off\|on` | on with the Vulkan renderer, else off | The console's widescreen setting, as the title reads it; wins over the renderer's. This does not resize the host window or renderer output. | `kernel_xbox.c` |
| `RECOMP_VIDEO_480P=1` | off | Advertises the 480p EEPROM flag to the title. This does not change host presentation by itself. | `kernel_xbox.c` |
| `RECOMP_VIDEO=<letters>` | off | Adds dashboard video flags: `l` letterbox, `p` 480p, `h` 720p, `i` 1080i. The title only reads them. | `kernel_xbox.c` |

## Audio

See the [APU](../../src/apu/README.md) and [DirectSound](../../src/audio/README.md) module references.

| Variable | Default | What it does | Where |
|---|---|---|---|
| `RECOMP_APU_TRACE` | off | Voice statistics and host playback accounting, written by a logger thread so the audio never waits on stderr. | `apu_core.c`, `apu_vp.c` |
| `RECOMP_APU_TRACE_REGS` | off | A line for every APU register access. Thousands a second: slows the title's audio interrupt. | `apu_core.c`, `apu_mmio_hook.c` |
| `RECOMP_AUDIO_HOST` | off | Host playback accounting without the rest of the trace. | `apu_core.c` |
| `RECOMP_APU_RING` | off | Ring monitor: finds a streaming writer that falls behind the play cursor. | `apu_vp.c` |
| `RECOMP_APU_SOLO=<voice>` | off | Mutes every other voice, to find where a sound comes from. | `apu_core.c` |
| `RECOMP_APU_VOICE_DUMP=<voice\|all>`, `RECOMP_APU_VOICE_DUMP_FILE=<file>` | off | Dumps voices as raw PCM to that file (`all`: `<file>.<voice>.raw` for each). | `apu_vp.c` |
| `RECOMP_APU_AUDIT=N` | off | Every N seconds, prints the voices on each list (2D, 3D, MP). | `apu_vp.c` |
| `RECOMP_APU_RACE_DUMP=1` | off | The race counters always run: a title's voice method landing while the frame thread works on that voice, and the interrupt line out of step with the status register. The first of each kind logs an `[APU-RACE]` line, and the totals follow every 5 s while they change, with the count of voice starts and how long `VOICE_ON` leaves a voice listed and not yet active. This adds a voice dump to each first. | `apu_vp.c`, `apu_core.c` |
| `RECOMP_APU_RACE_WIDEN=<us>` | off | Holds those races' windows open, to reproduce one and to prove a fix: `VOICE_ON` waits that long (at most 5000) between listing its voice and making it active, and the frame thread 1 us before each write-back. Changes timing on purpose. | `apu_vp.c` |
| `RECOMP_APU_SSL_LOG=<voice\|all>` | off | A timed `[SSL]` line per stream-voice event (segment list written, list finished, voice dry and back, pause) and per interrupt delivery: a title's refills against what the voice plays. | `apu_vp.c`, `apu_core.c` |
| `RECOMP_AUDIO_WAV=<path>` | off | Records exactly what the device is given. | `apu_core.c` |
| `RECOMP_AUDIO_WAV_SECS=N` | unlimited | Caps the recording. | `apu_core.c` |
| `RECOMP_AUDIO_STATS` | on | The audio smoke test (`apu_stats.h`): a counter per thing that can make the sound pop or break up, grouped by where the cause lies (host device, APU timing, the title held up, stream supply, the output signal), for the Glitches tab of the F1 menu. The frame thread only counts and copies its period; the waveform checks run on a below-normal thread. `0` turns it off, for A/B runs. | `apu_stats.c` |
| `RECOMP_AUDIO_STATS_LOG=<s>` | off | An `[AUDIO-STATS]` line of the totals every s seconds, through the buffered trace. | `apu_stats.c` |
| `RECOMP_AUDIO_EVENTS=<file>` | off | Every smoke-test event as it is counted, in run seconds, written by the analysis thread: the same record a mark gives, for headless runs. | `apu_stats.c` |
| `RECOMP_AUDIO_MARK_DIR=<dir>` | `runs/audio-marks` | Where a mark (`xbox_AudioMark`, Pause in the renderer) saves the last 10 s of sound (stereo or 5.1, as played), the events of the minute before, the voices mixed in the last second and pad 0's presses as a `RECOMP_PAD_SCRIPT`. | `apu_stats.c` |
| `RECOMP_AUDIO_MARK_AT=<s>[,<s>...]` | off | Marks at those run seconds, as if Pause were pressed: a scripted run saves the sound, events and voices where a signature was seen. | `apu_stats.c` |
| `RECOMP_APU_HRTF` | on | `0` turns HRTF for 3D voices off. | `apu_vp.c` |
| `RECOMP_APU_DSP_ACK` | auto | DSP doorbell acknowledgement: `auto` derives it, `0`/`off` disables, or a list of addresses. With `auto`, the effects commands it acknowledges also load the title's GP effects (reverb, crosstalk): a chain `tools/apu/gp_fx_gen.py` translated at regen time, matched by the uploaded code's hash. Bins 0-5 are then the GP's outputs, mixed to stereo as DirectSound's EP does; with no chain, every bin is mixed down. While playing, "DSP effects" in the DSP tab of the F1 menu switches them between heard and bypassed (they keep running), to compare. | `apu_dsp.c`, `apu_gp.c` |
| `RECOMP_APU_GP_DUMP` | unset | A folder: each effects command is logged and GP X and Y memory after it is written there as `gpNN.bin` (the first 64), for offline analysis. The folder is made if missing; its parent must exist. | `apu_gp.c` |
| `RECOMP_APU_MIXBIN_CAPTURE` | unset | A file: every frame's 32 mixbins as the VP leaves them, before the effects, written by a background thread (about 6 MB a second; frames are dropped, and counted, rather than holding the audio up). `tools/apu/mixcap_render.py` turns chosen bins, or a mixdown, into a WAV. What the title sends its effects goes to `<file>.fx`, to run them again offline. | `apu_mixcap.c` |
| `RECOMP_APU_MIXBIN_CAPTURE_POINT=before\|after` | before | Takes the mixbins before or after the effects. After them, bins 0-5 are the speakers. | `apu_mixcap.c` |
| `RECOMP_APU_MIXBIN_CAPTURE_SECS` | unset | Stops the capture after that many seconds of audio. | `apu_mixcap.c` |
| `RECOMP_AUDIO_BUF_COUNT`, `RECOMP_AUDIO_BUF_SAMPLES` | built-in | Device buffer count and size. | `apu_sdl2.c`, `apu_xaudio2.c` |
| `RECOMP_AUDIO_MUTE=1` | off | Sets the output's volume to 0 on the same device clock, so a test run sounds nothing and keeps its timing. | `apu_xaudio2.c` |
| `RECOMP_AUDIO_SETTING=<word>` | from the output below | For tests: another word as the console's audio setting, which the title reads (`XC_AUDIO`): 0 stereo, 1 mono, 2 surround, plus 0x10000 Dolby Digital, 0x20000 DTS. The output does not change. | `kernel_xbox.c` |
| `RECOMP_AUDIO_OUTPUT=stereo\|5.1` | stereo | The sound's one choice (`[sound] output` in `settings.ini`), what the title is told and what the device gets, from the next start. Stereo: the title reads stereo, and its sound is folded down here as the console does, to two channels. 5.1: it reads surround with Dolby Digital (0x10002), and the six channels go to Windows as they are. In 5.1 a title with a translated effects chain is heard as its bins 0-5 (FL FR C LFE and the surround pair, sent as Windows' side surrounds), the LFE included; with no chain, its stereo mix is on the front pair. Windows places the channels on the device's speakers, and on a stereo device folds them down with the console's weights (centre and surrounds at -3 dB, no LFE). The WAV dump and the meters stay the stereo mix. Windows only; SDL2 stays stereo. | `apu_xaudio2.c`, `apu_core.c` |

## Input

See [xbox_input](../../src/input/README.md).

| Variable | Default | What it does | Where |
|---|---|---|---|
| `RECOMP_KEYBOARD=off\|on` | off | Keyboard acts as a controller (`[input] keyboard` in `settings.ini`). | `keyboard.c`, `usb_gamepad.c` |
| `RECOMP_MKB` | off | Keyboard-and-mouse layer (Enter is Start; Esc is the settings menu's); tuned by the variables below. | `mkb_input.c` |
| `RECOMP_MKB_SENS`, `RECOMP_MKB_DZ`, `RECOMP_MKB_ACC`, `RECOMP_MKB_FULL`, `RECOMP_MKB_INVERT_Y`, `RECOMP_MKB_SWAP_STICKS` | built in | The keyboard-and-mouse layer's tuning, over `settings.ini`'s `[mouse]` (`sens=`, `dz=`, `acc=`, `full=`, `invert_y=`, `swap_sticks=`). | `mkb_input.c` |
| `RECOMP_PAD_MENU_MS` | 750 | How long a pad's Back button is held, in milliseconds, to open or close the Vulkan renderer's settings menu (as Esc). A shorter press goes to the title when it is released, Back with Start at once. `0`: Back is always the title's. | `pad_hold.c` |
| `RECOMP_KEY_TRACE` | off | Prints the first 40 key-downs. | `keyboard_sdl.c`, `host_window.c` |
| `RECOMP_INPUT_DIAG` | off | Reports whether the input chain is wired. | `usb_gamepad.c` |
| `RECOMP_RUMBLE=on\|console\|off` | on | Rumble (`[input] rumble` in `settings.ini`); `console` maps it as a console pad's motors respond ([the Rumble tab](../technical/nv2a-vulkan.md), F1, switches that while playing, not kept). | `ohci.c`, `rumble_map.c` |
| `RECOMP_RUMBLE_MAP_LARGE`, `RECOMP_RUMBLE_MAP_SMALL`, `RECOMP_RUMBLE_CURVE` | 30, 20, 3.5 | With `console`: where each motor starts, in percent, and the curve above it (1 to 8). | `rumble_map.c` |
| `RECOMP_USB` | off | Enables the USB controller model. | `ohci.c` |
| `RECOMP_USB_PADS=1..4` | 1 | Number of pads plugged. | `ohci.c` |
| `RECOMP_USB_PORT=0..3` | 2 with four ports | Root port the pad appears on. | `ohci.c` |
| `RECOMP_USB_HC`, `RECOMP_USB_NDP` | model default | Host-controller selection and port count. | `ohci.c` |
| `RECOMP_USB_STATS` | off | Every 5 s, prints the USB transfers done. | `ohci.c` |
| `RECOMP_USB_TRACE`, `RECOMP_USB_STATS` | off | Controller trace; completions every 5 s. | `ohci.c` |
| `RECOMP_PAD_LIVE=<file>`, `RECOMP_PAD_SCRIPT`, `RECOMP_PAD_PRESS` | off | Test input: a file read live, a script, or a periodic press. | `usb_gamepad.c` |
