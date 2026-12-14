# Memory regressions

The guest heap and the memory bridge, checked against the bugs they had. Like
`tests/kernel_bridge`, it needs no title and no game files: it runs the real
memory layout on the small synthetic XBE from `tools/conformance` and calls the
kernel through the thunk dispatcher.

```
cmake -S tests/memory_regressions -B build/memory-regressions -A x64
cmake --build build/memory-regressions --config Release
ctest --test-dir build/memory-regressions -C Release --output-on-failure
```

One test per mode, one process each, because the switches are read once and cached:

| Test | What it checks |
|---|---|
| `memory_regressions_default` | No switch set: memory model 2, as every title gets it. The first table below. |
| `memory_regressions_ext_vma` | `RECOMP_EXT_VMA=1`. The second table. |
| `memory_regressions_ext_vma_128` | `RECOMP_EXT_VMA=1` on a 128 MB map: the tracker has the range above the arena. |

## The default

Each check fails without the change it came with.

| Check | Without it |
|---|---|
| The heap, the main stack and the toolkit region are in the arena above RAM, and a heap address is its own physical number | (memory model 2) A heap page and a window page could share a physical number, and a device had to guess which was meant. |
| A 16-byte request after a 2 MB free takes 16 bytes | The whole 2 MB block, so a few thousand small requests drain the heap. |
| The rest of that block is still available | Not reachable: it went with the first request. |
| Freeing three neighbours in the order first, second, third merges all three | The third never joins: the merge of the first two left an empty slot that the neighbour search stopped at. |
| `NtFreeVirtualMemory(MEM_RELEASE)` on memory the heap supplied returns it | `STATUS_UNSUCCESSFUL`. The 32-bit guest slot went to the host `VirtualFree` as a pointer, so nothing came back. |
| A page `MEM_DECOMMIT` then `MEM_COMMIT` again reads as zero; its neighbours keep their data | The old contents: both calls were no-ops on heap memory, while the console hands recommitted pages back zeroed. |
| `MmFreeContiguousMemory` gives a contiguous block back and the next request of that size reuses it | Nothing came back: the address went to the general heap, which does not own it, so a title that frees and reloads a scene runs the 64 MB window out. |
| The window fills from the top, as the console's kernel fills it, and keeps the megabyte below 16 MB for requests that must be there | XDK D3D's visibility-test report pages (asked for below 16 MB) failed once the low window was full. |
| `MmQueryStatistics` is RAM less what the console would be using | The host's free memory, which says nothing about the title's. |

## `RECOMP_EXT_VMA`

A title that reserves a specific address above the arena and checks it got that
address back. Without the switch the request is satisfied from the heap at a
different address; the title notices and fails, and touching the address it
asked for faults.

| Check | Without it |
|---|---|
| Reserve at `0x76000000` returns `0x76000000` | The heap's address. |
| Commit inside it succeeds and the memory is usable | Access violation: nothing backs that host address. |
| Query reports the committed part `MEM_COMMIT`, the rest `MEM_RESERVE`, one allocation base | "Everything above RAM is free", so a scanner is handed live memory. |
| Reserving the same range again is `STATUS_CONFLICTING_ADDRESSES` | A second grant. |
| `0x10000000`, where a RAM mirror used to be, can be reserved | (the mirrors are gone: the console has none) |
| `base = 0` still comes from the heap | (unchanged) |
| Release, then query, then reserve again works, and the memory is zero | (n/a) |

The tracker reserves host memory at guest address plus the layout's offset, and
stops at the first thing the host has there. On Windows with the image mapped at
`0x10000` that is `KUSER_SHARED_DATA`, so the tracked range ends at
`0x7FFD0000`, not `0x7FFE0000`; the startup line says where it ended. If the host
range is taken earlier still, link the title with `/DYNAMICBASE:NO` so the
loader does not place modules in the low 2 GB.

## What it does not cover

Titles. It shows the allocator and the tracker do what they should; it does
not show any particular title runs better with them.

The block table's lock is not exercised: nothing here allocates from two
threads.
