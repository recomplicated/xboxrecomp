# xbox_kernel — Xbox Kernel Replacement Layer

Replaces all 371 Xbox kernel exports (347 function ordinals + 24 data exports) with Win32 equivalents. This is the foundation layer that every recompiled game needs — it provides memory layout, file I/O, threading, synchronization, and hardware abstraction.

All 371 ordinals are routed: every export now has either a per-ordinal `bridge_*` wrapper (real implementation or a documented stub) or a kernel data export entry. Verified by `tools/kernel_audit/test_bridge_ordinals.py`, which cross-checks routing, argument sizes, and data exports against the reference export table.

## Files

| File | LOC | Purpose |
|------|-----|---------|
| `kernel.h` | 829 | Master public header — all types, constants, and function prototypes |
| `xbox_memory_layout.h` | 204 | Memory layout constants and API |
| `xbox_memory_layout.c` | 1551 | Memory mapping (RAM, the arena, the device windows), guest registers |
| `nv2a_device.c` | 992 | The NV2A's registers and the GPU thread that answers them |
| `mmio_traps.c` | 379 | Device registers whose accesses fault: AC'97 reset, APU, USB |
| `guest_heap.c` | 868 | The heap, thread stacks and TIBs, the contiguous window's pages |
| `guest_watch.c` | 655 | Debugging: `RECOMP_WATCH`, `RECOMP_PEEK` and the watchdog |
| `guest_jumps.c` | 147 | The title's setjmp, longjmp and C++ exceptions |
| `kernel_bridge.c` | 8,390 | Core dispatcher — thunk table, ICALL resolution, all 371 per-ordinal bridges, kernel data exports |
| `kernel_file.c` | 834 | File I/O — NtCreateFile, NtReadFile, path translation |
| `kernel_thread.c` | 344 | Threading — PsCreateSystemThreadEx, thread priorities |
| `kernel_sync.c` | 547 | Synchronization — events, semaphores, mutexes, critical sections |
| `kernel_memory.c` | 323 | Memory allocation — MmAllocateContiguousMemory, page alloc |
| `kernel_rtl.c` | 334 | Runtime library — string ops, memory copy, ANSI/Unicode conversion |
| `kernel_hal.c` | 453 | Hardware abstraction — PCI, timers, DPC, IRQLs |
| `kernel_crypto.c` | 409 | Cryptography — SHA1, RC4, HMAC |
| `kernel_thunks.c` | 414 | Thunk layer for recompiled code → kernel dispatch |
| `kernel_ob.c` | 126 | Object manager — handle table, reference counting |
| `kernel_io.c` | 242 | Device I/O control |
| `kernel_path.c` | 199 | Xbox path parsing (`\Device\CdRom0\` → Windows path) |
| `kernel_pool.c` | 49 | Pool memory allocator |
| `kernel_xbox.c` | 121 | Misc Xbox APIs (XeLoadSection, etc.) |

## Memory Layout

The Xbox has 64 MB of unified RAM. RAM is a section (`CreateFileMapping`)
mapped at guest 0 with `MapViewOfFileEx`, so other views can show the same
pages. The XBE's sections are copied to their own addresses in it. Above RAM
is the arena (memory model 2, `guest_phys.c`), guest address space with host
storage of its own:

```
Xbox VA Range          Purpose                  Size
─────────────────────────────────────────────────────
0x00010000-...         XBE header and sections  the image
R = end of RAM         toolkit region (arena foot)
R+0x40000              Kernel data exports      128 KB
R+0x60000              TLS area                 64 KB
R+0x80000              Stack (8 MB, grows down) 8 MB
R+0x880000-heap top    Heap                     to 256 MB, less the image's numbers
0x80000000             contiguous window        64 MB, storage of its own
```

`R` is the toolkit region base, `g_xbox_region_base`. The top of the arena is
a second view of RAM from 0 to the end of the image: the image's physical
numbers. Docs: `docs/technical/memory-layout.md`,
`docs/technical/memory-experiment.md`.

### Why CreateFileMapping?

A section can be mapped more than once, and every view shows the same bytes:
the tiled aperture (a view of the contiguous window's section) and the
image's physical numbers (a view of RAM's) rely on it. `VirtualAlloc` would
give separate copies. There are no RAM mirrors: the console has none in
virtual address space.

### Global State

```c
// Defined in xbox_memory_layout.c, used everywhere
extern ptrdiff_t g_xbox_mem_offset;  // Add to Xbox VA → get native pointer

// Simulated x86 registers (the register model)
extern uint32_t g_eax, g_ecx, g_edx, g_esp;  // Volatile
extern uint32_t g_ebx, g_esi, g_edi;          // Callee-saved
extern uint32_t g_seh_ebp;                     // SEH frame pointer
```

### API

```c
// Initialize — call FIRST before anything else
BOOL xbox_MemoryLayoutInit(const void *xbe_data, size_t xbe_size);
void xbox_MemoryLayoutShutdown(void);

// Query
void     *xbox_GetMemoryBase(void);    // Native pointer to Xbox VA 0
ptrdiff_t xbox_GetMemoryOffset(void);  // g_xbox_mem_offset value
int       xbox_GuestMapped(uint32_t va, uint32_t bytes); // RAM, arena or window

// Heap (in the arena; freed blocks are reused)
uint32_t xbox_HeapAlloc(uint32_t size, uint32_t alignment);
void     xbox_HeapFree(uint32_t xbox_va);
```

### Customizing for Your Game

Edit `xbox_memory_layout.h` to match your XBE's section layout:

```c
#define XBOX_TEXT_VA       0x00011000   // From XBE section headers
#define XBOX_TEXT_SIZE     2863616      // .text section size
#define XBOX_RDATA_VA      0x0036B7C0   // .rdata section
// ... etc
```

The `xbe_parser` tool outputs these values for any XBE.

## Kernel Thunk Table

The Xbox kernel exposes functions via ordinal numbers. Games import them through a thunk table at a fixed address. We reproduce this:

```c
// The thunk table lives at the same Xbox VA as the original
#define XBOX_KERNEL_THUNK_TABLE_BASE  0x0036B7C0
#define XBOX_KERNEL_THUNK_TABLE_SIZE  147

// Each entry maps ordinal → function pointer (as synthetic VA)
extern ULONG_PTR xbox_kernel_thunk_table[147];
```

### Initialization

```c
xbox_kernel_init();         // Populate thunk table with ordinal → function mappings
xbox_kernel_bridge_init();  // Write thunk entries into Xbox memory, set up kernel data area
```

### Kernel Data Exports

Some kernel ordinals are data exports (not functions). We allocate a kernel data area:

```c
#define XBOX_KERNEL_DATA_BASE  (g_xbox_region_base + XBOX_REGION_KDATA_OFF)  /* 0x00740000 for a small image */

// Offsets within the data area
#define KDATA_HARDWARE_INFO     0x000  // XBOX_HARDWARE_INFO struct
#define KDATA_KRNL_VERSION      0x010  // XBOX_KRNL_VERSION struct
#define KDATA_TICK_COUNT        0x020  // KeTickCount (updated by timer)
#define KDATA_HD_KEY            0x030  // XboxHDKey (16 bytes)
#define KDATA_EEPROM_KEY        0x050  // XboxEEPROMKey (16 bytes)
// ... more at documented offsets
```

## File I/O

Xbox file I/O uses NT-style APIs (NtCreateFile, NtReadFile). We translate Xbox paths to Windows:

```
Xbox Path                    → Windows Path
───────────────────────────────────────────────
\Device\CdRom0\Data\foo.dat → <game_dir>\Data\foo.dat
D:\Data\foo.dat              → <game_dir>\Data\foo.dat
T:\save.dat                  → <save_dir>\save.dat
Z:\cache.dat                 → <save_dir>\cache\cache.dat
```

### Path Setup

```c
// Call early — before game tries to open files
xbox_path_init("Burnout 3 Takedown", "saves");
```

`save_dir` defaults to `$XDG_DATA_HOME/xboxrecomp` (POSIX) or
`%LOCALAPPDATA%\xboxrecomp` (Windows). The title's own saves,
`\Device\Harddisk0\Partition1\UDATA` and `...\TDATA` (where XAPI maps U: and T:),
go to `<save_dir>/UDATA` and `<save_dir>/TDATA`, and its scratch, `...\CACHE`,
to `<save_dir>/TitleCache`, which keeps the cache a title writes out of the
game dir. It is not `CACHE`: Z: and Partition3-5 (the cache partitions
behind X:, Y: and Z:) already use `<save_dir>/Cache`, which is the same
folder on a case-insensitive host. `RECOMP_SAVE_DIR=<dir>` moves just those
three under `<dir>` (created if missing; absolute, and under Wine a DOS path
such as `Z:\home\me\run\save`), so a scripted run can start from an empty
save without touching the rest of the save dir.

## Threading

Xbox threads use `PsCreateSystemThreadEx` with NT-style parameters. We create Win32 threads with a wrapper that sets up the register context:

```c
// The kernel bridge creates a thread that:
// 1. Looks up the start routine via recomp_lookup()
// 2. Sets up ESP for the new thread
// 3. Calls the recompiled function
NTSTATUS xbox_PsCreateSystemThreadEx(
    PHANDLE ThreadHandle,
    ULONG   ThreadExtraSize,
    ULONG   KernelStackSize,
    ULONG   TlsDataSize,
    PULONG  ThreadId,
    PVOID   StartContext1,
    PVOID   StartContext2,
    BOOLEAN CreateSuspended,
    BOOLEAN DebuggerThread,
    PVOID   StartRoutine        // Xbox VA → resolved via recomp_lookup()
);
```

## Synchronization

Full implementations of:

| Xbox API | Win32 Implementation |
|----------|---------------------|
| NtCreateEvent | CreateEvent |
| NtSetEvent / KeSetEvent | SetEvent |
| NtWaitForSingleObject | WaitForSingleObject |
| NtWaitForMultipleObjectsEx | WaitForMultipleObjects |
| NtCreateSemaphore | CreateSemaphore |
| NtReleaseSemaphore | ReleaseSemaphore |
| RtlInitializeCriticalSection | InitializeCriticalSection |
| RtlEnterCriticalSection | EnterCriticalSection |
| RtlLeaveCriticalSection | LeaveCriticalSection |

## NTSTATUS Codes

```c
#define STATUS_SUCCESS                0x00000000
#define STATUS_TIMEOUT                0x00000102
#define STATUS_PENDING                0x00000103
#define STATUS_NO_MEMORY              0xC0000017
#define STATUS_ACCESS_DENIED          0xC0000022
#define STATUS_OBJECT_NAME_NOT_FOUND  0xC0000034
#define STATUS_OBJECT_NAME_COLLISION  0xC0000035
// ... full list in kernel.h

#define NT_SUCCESS(Status) ((NTSTATUS)(Status) >= 0)
```

## Calling Conventions

| Convention | Used By | Example |
|-----------|---------|---------|
| `__stdcall` | Most kernel functions | `xbox_NtCreateFile(...)` |
| `__fastcall` | Kf* and ObfDereference | `xbox_KfRaiseIrql(NewIrql)` |
| `__cdecl` | Variadic functions | `xbox_DbgPrint(format, ...)` |
