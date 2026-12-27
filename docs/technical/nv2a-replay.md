# Replaying a Captured Frame: `nv2a-replay`

`tools/nv2a_replay` draws a captured frame's commands again, offline, with
the executor's own code: to see a frame on Vulkan and on the CPU rasteriser,
time it, save its pictures, or find the draws behind a wrong pixel.
`nv2a-replay --help` lists the options.

## Capturing

F8 in the Vulkan renderer's window, or the renderer's menu (Debug, Frame
capture), saves the next frames' commands and the memory they read to
`capture-<n>.nvcap` beside the executable; the menu sets how many frames,
and one in how many, and has a button for where there is no F8 (Android). As a
capture starts, everything drawn so far is copied to guest memory, once: the
game stops for a moment. `RECOMP_FRAME_CAPTURE=<path>` turns it on from the
start ([environment variables](../runtime/environment-variables.md)).
A capture is game data: keep it out of every repository.

A capture holds the commands twice: as the executor ran them, and as the
pushbuffer walk read them from the ring, with each word's address, the
walk's position when the capture started and the PUT of each walk. The
replay puts the ring's words back and runs the game's own walk
(`nv2a_pb_walk.c`) up to each PUT, so a pass times what the game's GPU
thread does: packets, jumps and runs as the title sent them. Memory saved
in the middle of a walk that changes what the walk saved earlier stops the
walk at the word under way first; the summary counts those as "walks cut
short". `--words` plays the executed commands one by one instead, as for
captures made before the ring was saved; `--skip`, `--watch` and `--list` imply it.

## Building

Build the replay from the toolkit commit the game was built with: the
capture format changes with the toolkit, and an older replay stops at
`bad record N`. It is a target of `tests/nv2a_capture`:

```
cmake -S tests/nv2a_capture -B build-replay -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_TOOLCHAIN_FILE=<toolkit>/cmake/llvm-mingw.cmake -DLLVM_MINGW=<llvm-mingw> -DXBOXRECOMP_NV2A_VK=ON -DXBOXRECOMP_VULKAN_INCLUDE=<vulkan headers>
cmake --build build-replay --target nv2a-replay
```

## Options

| Option | What it does |
|---|---|
| `--mode draw` | the CPU rasteriser, into the replay's own memory (default). A build without `nv2a_soft.c` has none, and its default is `vulkan` |
| `--mode vulkan` | the Vulkan rasteriser (built with `XBOXRECOMP_NV2A_VK`) |
| `--mode walk`, `transform` | commands only, or with vertices transformed on the CPU: for timing |
| `--repeat N` | N passes. On vulkan a pass ends before the GPU does: read the mean, over all but the first two |
| `--bmp F` | the frame shown by the last flip, from guest memory, in the format it was drawn in |
| `--frames P` | every frame shown, as `P0000.bmp`, `P0001.bmp`, ...; the prefix may name a folder, which must exist |
| `--full` | `--bmp`'s and `--frames`' pictures at the drawing scale, from the card (vulkan only; fails if the card has none) |
| `--raw F`, `--expect F` | the last frame's pixels from guest memory, raw, whole rows; `--expect` compares with a `--raw` file and exits 1 if a pixel differs |
| `--mem VA BYTES F` | guest memory at `VA` (hex) after the last pass: a target the frame drew into and sampled |
| `--skip F:A[-B],...` | leaves out draws A to B of frame F (`*`: every frame), up to 64 ranges; may be given again |
| `--watch X,Y,W,H[,VA]` with `--watch-frames N,...` | which draws made each pixel of the region, in up to 16 frames |
| `--list N`, `--list-methods` | what each draw and clear of frame N was given: surface, vertex arrays, textures, blending, depth, stencil, combiners; and every command between them, less vertex data and program constants |
| `--words` | the executed commands one by one, not the ring through the game's walk |
| `--textures D` | the title's textures into the folder `D`, and how they are sampled into `D/textures.txt` (vulkan only; [below](#the-titles-textures)) |
| `--sample F` | where the replay is, 4000 times a second over all passes, as lines of a count and an address relative to the exe, or a DLL's name and an address in it (x64 Windows): a profile without a profiler. Look the addresses up in the replay's `.pdb`; its sampling thread spins a core of its own |

Frames count flips from 0, draws count `SET_BEGIN_END` from 0 in each
frame: `--frames`, `--skip`, `--watch` and `--list` use the same numbers. With
`--repeat`, the pictures and `--watch` come from the last pass. Both wait
for the GPU in the middle of a pass, so time a capture without them.

Exit status: 0 done, 1 nothing was shown, a picture could not be saved or
a pixel differs, 2 bad arguments (named on stderr) or an unreadable file,
77 no Vulkan.

The code is in parts, each a file of `tools/nv2a_replay` (`replay.h` lists
them): the runtime the executor links against, the capture file, a pass,
the shown picture, `--watch`, `--list`, and the options.

## The title's textures

`--textures D` saves the 2D textures a capture uses, to see what they are, how
they are sampled, and whether a game's own program finds them all
([larger textures](nv2a-vulkan.md#textures-made-larger): the ids are the names
of its files). Not cubes, volumes, those with signed channels or a border, nor
what the GPU drew. Numbers are 32-bit, little-endian; the files are game data.

- `D/<id>.tex`: `XTEX`, width, height, levels, block (0: 0xAARRGGBB dwords;
  1, 2, 3: BC1, BC2, BC3), then every level, the largest first, rows tightly
  packed.
- `D/textures.txt`: a line for each way a texture was sampled: id,
  `SET_TEXTURE_ADDRESS`, `SET_TEXTURE_FILTER` (hex), draws, and how many of
  them tested depths (0: most likely a menu or the HUD).

## Finding a draw

- **Wrong on Vulkan only?** Replay with `--mode vulkan` and `--mode draw`.
  The two disagreeing points at the Vulkan renderer; both wrong, at what the
  title sent or the executor.
- **A flicker or a one-frame glitch:** `--frames` gives each frame of the
  capture. At a scale of 2 or more with supersampling, it averages away
  what is one sample wide (two surfaces fighting over depth, far off):
  `--frames P --full` keeps it, at 15 MB a frame at 4x.
- **Which draw?** `--watch` reads the region's colours after every draw and
  clear of the frames given, as the title would read them, and keeps for
  each pixel the last draw that wrote it without blending (so a full-screen
  glow does not hide it). For the pixels that end otherwise than in the
  first frame, it lists the draws they came from in each frame and how many
  pixels each changed. Colours only: depths stay on the card. Each read
  waits for the GPU; a frame of about 1,100 draws takes a second or two.
- **What was it given?** `--list` with that frame: the state of each draw, by the
  same numbers.
- **Confirm it:** `--skip` that draw, with `--frames`, and look.

```
nv2a-replay capture-1.nvcap --mode vulkan --frames out/c1-
nv2a-replay capture-1.nvcap --mode vulkan --watch 300,200,40,40 --watch-frames 0,1
nv2a-replay capture-1.nvcap --mode vulkan --skip 1:10 --frames out/skip-
```
