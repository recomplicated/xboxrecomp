# xboxrecomp (recomplicated fork)

Turns original Xbox games into native PC programs: it translates a game's
executable to C and supplies the kernel, graphics, sound and input the game
expects.

This is a fork of [sp00nznet/xboxrecomp](https://github.com/sp00nznet/xboxrecomp),
based on v0.18.0. It no longer follows upstream's releases, but picks upstream
commits one at a time. [FORK.md](FORK.md) lists every commit.

There is no game data here. You need your own disc.

## What is different

- **One guest CPU:** threads, interrupts and DPCs share one virtual CPU under a
  console-like scheduler. This is the only threading model.
- **One memory model:** every kind of guest memory has its own physical
  addresses, freed memory is given back, and there are no RAM mirrors.
- **GPU timing:** one pushbuffer walk. Flips, fences and vblanks complete through
  the console's own registers and interrupts, without the old workarounds.
- **Vulkan renderer:** draws from the pushbuffer, with up to 5x resolution,
  antialiasing, widescreen and upscaled textures.
- **Sound:** DirectSound's DSP effects are translated to C, with voice pitch,
  filters and envelopes as on the console, in stereo or 5.1.
- **Kernel:** file, event, timer and thread calls return what a real Xbox
  returns, checked with test programs run on one.
- **Translator:** the disassembler and translator are also in Rust, with the same
  output as the Python. C++ exceptions reach their catch blocks.
- **For players:** in-game settings menu, performance panel, keyboard layouts,
  rumble mapping and mods.
- **For debugging:** frame capture with offline replay, and logs of what made a
  frame late.
- **Android:** early support for the renderer, sound and gamepads.

## Games tested

| Game | State |
|---|---|
| [Burnout](https://github.com/recomplicated/first-degree-burns), [Burnout 2](https://github.com/recomplicated/second-degree-burns) | Playable |
| [Burnout 3](https://github.com/recomplicated/third-degree-burns), [Burnout Revenge](https://github.com/recomplicated/fourth-degree-burns) | Playable, released |
| Dead or Alive Xtreme Beach Volleyball, Fable, Halo, MechAssault, OutRun 2 | Playable |
| Splinter Cell | Playable; Training and Tbilisi tested |
| Fable: The Lost Chapters | Starts a new game; little tested beyond that |
| Metal Slug 3 | Early: menus and the start of Mission 1 |

## Building

This repository builds libraries, not a game. Each game has a repository of its
own that builds against it; [Burnout 3's build steps](https://github.com/recomplicated/third-degree-burns/blob/main/docs/building.md)
show the whole process.

## Documentation

- [Getting started](docs/GETTING_STARTED.md): from a game's executable to a running port
- [Documentation index](docs/INDEX.md): everything else
- [Environment variables](docs/runtime/environment-variables.md): every `RECOMP_*` switch
- [Upstream's README](https://github.com/sp00nznet/xboxrecomp/blob/v0.18.0/README.md): the pipeline explained, a FAQ and the changelog up to v0.18.0

## License

[MIT](LICENSE), except parts of `src/apu/` and `src/nv2a/`, which come from
[xemu](https://github.com/xemu-project/xemu) and are
[LGPL-2.1-or-later](LICENSES/LGPL-2.1.txt). [NOTICE](NOTICE) lists those files and
the other third-party code. [CONTRIBUTORS.md](CONTRIBUTORS.md) credits the people
behind the toolkit.
