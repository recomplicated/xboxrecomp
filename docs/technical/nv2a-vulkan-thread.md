# Vulkan rasteriser: the Vulkan calls on a thread of their own

`src/nv2a_vk/nv2a_vk_record.[ch]`. The executor's thread reads the title's commands, looks
up textures, picks pipelines and copies vertices. The calls that fill command buffers,
submit them and hand a picture to the window are made by another thread, so the executor
reaches the title's flip sooner. The picture is the same, byte for byte.

    executor                              Vulkan thread
    reads commands, looks up textures,    takes calls from the ring, in order
    picks pipelines, copies vertices  ->  makes them, submits,
    writes each Vulkan call to a ring     hands the picture to the window

## How

- **One function a call** (`recCmdDrawIndexed` for `vkCmdDrawIndexed`, and so on), used by
  `nv2a_vk.c` only. With the thread off it makes the call at once; there is no second
  renderer.
- **The ring** is 4 MB. An entry holds the arguments and what they point to, in one piece,
  so the pointers in it are right from the start. A command larger than half the ring is
  made at once, after all before it.
- **One order.** Begin, end, reset, submit and "show this picture" go through it too. The
  thread decides nothing and never touches the title's memory.
- **Handed over** at the end of each pass, at each submission and shown picture, and after 64
  draws. The executor's side looks for 50 us before it
  sleeps, the thread for 10: most of its looks are in vain.
- **The executor keeps** the making of images, views, samplers and pipelines, and the writing
  of descriptors, which Vulkan allows beside recording. The window's thread records its own
  commands directly.

## Where the two meet

| Place | What happens |
|---|---|
| waiting for an old frame's fence | first until that frame's submission was made, normally long ago |
| images and views destroyed | after that fence, which covers the recording too |
| copies back, a full stream buffer or query pool | submitted through the ring, waited for, then the fence |
| visibility answers | may wait for a number not submitted yet, which Vulkan allows; they look once a second whether it will ever come |
| `nv2a_vk_wait`, the timing of passes | the ring is emptied first |
| a submission fails | known at the next one; pictures not shown yet are dropped |

On a card with one queue the window's submission waits for the frame's number, and would
wait for ever if it went in first. So the picture goes through the ring, behind the
frame's submission, on every card.

## The switch

`RECOMP_NV2A_VK_RECORD_THREAD`, on by default, on every system. Only with copy-back `never`:
with `touch` and `always` the executor waits for copies all the time, and each would cost two
more thread switches. A title turns it off for itself with the variable's default.

The panel and the `[PERF]` line have the thread's work for a frame, how far behind the flip it
came to the picture, and how long the executor waited for it. A late frame that is its fault
is called "Vulkan" ([which step made a frame late](nv2a-vulkan.md#which-step-made-a-frame-late)).

## Tested

`tests/nv2a_vk`: every drawing test with the thread (`nv2a-vk-recorded.*`), and again with a
ring of 8 KB and a thread that stops now and then (`nv2a-vk-recorded-late.*`), so that it is
always full or far behind; the window, with two queues and with one. Without the variable the
drawing tests run with the thread off.

## Measured

The demo race of one title and a scripted drive in another, 2026-12-29; the mean of the
valid runs, their number in brackets. Late: frames over 1.5 refreshes in 43 s, for each run.

| | Executor, off -> on | Frames per second | Late, off / on | Processor time |
|---|---|---|---|---|
| tablet (Mali-G68), scale 2 | 12.5 (2) -> 9.0 ms (3) | 57.5 -> 59.8 | 104, 103 / 2, 3, 2 | +14% |
| the same, scale 1 | 11.5 (2) -> 8.7 ms (2) | 59.1 -> 59.9 | 29, 25 / 2, 1 | |
| handheld (Adreno 740), scale 2 | 10.3 (2) -> 8.8 ms (2) | 59.5 -> 59.7 | 16, 20 / 7, 5 | +19% |
| another title, tablet, scale 1 | 9.3 (2) -> 5.2 ms (2) | 59.2 -> 59.4 | no clear difference | |

The battery's current was not higher with it on either device. On the tablet the thread
worked 3.5 to 4.5 ms a frame on 400 to 600 KB of calls, and the executor never waited for it.

On a PC the drivers take less for a call, so there is less to gain. Recorded routes, one run
each way, 17 seconds at the same spot, all at their full rate; ms a frame of the executor:

| | Titles | Off -> on | The thread's own work |
|---|---|---|---|
| Windows, RTX 3080 | six | 2.75 -> 2.54 to 5.64 -> 4.99: 8 to 14% less | 0.3 to 0.7 |
| Proton, i7-4790 and RX 480 | four | 6.27 -> 5.42 to 11.19 -> 9.54: 9 to 15% less | 0.7 to 1.7 |

## Not chosen

- **Reading commands on one thread, all drawing on another.** A larger gain, but the title may
  change vertices and textures once its commands count as read, so all of it would need
  copying or waiting. This is the smaller half of it and does not stand in its way.
- **Several threads recording parts of a frame.** A draw depends on what the ones before left
  set, and more command buffers mean more passes, which cost a tablet's GPU most.
